// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_normal_scale.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { NORMAL_REGION_LENGTH = 12, NORMAL_PLAN_LIMIT = 16 };

typedef struct {
    int first;
    int sum;
    char product_name[96];
} NormalScaleEntry;

struct HLSLNormalScalePlan {
    NormalScaleEntry entries[NORMAL_PLAN_LIMIT];
    unsigned count;
};

static bool plain(const DXBCOperand *operand, bool negate) {
    return operand->has_neg == negate && !operand->has_abs && !operand->min_precision &&
           !operand->rel_op0 && !operand->rel_op1 && !operand->rel_op2 &&
           ((!operand->extended_token_count && !operand->extended_tokens) ||
               (negate && operand->extended_token_count == 1 && operand->extended_tokens &&
                   operand->extended_tokens[0] == UINT32_C(0x41)));
}

static bool fixed_register(const DXBCOperand *operand, DXBCOperandType type, int dimensions) {
    if (operand->type != type || operand->register_index < 0 ||
        operand->register_index_dim != dimensions ||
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

static bool destination(const DXBCOperand *operand, int reg, int mask) {
    return plain(operand, false) && fixed_register(operand, OPERAND_TYPE_TEMP, 1) &&
           operand->register_index == reg && operand->destination_mask == mask;
}

static bool source(
    const DXBCOperand *operand, int reg, int mask, unsigned components, bool negate) {
    if (!plain(operand, negate) || !fixed_register(operand, OPERAND_TYPE_TEMP, 1) ||
        operand->register_index != reg) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if ((mask & (16 << lane)) &&
            usil_operand_source_component(operand, lane) != (int)((components >> (lane * 2)) & 3)) {
            return false;
        }
    }
    return true;
}

static bool literal(const DXBCOperand *operand, int mask, uint32_t bits) {
    if (!plain(operand, false) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        (operand->imm_value_count != 1 && operand->imm_value_count != 4) ||
        operand->imm_value_count != operand->immediate_word_count) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (!(mask & (16 << lane))) {
            continue;
        }
        const int component = usil_operand_source_component(operand, lane);
        if (component < 0 || component > 3) {
            return false;
        }
        const int word = operand->imm_value_count == 1 ? 0 : component;
        if (operand->imm_values[word] != bits || operand->immediate_words[word] != bits) {
            return false;
        }
    }
    return true;
}

static bool scale(const DXBCOperand *operand) {
    return plain(operand, false) && fixed_register(operand, OPERAND_TYPE_CONSTANT_BUFFER, 2) &&
           operand->index_values[1] <= INT32_MAX &&
           operand->rel_offset0 == (int)operand->index_values[1] && is_replicate_swizzle(operand);
}

static bool shape(const USILInstruction *instruction, USILOpcode opcode, int operands) {
    return instruction->opcode == opcode && instruction->operand_count == operands &&
           !instruction->saturate && !instruction->precise_mask;
}

static int single_lane(int mask) {
    for (int lane = 0; lane < 4; ++lane) {
        if (mask == (16 << lane)) {
            return lane;
        }
    }
    return -1;
}

/* This fixed lane topology is the released scaled-normal graph. No source
 * spelling, shader name, resource name, or cbuffer offset is inferred. The
 * same-block writes keep all input definitions stable through the reused MAD. */
