// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_threshold_mask.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>

enum { THRESHOLD_PLAN_LIMIT = 16, THRESHOLD_ROUND_LIMIT = THRESHOLD_PLAN_LIMIT * 4 };

typedef struct {
    HLSLThresholdMaskCandidate candidate;
    char cutoffs_name[96];
    char levels_name[96];
} ThresholdEntry;

struct HLSLThresholdMaskPlan {
    char helper_name[96];
    ThresholdEntry entries[THRESHOLD_PLAN_LIMIT];
    unsigned count;
    int round_pairs[THRESHOLD_ROUND_LIMIT];
    unsigned round_count;
};

static bool unmodified(const DXBCOperand *operand) {
    return !operand->has_neg && !operand->has_abs && !operand->min_precision &&
           !operand->extended_token_count && !operand->extended_tokens && !operand->rel_op0 &&
           !operand->rel_op1 && !operand->rel_op2;
}

static bool static_register(const DXBCOperand *operand, DXBCOperandType type, int dimensions) {
    if (operand->type != type || !unmodified(operand) ||
        operand->register_index_dim != dimensions || operand->register_index < 0 ||
        operand->index_values[0] != (unsigned)operand->register_index) {
        return false;
    }
    for (int index = 0; index < dimensions; ++index) {
        if (!operand->index_has_immediate[index] || operand->index_representations[index] ||
            operand->index_value_exceeds_int[index]) {
            return false;
        }
    }
    return true;
}

static bool ordinary_registers(HLSLEmitterContext *ctx, int first, int last) {
    for (int index = first; index <= last; ++index) {
        const USILInstruction *instruction = &ctx->program->instructions[index];
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            const DXBCOperand *value = &instruction->operands[operand];
            if (value->type != OPERAND_TYPE_TEMP) {
                continue;
            }
            const int reg = value->register_index;
            if (reg < 0 || reg >= ctx->temp_state_count || is_register_decomposed(ctx, reg) ||
                (ctx->inst_reg_is_scrambled && hlsl_register_is_scrambled(ctx, index, reg))) {
                return false;
            }
        }
    }
    return true;
}

/* Adjacent disjoint writes have no intervening observer. Recover only the
 * two physical rows belonging to four matched level inputs, never unrelated
 * RNE pairs or arbitrary floating-point expressions. */
static bool round_pair(
    const HLSLEmitterContext *ctx, const struct HLSLThresholdMaskPlan *plan, int index) {
    if (index + 1 >= ctx->program->instruction_count ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index + 1]) {
        return false;
    }
    const USILInstruction *first = &ctx->program->instructions[index];
    const USILInstruction *second = first + 1;
    if (first->opcode != USIL_OP_ROUND_NE || second->opcode != USIL_OP_ROUND_NE ||
        first->operand_count != 2 || second->operand_count != 2 || first->saturate ||
        second->saturate || first->precise_mask || second->precise_mask ||
        !static_register(&first->operands[0], OPERAND_TYPE_TEMP, 1) ||
        !static_register(&second->operands[0], OPERAND_TYPE_TEMP, 1) ||
        first->operands[0].register_index != second->operands[0].register_index ||
        first->operands[0].destination_mask != 16 || second->operands[0].destination_mask != 224 ||
        !static_register(&first->operands[1], OPERAND_TYPE_CONSTANT_BUFFER, 2) ||
        !static_register(&second->operands[1], OPERAND_TYPE_CONSTANT_BUFFER, 2)) {
        return false;
    }
    for (unsigned entry = 0; entry < plan->count; ++entry) {
        const HLSLThresholdMaskCandidate *candidate = &plan->entries[entry].candidate;
        for (unsigned group = 0; group < HLSL_THRESHOLD_COUNT; group += 4) {
            bool matches = true;
            for (int lane = 0; lane < 4; ++lane) {
                const DXBCOperand *source = lane ? &second->operands[1] : &first->operands[1];
                const DXBCOperand *level = &candidate->levels[group + (unsigned)lane];
                matches = matches && source->register_index == level->register_index &&
                          source->index_values[1] == level->index_values[1] &&
                          usil_operand_source_component(source, lane) == level->swizzle[0];
            }
            if (matches) {
                return true;
            }
        }
    }
    return false;
}

