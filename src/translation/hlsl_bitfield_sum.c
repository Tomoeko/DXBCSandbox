// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_bitfield_sum.h"
#include "translation/usil_validation.h"

#include <stdlib.h>
#include <string.h>

enum { BITFIELD_REGION_LENGTH = 4, BITFIELD_PLAN_LIMIT = 16 };

struct HLSLBitfieldSumPlan {
    HLSLBitfieldSumCandidate entries[BITFIELD_PLAN_LIMIT];
    unsigned count;
};

static bool plain(const DXBCOperand *operand) {
    return !operand->has_neg && !operand->has_abs && !operand->min_precision && !operand->rel_op0 &&
           !operand->rel_op1 && !operand->rel_op2 && !operand->extended_token_count &&
           !operand->extended_tokens;
}

static bool temporary(HLSLEmitterContext *ctx, const DXBCOperand *operand) {
    return plain(operand) && operand->type == OPERAND_TYPE_TEMP && operand->register_index >= 0 &&
           operand->register_index < ctx->temp_state_count && operand->register_index_dim == 1 &&
           operand->index_has_immediate[0] && !operand->index_representations[0] &&
           !operand->index_value_exceeds_int[0] &&
           operand->index_values[0] == (unsigned)operand->register_index &&
           !is_register_decomposed(ctx, operand->register_index);
}

static int scalar_destination(const DXBCOperand *operand) {
    for (int lane = 0; lane < 4; ++lane) {
        if (operand->destination_mask == (16 << lane)) {
            return lane;
        }
    }
    return -1;
}

static bool literal(const DXBCOperand *operand, int lane, uint32_t word) {
    if (!plain(operand) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        (operand->imm_value_count != 1 && operand->imm_value_count != 4) ||
        operand->immediate_word_count != operand->imm_value_count) {
        return false;
    }
    const int component = usil_operand_source_component(operand, lane);
    if (component < 0 || component > 3) {
        return false;
    }
    const int selected = operand->imm_value_count == 1 ? 0 : component;
    return operand->imm_values[selected] == word && operand->immediate_words[selected] == word;
}

static bool edge(HLSLEmitterContext *ctx,
    int instruction,
    int operand,
    int lane,
    int definition,
    int reg,
    int component) {
    const DXBCOperand *source = &ctx->program->instructions[instruction].operands[operand];
    return temporary(ctx, source) && source->register_index == reg &&
           usil_operand_source_component(source, lane) == component &&
           hlsl_operand_definition(ctx, instruction, operand, lane) == definition;
}

static void select_component(DXBCOperand *operand, int component) {
    operand->swizzle_mode = 2;
    for (int lane = 0; lane < 4; ++lane) {
        operand->swizzle[lane] = (uint8_t)component;
    }
}

