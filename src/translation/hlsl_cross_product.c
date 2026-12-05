// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_cross_product.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdlib.h>

enum { CROSS_PLAN_LIMIT = 16, CROSS_JOIN_TAIL_LIMIT = 16 };

typedef struct {
    int first;
    DXBCOperand inputs[2];
    DXBCOperand destination;
} CrossEntry;

struct HLSLCrossProductPlan {
    CrossEntry entries[CROSS_PLAN_LIMIT];
    unsigned count;
};

static bool destination(HLSLEmitterContext *ctx, int index) {
    const DXBCOperand *write = &ctx->program->instructions[index].operands[0];
    if (!hlsl_scalar_modifier(write, 0) || write->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, write) || (write->destination_mask & ~240) ||
        get_mask_component_count(write->destination_mask) != 3) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (!(write->destination_mask & (16 << lane))) {
            continue;
        }
        const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
        if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
            ctx->ssa.ssa_var_defs[variable] != index) {
            return false;
        }
    }
    return true;
}

static bool source_values(
    HLSLEmitterContext *ctx, int index, int operand, unsigned modifier, HLSLScalarValue values[3]) {
    const DXBCOperand *source = &ctx->program->instructions[index].operands[operand];
    if (!hlsl_scalar_modifier(source, modifier) || source->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, source) ||
        (ctx->inst_reg_is_scrambled &&
            hlsl_register_is_scrambled(ctx, index, source->register_index))) {
        return false;
    }
    unsigned next = 0;
    const int mask = ctx->program->instructions[index].operands[0].destination_mask;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(mask & (16 << lane))) {
            continue;
        }
        if (next == 3 || !hlsl_scalar_value(ctx, index, operand, lane, values + next)) {
            return false;
        }
        ++next;
    }
    return next == 3;
}

static bool vector_operand(const HLSLScalarValue values[3], DXBCOperand *operand) {
    unsigned components = 0;
    *operand = values[0].operand;
    operand->swizzle_mode = 1;
    for (int lane = 0; lane < 3; ++lane) {
        const HLSLScalarValue *value = &values[lane];
        if (value->operand.type != operand->type ||
            value->operand.register_index != operand->register_index ||
            (components & (1u << value->component))) {
            return false;
        }
        components |= 1u << value->component;
        operand->swizzle[lane] = (uint8_t)value->component;
    }
    operand->swizzle[3] = operand->swizzle[0];
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int first, CrossEntry *entry) {
    if (first < 0 || first > ctx->program->instruction_count - 2) {
        return false;
    }
    const USILInstruction *code = &ctx->program->instructions[first];
    if (code[0].opcode != USIL_OP_MUL || code[0].operand_count != 3 ||
        code[1].opcode != USIL_OP_MAD || code[1].operand_count != 4 || code[0].saturate ||
        code[1].saturate || code[0].precise_mask || code[1].precise_mask ||
        code[0].condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        code[1].condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[first] ||
        ctx->skip_instruction[first + 1] || ctx->cfg.instruction_block[first] < 0 ||
        ctx->cfg.instruction_block[first] != ctx->cfg.instruction_block[first + 1] ||
        !destination(ctx, first) || !destination(ctx, first + 1)) {
        return false;
    }
    const int scratch = code[0].operands[0].register_index;
    const int result = code[1].operands[0].register_index;
    if (ctx->inst_reg_is_scrambled && (hlsl_register_is_scrambled(ctx, first, scratch) ||
                                          hlsl_register_is_scrambled(ctx, first + 1, result))) {
        return false;
    }
    HLSLScalarValue positive[2][3];
    HLSLScalarValue negative[2][3];
    HLSLScalarValue product[3];
    if (!source_values(ctx, first, 1, 0, negative[0]) ||
        !source_values(ctx, first, 2, 0, negative[1]) ||
        !source_values(ctx, first + 1, 1, 0, positive[0]) ||
        !source_values(ctx, first + 1, 2, 0, positive[1]) ||
        !source_values(ctx, first + 1, 3, 1, product)) {
        return false;
    }
    HLSLScalarValue inputs[2][3];
    /* A.yzx * B.zxy - B.yzx * A.zxy. These are lane identities,
     * independent of register packing and either MUL source order. */
    int scratch_component = 0;
    for (int lane = 0; lane < 3; ++lane) {
        while (!(code[0].operands[0].destination_mask & (16 << scratch_component))) {
            ++scratch_component;
        }
        if (product[lane].operand.register_index != scratch ||
            product[lane].component != scratch_component ||
            product[lane].variable != hlsl_scalar_variable(ctx, first, 0, scratch_component)) {
            return false;
        }
        ++scratch_component;
        inputs[0][lane] = positive[0][(lane + 2) % 3];
        inputs[1][lane] = positive[1][(lane + 1) % 3];
        if (inputs[0][lane].operand.register_index == scratch ||
            inputs[1][lane].operand.register_index == scratch) {
            return false;
        }
    }
    bool product_matches = false;
    for (unsigned swap = 0; !product_matches && swap < 2; ++swap) {
        product_matches = true;
        for (int lane = 0; lane < 3; ++lane) {
            if (!hlsl_scalar_equal(&negative[swap][lane], &inputs[1][(lane + 1) % 3]) ||
                !hlsl_scalar_equal(&negative[1u - swap][lane], &inputs[0][(lane + 2) % 3])) {
                product_matches = false;
            }
        }
    }
    unsigned scratch_lanes = usil_operand_destination_lane_mask(&code[0].operands[0]);
    if (scratch == result) {
        scratch_lanes &= ~usil_operand_destination_lane_mask(&code[1].operands[0]);
    }
    CrossEntry candidate = {.first = first, .destination = code[1].operands[0]};
    if (!product_matches || !vector_operand(inputs[0], &candidate.inputs[0]) ||
        !vector_operand(inputs[1], &candidate.inputs[1]) ||
        (scratch_lanes &&
            !hlsl_compiler_temp_lanes_dead_in_cfg(ctx, first + 2, scratch, scratch_lanes))) {
        return false;
    }
    *entry = candidate;
    return true;
}

