// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_normal_scale.h"
#include "hlsl_scalar_value.h"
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

bool hlsl_normal_unpack_reverses_product(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index >= ctx->program->instruction_count - 1) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int packed = code[0].operands[0].register_index;
    const int alpha_lane = usil_operand_source_component(&code[0].operands[2], 0);
    const DXBCOperand *axes = code[1].operands;
    const int axes_mask = axes->destination_mask;
    if (!hlsl_scalar_register(ctx, axes) || axes->type != OPERAND_TYPE_TEMP ||
        !plain(axes, false) || (axes_mask & ~240) || get_mask_component_count(axes_mask) != 2) {
        return false;
    }
    int lanes[2] = {0};
    unsigned components = 0;
    unsigned next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (axes_mask & (16 << lane)) {
            lanes[next] = lane;
            components |= next << (2 * lane);
            ++next;
        }
    }
    if (!shape(code, USIL_OP_MUL, 3) || !shape(code + 1, USIL_OP_MAD, 4) ||
        (alpha_lane != 2 && alpha_lane != 3) ||
        code[0].condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        code[1].condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index] ||
        ctx->skip_instruction[index + 1] || !destination(&code[0].operands[0], packed, 16) ||
        !source(&code[0].operands[1], packed, 16, 0, false) ||
        !source(&code[0].operands[2], packed, 16, (unsigned)alpha_lane, false) ||
        !source(&code[1].operands[1], packed, axes_mask, components, false) ||
        !literal(&code[1].operands[2], axes_mask, UINT32_C(0x40000000)) ||
        !literal(&code[1].operands[3], axes_mask, UINT32_C(0xbf800000))) {
        return false;
    }
    HLSLScalarValue red;
    HLSLScalarValue alpha;
    HLSLScalarValue decoded_red;
    HLSLScalarValue green;
    if (!hlsl_scalar_value(ctx, index, 1, 0, &red) ||
        !hlsl_scalar_value(ctx, index, 2, 0, &alpha) || red.variable < 0 || alpha.variable < 0 ||
        !hlsl_scalar_value(ctx, index + 1, 1, lanes[0], &decoded_red) ||
        !hlsl_scalar_value(ctx, index + 1, 1, lanes[1], &green) || decoded_red.variable < 0 ||
        green.variable < 0 || ctx->ssa.ssa_var_defs[decoded_red.variable] != index) {
        return false;
    }
    const int sampled = ctx->ssa.ssa_var_defs[red.variable];
    if (sampled < 0 || sampled >= index || index - sampled > 32 ||
        ctx->ssa.ssa_var_defs[alpha.variable] != sampled ||
        ctx->ssa.ssa_var_defs[green.variable] != sampled) {
        return false;
    }
    const USILInstruction *sample = ctx->program->instructions + sampled;
    const int block = ctx->cfg.instruction_block[index];
    const int sample_mask = sample->operands[0].destination_mask;
    if (!shape(sample, USIL_OP_SAMPLE, 4) || sample->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        ctx->skip_instruction[sampled] || (sample_mask & ~240) ||
        (sample_mask & (48 | (16 << alpha_lane))) != (48 | (16 << alpha_lane)) ||
        !destination(&sample->operands[0], packed, sample_mask) || block < 0 ||
        ctx->cfg.instruction_block[sampled] != block ||
        ctx->cfg.instruction_block[index + 1] != block ||
        sample->operands[2].type != OPERAND_TYPE_RESOURCE || !plain(&sample->operands[2], false)) {
        return false;
    }
    for (int operand = 0; operand < sample->operand_count; ++operand) {
        if (!plain(&sample->operands[operand], false)) {
            return false;
        }
    }
    for (int lane = 0; lane < 4; ++lane) {
        const int expected = lane < 2 ? lane : lane == alpha_lane ? 3 : 2;
        if ((sample_mask & (16 << lane)) &&
            usil_operand_source_component(&sample->operands[2], lane) != expected) {
            return false;
        }
    }
    return !ctx->inst_reg_is_scrambled ||
           (!hlsl_register_is_scrambled(ctx, sampled, packed) &&
               !hlsl_register_is_scrambled(ctx, index, packed) &&
               !hlsl_register_is_scrambled(ctx, index + 1, packed) &&
               !hlsl_register_is_scrambled(ctx, index + 1, axes->register_index));
}