static bool capture_flag(
    HLSLEmitterContext *ctx, int instruction, int operand, int lane, DXBCOperand *flag) {
    const DXBCOperand *source = &ctx->program->instructions[instruction].operands[operand];
    if (!temporary(ctx, source)) {
        return false;
    }
    const int component = usil_operand_source_component(source, lane);
    const size_t slot =
        ((size_t)instruction * DXBC_MAX_OPERANDS + (unsigned)operand) * 4u + (unsigned)lane;
    const int variable = ctx->ssa.operand_ssa_vars[slot];
    if (component < 0 || component > 3 || variable < 0 || variable >= ctx->ssa.ssa_var_count) {
        return false;
    }
    const int definition = ctx->ssa.ssa_var_defs[variable];
    if (definition >= instruction) {
        return false;
    }
    if (definition >= 0) {
        const DXBCOperand *destination = &ctx->program->instructions[definition].operands[0];
        const size_t defined_slot =
            (size_t)definition * DXBC_MAX_OPERANDS * 4u + (unsigned)component;
        if (!temporary(ctx, destination) || destination->register_index != source->register_index ||
            !(usil_operand_destination_lane_mask(destination) & (1u << component)) ||
            ctx->ssa.operand_ssa_vars[defined_slot] != variable) {
            return false;
        }
    }
    *flag = *source;
    select_component(flag, component);
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int first, HLSLBitfieldSumCandidate *candidate) {
    if (first < 0 || first > ctx->program->instruction_count - BITFIELD_REGION_LENGTH) {
        return false;
    }
    const USILInstruction *code = &ctx->program->instructions[first];
    static const USILOpcode opcodes[BITFIELD_REGION_LENGTH] = {
        USIL_OP_ISHL, USIL_OP_AND, USIL_OP_IADD, USIL_OP_ITOF};
    for (int item = 0; item < BITFIELD_REGION_LENGTH; ++item) {
        if (code[item].opcode != opcodes[item] || code[item].operand_count != (item == 3 ? 2 : 3) ||
            code[item].saturate || code[item].precise_mask ||
            !temporary(ctx, &code[item].operands[0]) || ctx->cfg.instruction_block[first] < 0 ||
            ctx->cfg.instruction_block[first + item] != ctx->cfg.instruction_block[first]) {
            return false;
        }
        for (int operand = 0; operand < code[item].operand_count; ++operand) {
            const DXBCOperand *value = &code[item].operands[operand];
            if (value->type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
                (value->register_index < 0 || value->register_index >= ctx->temp_state_count ||
                    hlsl_register_is_scrambled(ctx, first + item, value->register_index))) {
                return false;
            }
        }
    }
    const int shifted_lane = scalar_destination(&code[0].operands[0]);
    const int sum_lane = scalar_destination(&code[2].operands[0]);
    const int output_lane = scalar_destination(&code[3].operands[0]);
    const int shifted_reg = code[0].operands[0].register_index;
    const int pair_reg = code[1].operands[0].register_index;
    const int sum_reg = code[2].operands[0].register_index;
    int lanes[2];
    int count = 0;
    const int pair_mask = code[1].operands[0].destination_mask;
    if ((pair_mask & ~240) || get_mask_component_count(pair_mask) != 2 || shifted_lane < 0 ||
        sum_lane < 0 || output_lane < 0) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (pair_mask & (16 << lane)) {
            lanes[count++] = lane;
        }
    }
    if (!temporary(ctx, &code[0].operands[1]) || !literal(&code[0].operands[2], shifted_lane, 1) ||
        !temporary(ctx, &code[1].operands[1]) || !literal(&code[1].operands[2], lanes[0], 1) ||
        !literal(&code[1].operands[2], lanes[1], 2) ||
        !edge(ctx, first + 1, 1, lanes[1], first, shifted_reg, shifted_lane) ||
        !edge(ctx, first + 2, 1, sum_lane, first + 1, pair_reg, lanes[1]) ||
        !edge(ctx, first + 2, 2, sum_lane, first + 1, pair_reg, lanes[0]) ||
        !edge(ctx, first + 3, 1, output_lane, first + 2, sum_reg, sum_lane) ||
        hlsl_operand_definition(ctx, first + 1, 1, lanes[0]) >= first) {
        return false;
    }
    HLSLBitfieldSumCandidate trial = {.first = first, .destination = code[3].operands[0]};
    if (!capture_flag(ctx, first + 1, 1, lanes[0], &trial.flags[0]) ||
        !capture_flag(ctx, first, 1, shifted_lane, &trial.flags[1])) {
        return false;
    }
    for (int item = 0; item < 3; ++item) {
        const DXBCOperand *destination = &code[item].operands[0];
        unsigned written = usil_operand_destination_lane_mask(destination);
        if (destination->register_index == trial.destination.register_index) {
            written &= ~(unsigned)usil_operand_destination_lane_mask(&trial.destination);
        }
        if (written &&
            !hlsl_compiler_temp_lanes_dead_in_cfg(
                ctx, first + BITFIELD_REGION_LENGTH, destination->register_index, written)) {
            return false;
        }
    }
    *candidate = trial;
    return true;
}