bool hlsl_cross_product_matches(HLSLEmitterContext *ctx, int first) {
    CrossEntry entry;
    return hlsl_scalar_graph_supported(ctx) && matches(ctx, first, &entry);
}

bool hlsl_cross_product_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->cross_product_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx)) {
        return true;
    }
    struct HLSLCrossProductPlan *plan = NULL;
    for (int first = 0; first + 1 < ctx->program->instruction_count; ++first) {
        if (plan && plan->count == CROSS_PLAN_LIMIT) {
            break;
        }
        CrossEntry entry;
        if (!matches(ctx, first, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        plan->entries[plan->count++] = entry;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const CrossEntry entry = plan->entries[index];
        if (hlsl_compiler_claim_region(ctx, entry.first, entry.first + 1)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->cross_product_plan = plan;
    return true;
}

void hlsl_cross_product_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->cross_product_plan);
        ctx->cross_product_plan = NULL;
    }
}

static bool zero_move(HLSLEmitterContext *ctx, int index) {
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *value = instruction->operands + 1;
    if (instruction->opcode != USIL_OP_MOV || instruction->operand_count != 2 ||
        instruction->precise_mask || instruction->saturate ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index] ||
        !destination(ctx, index) || !hlsl_scalar_modifier(value, 0) ||
        value->type != OPERAND_TYPE_IMMEDIATE32 ||
        (value->imm_value_count != 1 && value->imm_value_count != 4) ||
        value->immediate_word_count != value->imm_value_count) {
        return false;
    }
    for (int word = 0; word < value->imm_value_count; ++word) {
        if (value->imm_values[word] || value->immediate_words[word]) {
            return false;
        }
    }
    return true;
}

static bool cross_join_lane(
    HLSLEmitterContext *ctx, int block, int reg, int lane, int cross, int zero) {
    const HLSLBlockPhis *phis = ctx->ssa.block_phis + block;
    if (phis->phi_count < 0 || phis->phi_count > 256 ||
        ctx->cfg.blocks[block].predecessor_count != 2) {
        return false;
    }
    for (int index = 0; index < phis->phi_count; ++index) {
        const HLSLPhiNode *phi = phis->phis + index;
        if (phi->register_index != reg || phi->component != lane) {
            continue;
        }
        if (!phi->incoming_vars || !phi->incoming_blocks || phi->ssa_var < 0 ||
            phi->ssa_var >= ctx->ssa.ssa_var_count ||
            ctx->ssa.ssa_var_defs[phi->ssa_var] != HLSL_DEFINITION_AMBIGUOUS) {
            return false;
        }
        unsigned definitions = 0;
        for (int edge = 0; edge < 2; ++edge) {
            const int variable = phi->incoming_vars[edge];
            if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
                phi->incoming_blocks[edge] != ctx->cfg.blocks[block].predecessors[edge]) {
                return false;
            }
            const int definition = ctx->ssa.ssa_var_defs[variable];
            if ((definition != cross && definition != zero) ||
                hlsl_scalar_variable(ctx, definition, 0, lane) != variable) {
                return false;
            }
            definitions |= definition == cross ? 1u : 2u;
        }
        return definitions == 3u;
    }
    return false;
}

