// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_length_pair.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdlib.h>

enum { LENGTH_PAIR_NODES = 3, LENGTH_PAIR_LIMIT = 16 };

struct HLSLLengthPairPlan {
    int first[LENGTH_PAIR_LIMIT];
    unsigned count;
};

static bool buffer_vector(HLSLEmitterContext *ctx, const DXBCOperand *operand) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_CONSTANT_BUFFER ||
        operand->register_index < 0 || operand->rel_offset0 < 0 ||
        operand->register_index_dim != 2 || !operand->index_has_immediate[0] ||
        !operand->index_has_immediate[1] || operand->index_representations[0] ||
        operand->index_representations[1] || operand->index_value_exceeds_int[0] ||
        operand->index_value_exceeds_int[1] ||
        operand->index_values[0] != (unsigned)operand->register_index ||
        operand->index_values[1] != (unsigned)operand->rel_offset0) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (usil_operand_source_component(operand, lane) != lane) {
            return false;
        }
    }
    int declarations = 0;
    for (int index = 0; index < ctx->program->cbuffer_count; ++index) {
        const USILConstantBuffer *buffer = &ctx->program->cbuffers[index];
        if (buffer->reg_idx == operand->register_index) {
            if (buffer->dynamic_indexed || buffer->size <= operand->rel_offset0) {
                return false;
            }
            ++declarations;
        }
    }
    return declarations == 1;
}

static bool matches(HLSLEmitterContext *ctx, int first) {
    const USILProgram *program = ctx->program;
    if (first < 0 || first > program->instruction_count - LENGTH_PAIR_NODES) {
        return false;
    }
    const USILInstruction *code = program->instructions + first;
    if (code[0].opcode != USIL_OP_DP4 || code[1].opcode != USIL_OP_DP4 ||
        code[2].opcode != USIL_OP_SQRT) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[first];
    for (int node = 0; node < LENGTH_PAIR_NODES; ++node) {
        const USILInstruction *instruction = code + node;
        const DXBCOperand *destination = &instruction->operands[0];
        if (instruction->operand_count != (node == 2 ? 2 : 3) || instruction->saturate ||
            instruction->precise_mask || block < 0 ||
            ctx->cfg.instruction_block[first + node] != block ||
            ctx->skip_instruction[first + node] || !hlsl_scalar_modifier(destination, 0) ||
            destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
            (destination->destination_mask & ~240) ||
            get_mask_component_count(destination->destination_mask) != (node == 2 ? 2 : 1)) {
            return false;
        }
    }
    const DXBCOperand *output = &code[2].operands[0];
    const DXBCOperand *roots = &code[2].operands[1];
    if (!hlsl_scalar_modifier(roots, 0)) {
        return false;
    }
    int next_lane = 0;
    for (int node = 0; node < 2; ++node) {
        const DXBCOperand *left = &code[node].operands[1];
        const DXBCOperand *right = &code[node].operands[2];
        const DXBCOperand *destination = &code[node].operands[0];
        if (!buffer_vector(ctx, left) || !buffer_vector(ctx, right) ||
            left->register_index != right->register_index ||
            left->rel_offset0 != right->rel_offset0) {
            return false;
        }
        while (!(output->destination_mask & (16 << next_lane))) {
            ++next_lane;
        }
        HLSLScalarValue root;
        if (!hlsl_scalar_value(ctx, first + 2, 1, next_lane, &root) || root.variable < 0 ||
            ctx->ssa.ssa_var_defs[root.variable] != first + node) {
            return false;
        }
        ++next_lane;
        unsigned scratch = usil_operand_destination_lane_mask(destination);
        if (destination->register_index == output->register_index) {
            scratch &= ~usil_operand_destination_lane_mask(output);
        }
        if (scratch && !hlsl_compiler_temp_lanes_dead_in_cfg(
                           ctx, first + LENGTH_PAIR_NODES, destination->register_index, scratch)) {
            return false;
        }
    }
    return true;
}

bool hlsl_length_pair_matches(HLSLEmitterContext *ctx, int first) {
    return hlsl_scalar_graph_supported(ctx) && matches(ctx, first);
}

bool hlsl_length_pair_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->length_pair_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx)) {
        return true;
    }
    struct HLSLLengthPairPlan *plan = NULL;
    for (int first = 0; first <= ctx->program->instruction_count - LENGTH_PAIR_NODES; ++first) {
        if (plan && plan->count == LENGTH_PAIR_LIMIT) {
            break;
        }
        if (!matches(ctx, first)) {
            continue;
        }
        const DXBCOperand *output = &ctx->program->instructions[first + 2].operands[0];
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, output, output->destination_mask, true);
        if (storage == HLSL_BACKING_STORAGE_MIXED || storage == HLSL_BACKING_STORAGE_INVALID) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        plan->first[plan->count++] = first;
        first += LENGTH_PAIR_NODES - 1;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const int first = plan->first[index];
        if (hlsl_compiler_claim_region(ctx, first, first + LENGTH_PAIR_NODES - 1)) {
            plan->first[claimed++] = first;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->length_pair_plan = plan;
    return true;
}

void hlsl_length_pair_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->length_pair_plan);
        ctx->length_pair_plan = NULL;
    }
}

int hlsl_length_pair_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLLengthPairPlan *plan = ctx->length_pair_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const int first = plan->first[index];
        if (instruction != first) {
            continue;
        }
        const USILInstruction *code = ctx->program->instructions + first;
        const DXBCOperand *output = &code[2].operands[0];
        char vectors[2][256];
        char destination[256];
        for (int node = 0; node < 2; ++node) {
            format_operand_hlsl(ctx,
                &code[node].operands[1],
                false,
                false,
                240,
                false,
                vectors[node],
                sizeof(vectors[node]));
        }
        format_native_dest_operand_hlsl(
            ctx, output, output->destination_mask, false, destination, sizeof(destination));
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, output, output->destination_mask, true);
        const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                           : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                  : "";
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
            "%s = %sfloat2(length(%s), length(%s))%s;\n",
            destination,
            cast,
            vectors[0],
            vectors[1],
            cast[0] ? ")" : "");
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    return 0;
}