typedef struct {
    int reg;
    int mask;
    int width;
    int components[3];
} NormalVector;

static bool vector_destination(const DXBCOperand *operand, int width, NormalVector *value) {
    if (!plain(operand, false) || !fixed_register(operand, OPERAND_TYPE_TEMP, 1) ||
        (operand->destination_mask & ~240) ||
        get_mask_component_count(operand->destination_mask) != width) {
        return false;
    }
    *value = (NormalVector){
        .reg = operand->register_index, .mask = operand->destination_mask, .width = width};
    int next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (operand->destination_mask & (16 << lane)) {
            value->components[next++] = lane;
        }
    }
    return true;
}

static bool vector_source(const DXBCOperand *operand, const NormalVector *value, int mask) {
    if (get_mask_component_count(mask) != value->width) {
        return false;
    }
    unsigned components = 0;
    int next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (mask & (16 << lane)) {
            components |= (unsigned)value->components[next++] << (2 * lane);
        }
    }
    return source(operand, value->reg, mask, components, false);
}

/* Track the two decoded axes, product lanes, radial scalar and normalized
 * tuple independently. The compiler may pack them into different registers
 * or masks while preserving this bounded same-block dependency graph. */
static bool matches(HLSLEmitterContext *ctx, int start) {
    const USILProgram *program = ctx->program;
    if (start < 1 || start > program->instruction_count - NORMAL_REGION_LENGTH ||
        !ctx->cfg.instruction_block || !ctx->ssa.operand_ssa_vars) {
        return false;
    }
    const USILInstruction *physical = &program->instructions[start];
    const bool early_sum = physical[3].opcode == USIL_OP_MAD;
    const int sum_index = early_sum ? 3 : 7;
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
    const int block = ctx->cfg.instruction_block[start];
    for (int index = 0; index < NORMAL_REGION_LENGTH; ++index) {
        if (physical[index].operand_count < 0 ||
            physical[index].operand_count > DXBC_MAX_OPERANDS ||
            !shape(code + index, opcodes[index], operands[index]) || block < 0 ||
            ctx->cfg.instruction_block[start + index] != block) {
            return false;
        }
        for (int operand = 0; operand < physical[index].operand_count; ++operand) {
            const DXBCOperand *value = &physical[index].operands[operand];
            if (value->type != OPERAND_TYPE_TEMP) {
                continue;
            }
            const int reg = value->register_index;
            if (reg < 0 || reg >= ctx->temp_state_count || is_register_decomposed(ctx, reg) ||
                (ctx->inst_reg_is_scrambled &&
                    hlsl_register_is_scrambled(ctx, start + index, reg))) {
                return false;
            }
        }
    }
    const int packed = code[0].operands[0].register_index;
    const int alpha = usil_operand_source_component(&code[0].operands[2], 0);
    const USILInstruction *sample = physical - 1;
    if (alpha < 2 || alpha > 3 || !shape(sample, USIL_OP_SAMPLE_L, 5) ||
        !plain(&sample->operands[0], false) ||
        !fixed_register(&sample->operands[0], OPERAND_TYPE_TEMP, 1) ||
        sample->operands[0].register_index != packed ||
        (sample->operands[0].destination_mask & (48 | (16 << alpha))) != (48 | (16 << alpha)) ||
        usil_operand_source_component(&sample->operands[2], 0) != 0 ||
        usil_operand_source_component(&sample->operands[2], 1) != 1 ||
        usil_operand_source_component(&sample->operands[2], alpha) != 3 ||
        ctx->cfg.instruction_block[start - 1] != block) {
        return false;
    }
    NormalVector decoded;
    NormalVector product;
    NormalVector combined;
    NormalVector scalar;
    NormalVector length;
    NormalVector normalized;
    NormalVector last_axis;
    if (!vector_destination(&code[1].operands[0], 2, &decoded) ||
        !vector_destination(&code[2].operands[0], 2, &product) ||
        !vector_destination(&code[3].operands[0], 1, &scalar) ||
        !vector_destination(&code[7].operands[0], 2, &combined) ||
        !vector_destination(&code[8].operands[0], 1, &last_axis) || last_axis.reg != combined.reg ||
        (last_axis.mask & combined.mask) || !vector_destination(&code[9].operands[0], 1, &length) ||
        !vector_destination(&code[11].operands[0], 3, &normalized)) {
        return false;
    }
    const NormalVector sampled_axes = {.reg = packed, .width = 2, .components = {0, 1}};
    const NormalVector base = {
        .reg = code[7].operands[3].register_index, .width = 2, .components = {0, 1}};
    NormalVector result = combined;
    result.width = 3;
    result.components[2] = last_axis.components[0];
    const unsigned scalar_components = (unsigned)scalar.components[0] * 0x55;
    const unsigned length_components = (unsigned)length.components[0] * 0x55;
    if (!destination(&code[0].operands[0], packed, 16) ||
        !source(&code[0].operands[1], packed, 16, 0x00, false) ||
        !source(&code[0].operands[2], packed, 16, (unsigned)alpha * 0x55, false) ||
        !vector_source(&code[1].operands[1], &sampled_axes, decoded.mask) ||
        !literal(&code[1].operands[2], decoded.mask, UINT32_C(0x40000000)) ||
        !literal(&code[1].operands[3], decoded.mask, UINT32_C(0xbf800000)) ||
        !vector_source(&code[2].operands[1], &decoded, product.mask) ||
        !scale(&code[2].operands[2]) || !vector_source(&code[3].operands[1], &product, 48) ||
        !vector_source(&code[3].operands[2], &product, 48) ||
        !destination(&code[4].operands[0], scalar.reg, scalar.mask) ||
        !source(&code[4].operands[1], scalar.reg, scalar.mask, scalar_components, false) ||
        !literal(&code[4].operands[2], scalar.mask, UINT32_C(0x3f800000)) ||
        !destination(&code[5].operands[0], scalar.reg, scalar.mask) ||
        !source(&code[5].operands[1], scalar.reg, scalar.mask, scalar_components, true) ||
        !literal(&code[5].operands[2], scalar.mask, UINT32_C(0x3f800000)) ||
        !destination(&code[6].operands[0], scalar.reg, scalar.mask) ||
        !source(&code[6].operands[1], scalar.reg, scalar.mask, scalar_components, false) ||
        !vector_source(&code[7].operands[1], &decoded, combined.mask) ||
        !scale(&code[7].operands[2]) ||
        code[2].operands[2].register_index != code[7].operands[2].register_index ||
        code[2].operands[2].index_values[1] != code[7].operands[2].index_values[1] ||
        code[2].operands[2].swizzle[0] != code[7].operands[2].swizzle[0] ||
        !vector_source(&code[7].operands[3], &base, combined.mask) ||
        !source(&code[8].operands[1], scalar.reg, last_axis.mask, scalar_components, false) ||
        !source(&code[8].operands[2], base.reg, last_axis.mask, 0xaa, false) ||
        !vector_source(&code[9].operands[1], &result, 112) ||
        !vector_source(&code[9].operands[2], &result, 112) ||
        !destination(&code[10].operands[0], length.reg, length.mask) ||
        !source(&code[10].operands[1], length.reg, length.mask, length_components, false) ||
        !source(&code[11].operands[1], length.reg, normalized.mask, length_components, false) ||
        !vector_source(&code[11].operands[2], &result, normalized.mask)) {
        return false;
    }
    for (int lane = 0; lane < 2; ++lane) {
        const int product_definition =
            hlsl_operand_definition(ctx, start + 2, 1, product.components[lane]);
        const int sum_definition =
            hlsl_operand_definition(ctx, start + sum_index, 1, combined.components[lane]);
        if (product_definition != start + 1 || sum_definition != product_definition) {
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