static bool matches(HLSLEmitterContext *ctx, int start) {
    const USILProgram *program = ctx->program;
    if (start < 1 || start > program->instruction_count - NORMAL_REGION_LENGTH ||
        !ctx->cfg.instruction_block || !ctx->ssa.operand_ssa_vars) {
        return false;
    }
    const USILInstruction *physical = &program->instructions[start];
    const bool early_sum = physical[3].opcode == USIL_OP_MAD;
    const int sum_index = early_sum ? 3 : 7;
    /* Canonical roles are a matcher view. Emission retains physical order
     * and every original write, including the scaled product's destination. */
    USILInstruction ordered[NORMAL_REGION_LENGTH];
    for (int index = 0; index < NORMAL_REGION_LENGTH; ++index) {
        int selected = index;
        if (early_sum && index >= 3 && index <= 6) {
            selected = index + 1;
        }
        if (early_sum && index == 7) {
            selected = 3;
        }
        ordered[index] = physical[selected];
    }
    const USILInstruction *code = ordered;
    static const USILOpcode opcodes[NORMAL_REGION_LENGTH] = {USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MUL,
        USIL_OP_DP2,
        USIL_OP_MIN,
        USIL_OP_ADD,
        USIL_OP_SQRT,
        USIL_OP_MAD,
        USIL_OP_MUL,
        USIL_OP_DP3,
        USIL_OP_RSQ,
        USIL_OP_MUL};
    static const int operands[NORMAL_REGION_LENGTH] = {3, 4, 3, 3, 3, 3, 2, 4, 3, 3, 2, 3};
    const int packed = code[0].operands[0].register_index;
    const int combined = code[7].operands[0].register_index;
    const int base = code[7].operands[3].register_index;
    const int scalar = code[3].operands[0].register_index;
    const int scalar_mask = code[3].operands[0].destination_mask;
    const int scalar_lane = single_lane(scalar_mask);
    const int length_reg = code[9].operands[0].register_index;
    const int length_mask = code[9].operands[0].destination_mask;
    const int length_lane = single_lane(length_mask);
    const int normalized = code[11].operands[0].register_index;
    const int alpha = usil_operand_source_component(&code[0].operands[2], 0);
    if (scalar_lane < 0 || length_lane < 0 || alpha < 2 || alpha > 3) {
        return false;
    }
    const unsigned scalar_components = (unsigned)scalar_lane * 0x55;
    const unsigned length_components = (unsigned)length_lane * 0x55;
    if (packed == combined || packed == base || combined == base || packed < 0 || combined < 0 ||
        base < 0 || packed >= ctx->temp_state_count || combined >= ctx->temp_state_count ||
        base >= ctx->temp_state_count || is_register_decomposed(ctx, packed) ||
        is_register_decomposed(ctx, combined) || is_register_decomposed(ctx, base) || scalar < 0 ||
        scalar >= ctx->temp_state_count || length_reg < 0 || length_reg >= ctx->temp_state_count ||
        normalized < 0 || normalized >= ctx->temp_state_count ||
        is_register_decomposed(ctx, scalar) || is_register_decomposed(ctx, length_reg) ||
        is_register_decomposed(ctx, normalized)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[start];
    for (int index = 0; index < NORMAL_REGION_LENGTH; ++index) {
        if (!shape(code + index, opcodes[index], operands[index]) || block < 0 ||
            ctx->cfg.instruction_block[start + index] != block ||
            (ctx->inst_reg_is_scrambled &&
                (hlsl_register_is_scrambled(ctx, start + index, packed) ||
                    hlsl_register_is_scrambled(ctx, start + index, combined) ||
                    hlsl_register_is_scrambled(ctx, start + index, base) ||
                    hlsl_register_is_scrambled(ctx, start + index, scalar) ||
                    hlsl_register_is_scrambled(ctx, start + index, length_reg) ||
                    hlsl_register_is_scrambled(ctx, start + index, normalized)))) {
            return false;
        }
    }
    const USILInstruction *sample = physical - 1;
    if (!shape(sample, USIL_OP_SAMPLE_L, 5) || !plain(&sample->operands[0], false) ||
        !fixed_register(&sample->operands[0], OPERAND_TYPE_TEMP, 1) ||
        sample->operands[0].register_index != packed ||
        (sample->operands[0].destination_mask & (48 | (16 << alpha))) != (48 | (16 << alpha)) ||
        usil_operand_source_component(&sample->operands[2], 0) != 0 ||
        usil_operand_source_component(&sample->operands[2], 1) != 1 ||
        usil_operand_source_component(&sample->operands[2], alpha) != 3 ||
        ctx->cfg.instruction_block[start - 1] != block) {
        return false;
    }
    if (!destination(&code[0].operands[0], packed, 16) ||
        !source(&code[0].operands[1], packed, 16, 0x00, false) ||
        !source(&code[0].operands[2], packed, 16, (unsigned)alpha * 0x55, false) ||
        !destination(&code[1].operands[0], packed, 48) ||
        !source(&code[1].operands[1], packed, 48, 0xe4, false) ||
        !literal(&code[1].operands[2], 48, UINT32_C(0x40000000)) ||
        !literal(&code[1].operands[3], 48, UINT32_C(0xbf800000)) ||
        !destination(&code[2].operands[0], packed, 192) ||
        !source(&code[2].operands[1], packed, 192, 0x40, false) || !scale(&code[2].operands[2]) ||
        !destination(&code[3].operands[0], scalar, scalar_mask) ||
        !source(&code[3].operands[1], packed, 48, 0x0e, false) ||
        !source(&code[3].operands[2], packed, 48, 0x0e, false) ||
        !destination(&code[4].operands[0], scalar, scalar_mask) ||
        !source(&code[4].operands[1], scalar, scalar_mask, scalar_components, false) ||
        !literal(&code[4].operands[2], scalar_mask, UINT32_C(0x3f800000)) ||
        !destination(&code[5].operands[0], scalar, scalar_mask) ||
        !source(&code[5].operands[1], scalar, scalar_mask, scalar_components, true) ||
        !literal(&code[5].operands[2], scalar_mask, UINT32_C(0x3f800000)) ||
        !destination(&code[6].operands[0], scalar, scalar_mask) ||
        !source(&code[6].operands[1], scalar, scalar_mask, scalar_components, false) ||
        !destination(&code[7].operands[0], combined, 48) ||
        !source(&code[7].operands[1], packed, 48, 0xe4, false) || !scale(&code[7].operands[2]) ||
        code[2].operands[2].register_index != code[7].operands[2].register_index ||
        code[2].operands[2].index_values[1] != code[7].operands[2].index_values[1] ||
        code[2].operands[2].swizzle[0] != code[7].operands[2].swizzle[0] ||
        !source(&code[7].operands[3], base, 48, 0xe4, false) ||
        !destination(&code[8].operands[0], combined, 64) ||
        !source(&code[8].operands[1], scalar, 64, scalar_components, false) ||
        !source(&code[8].operands[2], base, 64, 0xaa, false) ||
        !destination(&code[9].operands[0], length_reg, length_mask) ||
        !source(&code[9].operands[1], combined, 112, 0xe4, false) ||
        !source(&code[9].operands[2], combined, 112, 0xe4, false) ||
        !destination(&code[10].operands[0], length_reg, length_mask) ||
        !source(&code[10].operands[1], length_reg, length_mask, length_components, false) ||
        !destination(&code[11].operands[0], normalized, 112) ||
        !source(&code[11].operands[1], length_reg, 112, length_components, false) ||
        !source(&code[11].operands[2], combined, 112, 0xe4, false)) {
        return false;
    }
    for (int lane = 0; lane < 2; ++lane) {
        const int product = hlsl_operand_definition(ctx, start + 2, 1, lane + 2);
        const int sum = hlsl_operand_definition(ctx, start + sum_index, 1, lane);
        if (product != start + 1 || sum != product) {
            return false;
        }
    }
    return true;
}

static bool admitted(const HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || !ctx->program->instructions ||
        ctx->program->instruction_count <= 0 ||
        ctx->program->instruction_alloc < ctx->program->instruction_count ||
        ctx->cfg.instruction_count != ctx->program->instruction_count ||
        ctx->ssa.instruction_count != ctx->program->instruction_count ||
        !ctx->ssa.operand_ssa_vars || !ctx->ssa.ssa_var_defs || !ctx->cfg.instruction_block ||
        ctx->temp_state_count < ctx->program->temp_count ||
        (ctx->emit_mode == HLSL_EMIT_MODE_READABLE &&
            (!ctx->has_decomposition || !ctx->decompositions))) {
        return false;
    }
    const USILProgram *program = ctx->program;
    if ((ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE && ctx->emit_mode != HLSL_EMIT_MODE_READABLE) ||
        program->program_type != DXBC_PROGRAM_TYPE_VERTEX || !program->has_stage_contract ||
        !program->has_parsed_signature_authority || program->shader_model_minor ||
        ((program->shader_model_major != 4 || strcmp(program->shader_type_model, "vs_4_0")) &&
            (program->shader_model_major != 5 || strcmp(program->shader_type_model, "vs_5_0"))) ||
        program->instruction_count > 4096 || ctx->expression_source_map ||
        ctx->matrix_use_capture || ctx->stage_coverage || ctx->source_quality_forward_observer) {
        return false;
    }
    return true;
}