bool hlsl_threshold_mask_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->threshold_mask_plan) {
        return false;
    }
    if ((ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE && ctx->emit_mode != HLSL_EMIT_MODE_READABLE) ||
        ctx->program->program_type != DXBC_PROGRAM_TYPE_VERTEX || ctx->expression_source_map ||
        ctx->matrix_use_capture || ctx->stage_coverage || ctx->source_quality_forward_observer) {
        return true;
    }
    struct HLSLThresholdMaskPlan *plan = NULL;
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        if (ctx->program->instructions[index].opcode != USIL_OP_NE ||
            (plan && plan->count == THRESHOLD_PLAN_LIMIT)) {
            continue;
        }
        HLSLThresholdMaskCandidate candidate;
        if (!hlsl_threshold_mask_match(ctx, index, &candidate) ||
            !ordinary_registers(ctx, candidate.first_instruction, candidate.last_instruction)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan ||
                !hlsl_allocate_interface_name(ctx, "dxbc_threshold_mask", plan->helper_name)) {
                free(plan);
                return false;
            }
        }
        ThresholdEntry *entry = &plan->entries[plan->count];
        char base[80];
        const int first_length =
            snprintf(base, sizeof(base), "dxbc_threshold_cutoffs_%u", plan->count);
        if (first_length < 0 || (size_t)first_length >= sizeof(base) ||
            !hlsl_allocate_interface_name(ctx, base, entry->cutoffs_name)) {
            free(plan);
            return false;
        }
        const int second_length =
            snprintf(base, sizeof(base), "dxbc_threshold_levels_%u", plan->count);
        if (second_length < 0 || (size_t)second_length >= sizeof(base) ||
            !hlsl_allocate_interface_name(ctx, base, entry->levels_name)) {
            free(plan);
            return false;
        }
        entry->candidate = candidate;
        ++plan->count;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const ThresholdEntry *entry = &plan->entries[index];
        if (hlsl_compiler_claim_region(
                ctx, entry->candidate.first_instruction, entry->candidate.last_instruction)) {
            plan->entries[claimed++] = *entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    for (int index = 0; index + 1 < ctx->program->instruction_count; ++index) {
        if (plan->round_count < THRESHOLD_ROUND_LIMIT && round_pair(ctx, plan, index) &&
            ordinary_registers(ctx, index, index + 1) &&
            hlsl_compiler_claim_region(ctx, index, index + 1)) {
            plan->round_pairs[plan->round_count++] = index;
        }
    }
    ctx->threshold_mask_plan = plan;
    return true;
}

void hlsl_threshold_mask_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->threshold_mask_plan);
        ctx->threshold_mask_plan = NULL;
    }
}

bool hlsl_threshold_mask_helpers(HLSLEmitterContext *ctx) {
    if (!ctx->threshold_mask_plan) {
        return true;
    }
    sb_appendf(ctx->sb,
        "bool %s(uint index, int cutoffs[8], float levels[8]) {\n",
        ctx->threshold_mask_plan->helper_name);
    for (unsigned index = 0; index < HLSL_THRESHOLD_COUNT; ++index) {
        sb_appendf(ctx->sb, "    float difference%u = (int)index - cutoffs[%u];\n", index, index);
    }
    sb_append(ctx->sb,
        "    float4 lower = float4(saturate(difference0 + 1), saturate(difference1 + 1),\n"
        "        saturate(difference2 + 1), saturate(difference3 + 1)) *\n"
        "        float4(saturate(-difference1), saturate(-difference2),\n"
        "            saturate(-difference3), saturate(-difference4));\n"
        "    float4 upper = float4(saturate(difference4 + 1), saturate(difference5 + 1),\n"
        "        saturate(difference6 + 1), saturate(difference7 + 1)) *\n"
        "        float4(saturate(-difference5), saturate(-difference6), saturate(-difference7), 1);\n"
        "    return dot(lower, float4(levels[0], levels[1], levels[2], levels[3])) +\n"
        "        dot(upper, float4(levels[4], levels[5], levels[6], levels[7]));\n"
        "}\n\n");
    return sb_ok(ctx->sb);
}

bool hlsl_threshold_mask_owns_cbuffer(const HLSLEmitterContext *ctx, int buffer) {
    const struct HLSLThresholdMaskPlan *plan = ctx->threshold_mask_plan;
    if (!plan) {
        return false;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const HLSLThresholdMaskCandidate *candidate = &plan->entries[index].candidate;
        if (candidate->cutoffs[0].register_index == buffer ||
            candidate->levels[0].register_index == buffer) {
            return true;
        }
    }
    return false;
}