static bool admitted(const HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || !ctx->program->instructions ||
        ctx->program->instruction_alloc < ctx->program->instruction_count ||
        ctx->cfg.instruction_count != ctx->program->instruction_count ||
        ctx->ssa.instruction_count != ctx->program->instruction_count ||
        ctx->use_def.instruction_count != ctx->program->instruction_count ||
        ctx->temp_state_count < ctx->program->temp_count ||
        (ctx->emit_mode == HLSL_EMIT_MODE_READABLE &&
            (!ctx->has_decomposition || !ctx->decompositions))) {
        return false;
    }
    const USILProgram *program = ctx->program;
    if ((ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE && ctx->emit_mode != HLSL_EMIT_MODE_READABLE) ||
        program->program_type != DXBC_PROGRAM_TYPE_VERTEX || !program->has_stage_contract ||
        !program->has_parsed_signature_authority || program->shader_model_major != 4 ||
        program->shader_model_minor || strcmp(program->shader_type_model, "vs_4_0") ||
        program->instruction_count <= 0 || program->instruction_count > 4096 ||
        !ctx->ssa.operand_ssa_vars || !ctx->ssa.ssa_var_defs || !ctx->cfg.instruction_block ||
        !ctx->cfg.blocks || ctx->cfg.block_count <= 0 || ctx->expression_source_map ||
        ctx->matrix_use_capture || ctx->stage_coverage || ctx->source_quality_forward_observer) {
        return false;
    }
    return true;
}

bool hlsl_bitfield_sum_match(
    HLSLEmitterContext *ctx, int first, HLSLBitfieldSumCandidate *candidate) {
    return candidate && admitted(ctx) && matches(ctx, first, candidate);
}

bool hlsl_bitfield_sum_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->bitfield_sum_plan) {
        return false;
    }
    if (!admitted(ctx)) {
        return true;
    }
    const USILProgram *program = ctx->program;
    struct HLSLBitfieldSumPlan *plan = NULL;
    for (int first = 0; first <= program->instruction_count - BITFIELD_REGION_LENGTH; ++first) {
        if (program->instructions[first].opcode != USIL_OP_ISHL ||
            (plan && plan->count == BITFIELD_PLAN_LIMIT)) {
            continue;
        }
        HLSLBitfieldSumCandidate candidate;
        if (!matches(ctx, first, &candidate)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        plan->entries[plan->count++] = candidate;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const HLSLBitfieldSumCandidate entry = plan->entries[index];
        if (hlsl_compiler_claim_region(
                ctx, entry.first, entry.first + BITFIELD_REGION_LENGTH - 1)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->bitfield_sum_plan = plan;
    return true;
}

void hlsl_bitfield_sum_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->bitfield_sum_plan);
        ctx->bitfield_sum_plan = NULL;
    }
}

static bool emit_entry(HLSLEmitterContext *ctx, const HLSLBitfieldSumCandidate *entry) {
    char flags[2][256];
    char destination[256];
    for (unsigned index = 0; index < 2; ++index) {
        format_operand_hlsl(
            ctx, &entry->flags[index], true, false, 16, false, flags[index], sizeof(flags[index]));
    }
    const DXBCOperand *result = &entry->destination;
    format_native_dest_operand_hlsl(
        ctx, result, result->destination_mask, false, destination, sizeof(destination));
    const HLSLBackingStorage storage =
        hlsl_operand_backing_storage(ctx, result, result->destination_mask, true);
    if (!sb_ok(ctx->sb) || storage == HLSL_BACKING_STORAGE_MIXED ||
        storage == HLSL_BACKING_STORAGE_INVALID) {
        return false;
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %s(float)((%s & 1) + ((%s << 1) & 2))%s;\n",
        destination,
        cast,
        flags[0],
        flags[1],
        cast[0] ? ")" : "");
    return sb_ok(ctx->sb);
}

int hlsl_bitfield_sum_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLBitfieldSumPlan *plan = ctx->bitfield_sum_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const HLSLBitfieldSumCandidate *entry = &plan->entries[index];
        if (instruction >= entry->first && instruction < entry->first + BITFIELD_REGION_LENGTH) {
            return instruction == entry->first && !emit_entry(ctx, entry) ? -1 : 1;
        }
    }
    return 0;
}