static bool independent_zero_tail(HLSLEmitterContext *ctx, int zero, int end) {
    const DXBCOperand *destination = ctx->program->instructions[zero].operands;
    const int block = ctx->cfg.instruction_block[zero];
    const unsigned mask = usil_operand_destination_lane_mask(destination);
    for (int node = zero + 1; node < end; ++node) {
        unsigned reads = 0;
        unsigned writes = 0;
        if (ctx->skip_instruction[node] || ctx->cfg.instruction_block[node] != block ||
            !hlsl_compiler_temp_access_masks(ctx->program,
                ctx->program->instructions + node,
                destination->register_index,
                &reads,
                &writes) ||
            ((reads | writes) & mask)) {
            return false;
        }
    }
    return true;
}

static bool joined_zero(HLSLEmitterContext *ctx, int zero, int end, int block, int cross) {
    if (!zero_move(ctx, zero) || !independent_zero_tail(ctx, zero, end)) {
        return false;
    }
    const DXBCOperand *destination = ctx->program->instructions[zero].operands;
    for (int lane = 0; lane < 4; ++lane) {
        if ((destination->destination_mask & (16 << lane)) &&
            !cross_join_lane(ctx, block, destination->register_index, lane, cross, zero)) {
            return false;
        }
    }
    return true;
}

bool hlsl_cross_product_join(HLSLEmitterContext *ctx, int index, DXBCOperand *output) {
    if (!output || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps ||
        !ctx->cross_product_plan || !ctx->cfg.instruction_flow || !ctx->ssa.block_phis ||
        index < 2 || index >= ctx->program->instruction_count - 1) {
        return false;
    }
    const USILInstruction *end = ctx->program->instructions + index;
    if (end->opcode != USIL_OP_ENDIF || end->operand_count || end->saturate || end->precise_mask ||
        end->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index]) {
        return false;
    }
    const int branch = ctx->cfg.instruction_flow[index].jump_scope;
    HLSLIfRegion region;
    if (branch < 0 || index - branch > 256 || !hlsl_cfg_if_region(ctx, branch, &region) ||
        region.end_instruction != index || region.else_instruction < 0) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index + 1];
    if (block < 0 || block >= ctx->cfg.block_count) {
        return false;
    }
    const int first = index - region.else_instruction > CROSS_JOIN_TAIL_LIMIT
                          ? index - CROSS_JOIN_TAIL_LIMIT
                          : region.else_instruction + 1;
    for (unsigned item = 0; item < ctx->cross_product_plan->count; ++item) {
        const CrossEntry *entry = ctx->cross_product_plan->entries + item;
        if (entry->first <= branch || entry->first + 1 >= region.else_instruction) {
            continue;
        }
        for (int node = index - 1; node >= first; --node) {
            const DXBCOperand *zero = ctx->program->instructions[node].operands;
            if (entry->destination.register_index != zero->register_index ||
                entry->destination.destination_mask != zero->destination_mask ||
                (ctx->inst_reg_is_scrambled &&
                    hlsl_register_is_scrambled(ctx, index, zero->register_index)) ||
                !joined_zero(ctx, node, index, block, entry->first + 1)) {
                continue;
            }
            *output = *zero;
            output->swizzle_mode = 0;
            for (int lane = 0; lane < 4; ++lane) {
                output->swizzle[lane] = (uint8_t)lane;
            }
            return true;
        }
    }
    return false;
}

int hlsl_cross_product_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLCrossProductPlan *plan = ctx->cross_product_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const CrossEntry *entry = &plan->entries[index];
        if (instruction != entry->first) {
            continue;
        }
        char inputs[2][256];
        char output[256];
        for (unsigned input = 0; input < 2; ++input) {
            format_operand_hlsl(ctx,
                &entry->inputs[input],
                false,
                false,
                112,
                true,
                inputs[input],
                sizeof(inputs[input]));
        }
        const int mask = entry->destination.destination_mask;
        format_native_dest_operand_hlsl(
            ctx, &entry->destination, mask, false, output, sizeof(output));
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, &entry->destination, mask, true);
        if (storage == HLSL_BACKING_STORAGE_INVALID || storage == HLSL_BACKING_STORAGE_MIXED) {
            return -1;
        }
        const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                           : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                  : "";
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
            "%s = %scross(%s, %s)%s;\n",
            output,
            cast,
            inputs[0],
            inputs[1],
            cast[0] ? ")" : "");
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    return 0;
}