bool hlsl_normal_scale_matches(HLSLEmitterContext *ctx, int first) {
    return admitted(ctx) && matches(ctx, first);
}

bool hlsl_normal_scale_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->normal_scale_plan) {
        return false;
    }
    if (!admitted(ctx)) {
        return true;
    }
    const USILProgram *program = ctx->program;
    struct HLSLNormalScalePlan *plan = NULL;
    for (int index = 1; index <= program->instruction_count - NORMAL_REGION_LENGTH; ++index) {
        if (program->instructions[index].opcode != USIL_OP_MUL ||
            (plan && plan->count == NORMAL_PLAN_LIMIT) || !matches(ctx, index)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        NormalScaleEntry *entry = &plan->entries[plan->count];
        char name[80];
        const int length = snprintf(name, sizeof(name), "dxbc_normal_scale_%d", index);
        if (length < 0 || (size_t)length >= sizeof(name) ||
            !hlsl_allocate_interface_name(ctx, name, entry->product_name)) {
            free(plan);
            return false;
        }
        entry->first = index;
        entry->sum = index + (program->instructions[index + 3].opcode == USIL_OP_MAD ? 3 : 7);
        ++plan->count;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const NormalScaleEntry entry = plan->entries[index];
        if (hlsl_compiler_reserve_region(
                ctx, entry.first, entry.first + NORMAL_REGION_LENGTH - 1)) {
            ctx->compiler_model.swap_binary_operands[entry.first] = 1;
            ctx->compiler_model.swap_binary_operands[entry.first + 8] = 1;
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->normal_scale_plan = plan;
    return true;
}

void hlsl_normal_scale_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->normal_scale_plan);
        ctx->normal_scale_plan = NULL;
    }
}