static bool emit_entry(HLSLEmitterContext *ctx, const ThresholdEntry *entry) {
    const HLSLThresholdMaskCandidate *candidate = &entry->candidate;
    char cutoffs[HLSL_THRESHOLD_COUNT][256];
    char levels[HLSL_THRESHOLD_COUNT][256];
    char index[256];
    char destination[256];
    for (unsigned slot = 0; slot < HLSL_THRESHOLD_COUNT; ++slot) {
        format_operand_hlsl(ctx,
            &candidate->cutoffs[slot],
            true,
            false,
            16,
            false,
            cutoffs[slot],
            sizeof(cutoffs[slot]));
        format_operand_hlsl(ctx,
            &candidate->levels[slot],
            false,
            false,
            16,
            false,
            levels[slot],
            sizeof(levels[slot]));
    }
    format_operand_hlsl(ctx, &candidate->index, false, true, 16, false, index, sizeof(index));
    const DXBCOperand *result = &candidate->destination;
    format_native_dest_operand_hlsl(
        ctx, result, result->destination_mask, false, destination, sizeof(destination));
    const HLSLBackingStorage storage =
        hlsl_operand_backing_storage(ctx, result, result->destination_mask, true);
    if (!sb_ok(ctx->sb) || storage == HLSL_BACKING_STORAGE_MIXED ||
        storage == HLSL_BACKING_STORAGE_INVALID) {
        return false;
    }
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "int %s[8] = {", entry->cutoffs_name);
    for (unsigned slot = 0; slot < HLSL_THRESHOLD_COUNT; ++slot) {
        sb_appendf(ctx->sb, "%s%s", slot ? ", " : "", cutoffs[slot]);
    }
    sb_append(ctx->sb, "};\n");
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float %s[8] = {", entry->levels_name);
    for (unsigned slot = 0; slot < HLSL_THRESHOLD_COUNT; ++slot) {
        sb_appendf(ctx->sb, "%s%s", slot ? ", " : "", levels[slot]);
    }
    sb_append(ctx->sb, "};\n");
    const char *cast = storage == HLSL_BACKING_STORAGE_FLOAT  ? "asfloat("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %s%s(%s, %s, %s) ? 0xFFFFFFFFu : 0u%s;\n",
        destination,
        cast,
        ctx->threshold_mask_plan->helper_name,
        index,
        entry->cutoffs_name,
        entry->levels_name,
        cast[0] ? ")" : "");
    return sb_ok(ctx->sb);
}

static bool emit_round_pair(HLSLEmitterContext *ctx, int instruction) {
    const USILInstruction *first = &ctx->program->instructions[instruction];
    DXBCOperand result = first->operands[0];
    result.destination_mask = 240;
    char scalar[256];
    char vector[256];
    char destination[256];
    format_operand_hlsl(ctx, &first->operands[1], false, false, 16, false, scalar, sizeof(scalar));
    format_operand_hlsl(
        ctx, &first[1].operands[1], false, false, 224, false, vector, sizeof(vector));
    format_native_dest_operand_hlsl(ctx, &result, 240, false, destination, sizeof(destination));
    const HLSLBackingStorage storage = hlsl_operand_backing_storage(ctx, &result, 240, true);
    if (!sb_ok(ctx->sb) || storage == HLSL_BACKING_STORAGE_MIXED ||
        storage == HLSL_BACKING_STORAGE_INVALID) {
        return false;
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %sround(float4(%s, %s))%s;\n",
        destination,
        cast,
        scalar,
        vector,
        cast[0] ? ")" : "");
    return sb_ok(ctx->sb);
}

int hlsl_threshold_mask_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLThresholdMaskPlan *plan = ctx->threshold_mask_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->round_count; ++index) {
        if (instruction == plan->round_pairs[index]) {
            return emit_round_pair(ctx, instruction) ? 1 : -1;
        }
        if (instruction == plan->round_pairs[index] + 1) {
            return 1;
        }
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const ThresholdEntry *entry = &plan->entries[index];
        if (instruction < entry->candidate.first_instruction ||
            instruction > entry->candidate.last_instruction) {
            continue;
        }
        if (instruction == entry->candidate.first_instruction && !emit_entry(ctx, entry)) {
            return -1;
        }
        return 1;
    }
    return 0;
}