static bool emit_named_product(
    HLSLEmitterContext *ctx, const NormalScaleEntry *entry, int instruction) {
    const USILInstruction *code = &ctx->program->instructions[instruction];
    const bool product = instruction == entry->first + 2;
    const int mask = code->operands[0].destination_mask;
    char first[256];
    char second[256];
    char destination_text[256];
    format_operand_hlsl(
        ctx, &code->operands[product ? 1 : 3], false, false, mask, false, first, sizeof(first));
    if (product) {
        format_operand_hlsl(
            ctx, &code->operands[2], false, false, mask, false, second, sizeof(second));
    }
    format_native_dest_operand_hlsl(
        ctx, &code->operands[0], mask, false, destination_text, sizeof(destination_text));
    const HLSLBackingStorage storage =
        hlsl_operand_backing_storage(ctx, &code->operands[0], mask, true);
    if (!sb_ok(ctx->sb) || storage == HLSL_BACKING_STORAGE_MIXED ||
        storage == HLSL_BACKING_STORAGE_INVALID) {
        return false;
    }
    if (product) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "float2 %s = %s * %s;\n", entry->product_name, first, second);
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %s%s%s%s%s;\n",
        destination_text,
        cast,
        entry->product_name,
        product ? "" : " + ",
        product ? "" : first,
        cast[0] ? ")" : "");
    return sb_ok(ctx->sb);
}

int hlsl_normal_scale_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLNormalScalePlan *plan = ctx->normal_scale_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const NormalScaleEntry *entry = &plan->entries[index];
        if (instruction == entry->first + 2 || instruction == entry->sum) {
            return emit_named_product(ctx, entry, instruction) ? 1 : -1;
        }
    }
    return 0;
}
