// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

static bool response_instruction_shape(
    HLSLEmitterContext *ctx, int index, USILOpcode opcode, int count, bool saturated) {
    if (index < 0 || index >= ctx->program->instruction_count) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    return code->opcode == opcode && code->operand_count == count && code->saturate == saturated &&
           !code->precise_mask && code->condition_test == DXBC_INSTRUCTION_TEST_NONE &&
           usil_instruction_shape_valid(ctx->program, code) && !ctx->skip_instruction[index] &&
           ctx->compiler_model.claim_owner[index] < 0;
}

static bool plain_instruction(
    HLSLEmitterContext *ctx, int index, USILOpcode opcode, int count, int negative_operand) {
    if (!response_instruction_shape(ctx, index, opcode, count, false)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    for (int operand = 0; operand < count; ++operand) {
        if (!hlsl_scalar_modifier(
                code->operands + operand, operand == negative_operand ? 1u : 0u)) {
            return false;
        }
    }
    return true;
}

static bool source_from(
    HLSLEmitterContext *ctx, int index, int operand, int lane, int producer, int producer_lane) {
    const DXBCOperand *value = &ctx->program->instructions[index].operands[operand];
    const DXBCOperand *destination = &ctx->program->instructions[producer].operands[0];
    HLSLScalarValue source;
    return value->type == OPERAND_TYPE_TEMP && hlsl_scalar_register(ctx, value) &&
           value->register_index == destination->register_index &&
           (destination->destination_mask & (16 << producer_lane)) &&
           usil_operand_source_component(value, lane) == producer_lane &&
           hlsl_scalar_value(ctx, index, operand, lane, &source) && source.variable >= 0 &&
           ctx->ssa.ssa_var_defs[source.variable] == producer;
}

static bool same_value(HLSLEmitterContext *ctx,
    int first,
    int operand,
    int lane,
    int second,
    int other_operand,
    int other_lane) {
    HLSLScalarValue left;
    HLSLScalarValue right;
    return hlsl_scalar_value(ctx, first, operand, lane, &left) &&
           hlsl_scalar_value(ctx, second, other_operand, other_lane, &right) &&
           hlsl_scalar_equal(&left, &right);
}

/* Keep the packed MUL and ADD spelling through the intervening bit mask.
 * The mask, condition and both alternatives retain their original operations. */
static bool masked_color_packet(HLSLEmitterContext *ctx, int index) {
    if (!ctx->use_uint_temps || index < 1 || index > ctx->program->instruction_count - 4 ||
        !plain_instruction(ctx, index - 1, USIL_OP_MUL, 3, -1) ||
        !plain_instruction(ctx, index, USIL_OP_MUL, 3, -1) ||
        !plain_instruction(ctx, index + 1, USIL_OP_AND, 3, -1) ||
        !plain_instruction(ctx, index + 2, USIL_OP_ADD, 3, -1) ||
        !plain_instruction(ctx, index + 3, USIL_OP_MOVC, 4, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int block = ctx->cfg.instruction_block[index];
    const DXBCOperand *uniform = &code[-1].operands[2];
    const DXBCOperand *condition = &code[3].operands[1];
    if (block < 0 || !hlsl_scalar_fixed_cbuffer(uniform) || !hlsl_scalar_fixed_cbuffer(condition) ||
        code[0].operands[1].type != OPERAND_TYPE_TEMP ||
        code[2].operands[2].type != OPERAND_TYPE_TEMP ||
        code[1].operands[2].type != OPERAND_TYPE_INPUT ||
        !hlsl_scalar_register(ctx, &code[1].operands[2])) {
        return false;
    }
    for (int offset = -1; offset <= 3; ++offset) {
        const DXBCOperand *destination = &code[offset].operands[0];
        if (ctx->cfg.instruction_block[index + offset] != block ||
            destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
            destination->destination_mask != 176 ||
            destination->register_index != code[0].operands[0].register_index) {
            return false;
        }
    }
    int packed_lane = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(176 & (16 << lane))) {
            continue;
        }
        if (usil_operand_source_component(uniform, lane) != packed_lane ||
            usil_operand_source_component(&code[0].operands[1], lane) != packed_lane ||
            !same_value(ctx, index - 1, 1, 0, index - 1, 1, lane) ||
            usil_operand_source_component(condition, lane) !=
                usil_operand_source_component(condition, 0) ||
            usil_operand_source_component(&code[1].operands[2], lane) !=
                usil_operand_source_component(&code[1].operands[2], 0) ||
            !source_from(ctx, index, 2, lane, index - 1, lane) ||
            !source_from(ctx, index + 1, 1, lane, index, lane) ||
            !source_from(ctx, index + 2, 1, lane, index + 1, lane) ||
            !source_from(ctx, index + 3, 2, lane, index + 2, lane) ||
            !same_value(ctx, index + 2, 2, lane, index + 3, 3, lane)) {
            return false;
        }
        ++packed_lane;
    }
    return true;
}

static int scalar_lane(const DXBCOperand *destination) {
    for (int lane = 0; lane < 4; ++lane) {
        if (destination->destination_mask == (16 << lane)) {
            return lane;
        }
    }
    return -1;
}

static bool one_literal(const DXBCOperand *value, int mask) {
    if (value->type != OPERAND_TYPE_IMMEDIATE32 || value->register_index_dim ||
        (value->imm_value_count != 1 && value->imm_value_count != 4) ||
        value->imm_value_count != value->immediate_word_count) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (!(mask & (16 << lane))) {
            continue;
        }
        const int component = usil_operand_source_component(value, lane);
        if (component < 0) {
            return false;
        }
        const int word = value->imm_value_count == 1 ? 0 : component;
        if (value->imm_values[word] != UINT32_C(0x3f800000) ||
            value->immediate_words[word] != UINT32_C(0x3f800000)) {
            return false;
        }
    }
    return true;
}

/* Two scalar weights feed the complete fifth-power color response. Preserve
 * the second weight's factors before its destination carries the complement. */
static bool scalar_response_weight(HLSLEmitterContext *ctx, int index) {
    if (index < 1 || index > ctx->program->instruction_count - 9) {
        return false;
    }
    const USILOpcode opcodes[] = {USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MUL};
    const int block = ctx->cfg.instruction_block[index];
    int lanes[10] = {0};
    for (int step = 0; step < 10; ++step) {
        const int current = index - 1 + step;
        const USILInstruction *code = ctx->program->instructions + current;
        const bool vector = step == 4 || step >= 7;
        if (block < 0 || ctx->cfg.instruction_block[current] != block ||
            !plain_instruction(
                ctx, current, opcodes[step], step == 8 ? 4 : 3, step == 3 || step == 4 ? 1 : -1) ||
            code->operands[0].type != OPERAND_TYPE_TEMP ||
            !hlsl_scalar_register(ctx, &code->operands[0]) ||
            (vector ? code->operands[0].destination_mask != 112
                    : (lanes[step] = scalar_lane(&code->operands[0])) < 0)) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *destination = &code[0].operands[0];
    if (code[0].operands[1].type != OPERAND_TYPE_TEMP ||
        code[0].operands[2].type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, &code[0].operands[1]) ||
        !hlsl_scalar_register(ctx, &code[0].operands[2]) ||
        code[0].operands[2].register_index != destination->register_index ||
        usil_operand_source_component(&code[0].operands[2], lanes[1]) != lanes[1] ||
        !source_from(ctx, index + 1, 1, lanes[2], index - 1, lanes[0]) ||
        !source_from(ctx, index + 1, 2, lanes[2], index, lanes[1]) ||
        !one_literal(&code[2].operands[2], code[2].operands[0].destination_mask) ||
        !one_literal(&code[3].operands[2], 112)) {
        return false;
    }
    for (int operand = 1; operand <= 2; ++operand) {
        if (!source_from(ctx, index + 4, operand, lanes[5], index + 2, lanes[3]) ||
            !source_from(ctx, index + 5, operand, lanes[6], index + 4, lanes[5])) {
            return false;
        }
    }
    for (int lane = 0; lane < 3; ++lane) {
        if (!source_from(ctx, index + 6, 2, lane, index + 3, lane) ||
            !source_from(ctx, index + 6, 1, lane, index + 5, lanes[6]) ||
            !source_from(ctx, index + 7, 1, lane, index + 6, lane) ||
            !source_from(ctx, index + 7, 2, lane, index + 2, lanes[3]) ||
            !same_value(ctx, index + 3, 1, lane, index + 7, 3, lane) ||
            !source_from(ctx, index + 8, 2, lane, index + 7, lane) ||
            !source_from(ctx, index + 8, 1, lane, index + 1, lanes[2])) {
            return false;
        }
    }
    return true;
}

/* A scalar product scales RGB before the same blended RGBA value supplies
 * color and alpha. Keep the two packed scalar factors' decoded source order. */
static bool modulated_color_weight(HLSLEmitterContext *ctx, int index) {
    if (index < 1 || index > ctx->program->instruction_count - 4 ||
        !plain_instruction(ctx, index - 1, USIL_OP_MAD, 4, -1) ||
        !plain_instruction(ctx, index, USIL_OP_MUL, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *weight = &code[0].operands[0];
    const DXBCOperand *blend = &code[-1].operands[0];
    const int lane = scalar_lane(weight);
    const int block = ctx->cfg.instruction_block[index];
    if (lane < 0 || block < 0 || ctx->cfg.instruction_block[index - 1] != block ||
        weight->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, weight) ||
        blend->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, blend) ||
        blend->destination_mask != 240 || blend->register_index == weight->register_index ||
        code[0].operands[1].type != OPERAND_TYPE_TEMP ||
        code[0].operands[2].type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, &code[0].operands[1]) ||
        !hlsl_scalar_register(ctx, &code[0].operands[2]) ||
        code[0].operands[1].register_index != weight->register_index ||
        code[0].operands[2].register_index != weight->register_index ||
        usil_operand_source_component(&code[0].operands[1], lane) != lane ||
        usil_operand_source_component(&code[0].operands[2], lane) == lane ||
        !hlsl_scalar_fixed_cbuffer(&code[1].operands[2])) {
        return false;
    }
    for (int offset = 1; offset <= 3; ++offset) {
        const DXBCOperand *destination = &code[offset].operands[0];
        if (!plain_instruction(ctx, index + offset, USIL_OP_MUL, 3, -1) ||
            ctx->cfg.instruction_block[index + offset] != block ||
            destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
            destination->register_index != weight->register_index ||
            destination->destination_mask != 112) {
            return false;
        }
    }
    for (int component = 0; component < 3; ++component) {
        if (!source_from(ctx, index + 1, 1, component, index, lane) ||
            usil_operand_source_component(&code[1].operands[2], component) != component ||
            !source_from(ctx, index + 2, 1, component, index + 1, component) ||
            !source_from(ctx, index + 2, 2, component, index - 1, component) ||
            !source_from(ctx, index + 3, 1, component, index - 1, 3) ||
            !source_from(ctx, index + 3, 2, component, index + 2, component)) {
            return false;
        }
    }
    return true;
}

/* A three-channel response uses one uniform's RGB and alpha before a packed
 * accumulation. Preserve the decoded modulation factors through that complete
 * chain; all arithmetic and physical writes remain at their original sites. */
static bool modulated_rgb_response(HLSLEmitterContext *ctx, int index) {
    if (!ctx->use_uint_temps || index < 3 || index > ctx->program->instruction_count - 2) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    const USILOpcode opcodes[5] = {USIL_OP_MAD, USIL_OP_MUL, USIL_OP_MUL, USIL_OP_MUL, USIL_OP_MAD};
    for (int item = 0; item < 5; ++item) {
        const int current = index - 3 + item;
        if (block < 0 || ctx->cfg.instruction_block[current] != block ||
            !plain_instruction(
                ctx, current, opcodes[item], item == 0 || item == 4 ? 4 : 3, item == 0 ? 1 : -1)) {
            return false;
        }
        const DXBCOperand *destination = &ctx->program->instructions[current].operands[0];
        if (destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination)) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *color = &code[0].operands[0];
    const DXBCOperand *alpha = &code[-1].operands[0];
    const DXBCOperand *rgb_uniform = &code[-2].operands[2];
    const DXBCOperand *alpha_uniform = &code[-1].operands[2];
    const DXBCOperand *coefficient = &code[-3].operands[2];
    const int alpha_lane = scalar_lane(alpha);
    HLSLScalarValue scalar_weight;
    if (alpha_lane < 0 || color->destination_mask != 112 ||
        (alpha->register_index == color->register_index &&
            (color->destination_mask & alpha->destination_mask)) ||
        code[-3].operands[0].register_index != color->register_index ||
        code[-3].operands[0].destination_mask != 112 ||
        code[-2].operands[0].register_index != color->register_index ||
        code[-2].operands[0].destination_mask != 112 ||
        (code[1].operands[0].destination_mask & ~240) ||
        get_mask_component_count(code[1].operands[0].destination_mask) != 3 ||
        code[0].operands[1].type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, &code[0].operands[1]) ||
        code[0].operands[1].register_index == color->register_index ||
        code[0].operands[1].register_index == alpha->register_index ||
        code[-1].operands[1].type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, &code[-1].operands[1]) ||
        !is_replicate_swizzle(&code[-1].operands[1]) ||
        !hlsl_scalar_value(ctx, index - 1, 1, alpha_lane, &scalar_weight) ||
        code[-3].operands[3].type != OPERAND_TYPE_TEMP ||
        !is_replicate_swizzle(&code[-3].operands[3]) || !hlsl_scalar_fixed_cbuffer(rgb_uniform) ||
        !hlsl_scalar_fixed_cbuffer(alpha_uniform) || !hlsl_scalar_fixed_cbuffer(coefficient) ||
        !is_replicate_swizzle(coefficient) ||
        rgb_uniform->register_index != alpha_uniform->register_index ||
        rgb_uniform->rel_offset0 != alpha_uniform->rel_offset0 ||
        usil_operand_source_component(alpha_uniform, alpha_lane) != 3) {
        return false;
    }
    int output_lane = 0;
    unsigned response_lanes = 0;
    for (int lane = 0; lane < 3; ++lane) {
        while (!(code[1].operands[0].destination_mask & (16 << output_lane))) {
            ++output_lane;
        }
        HLSLScalarValue response;
        HLSLScalarValue modulation;
        HLSLScalarValue base;
        const DXBCOperand *response_source = &code[-3].operands[1];
        const DXBCOperand *old_alpha = &code[-3].operands[3];
        const DXBCOperand *base_source = &code[1].operands[3];
        const int response_lane = usil_operand_source_component(response_source, lane);
        if (response_source->type != OPERAND_TYPE_TEMP || response_lane < 0 || response_lane > 3 ||
            (response_lanes & (1u << response_lane)) ||
            !hlsl_scalar_value(ctx, index - 3, 1, lane, &response) ||
            old_alpha->type != OPERAND_TYPE_TEMP ||
            !hlsl_scalar_value(ctx, index - 3, 3, lane, &base) ||
            !source_from(ctx, index - 2, 1, lane, index - 3, lane) ||
            usil_operand_source_component(rgb_uniform, lane) != lane ||
            usil_operand_source_component(&code[0].operands[1], lane) != lane ||
            !hlsl_scalar_value(ctx, index, 1, lane, &modulation) ||
            !source_from(ctx, index, 2, lane, index - 2, lane) ||
            !source_from(ctx, index + 1, 1, output_lane, index, lane) ||
            !source_from(ctx, index + 1, 2, output_lane, index - 1, alpha_lane) ||
            base_source->type != OPERAND_TYPE_TEMP ||
            base_source->register_index != code[1].operands[0].register_index ||
            usil_operand_source_component(base_source, output_lane) != output_lane ||
            !hlsl_scalar_value(ctx, index + 1, 3, output_lane, &base)) {
            return false;
        }
        response_lanes |= 1u << response_lane;
        ++output_lane;
    }
    return true;
}

/* RGB blending leaves the carrier's alpha lane untouched until its scalar
 * modulation. Tie that weight to the same input RGBA value and final MAD. */
static bool blended_alpha_weight(HLSLEmitterContext *ctx, int index) {
    if (!ctx->use_uint_temps || index < 3 || index > ctx->program->instruction_count - 2) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int offset = -3; offset <= 1; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block ||
            !plain_instruction(ctx,
                index + offset,
                offset == 0 ? USIL_OP_MUL : USIL_OP_MAD,
                offset == 0 ? 3 : 4,
                offset == -2 ? 3 : -1)) {
            return false;
        }
        const DXBCOperand *destination = &ctx->program->instructions[index + offset].operands[0];
        if (destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination)) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int color = code[-3].operands[0].register_index;
    const int difference = code[-2].operands[0].register_index;
    const DXBCOperand *modulation = &code[-2].operands[2];
    const DXBCOperand *first_coefficient = &code[-3].operands[1];
    const DXBCOperand *second_coefficient = &code[-1].operands[1];
    const DXBCOperand *alpha = &code[0].operands[0];
    const DXBCOperand *weight = &code[0].operands[1];
    const DXBCOperand *old_alpha = &code[0].operands[2];
    const DXBCOperand *base = &code[1].operands[3];
    HLSLScalarValue scalar_weight;
    HLSLScalarValue preserved_alpha;
    if (color == difference || code[-3].operands[0].destination_mask != 112 ||
        code[-2].operands[0].destination_mask != 112 ||
        code[-1].operands[0].register_index != color ||
        code[-1].operands[0].destination_mask != 112 || alpha->register_index != color ||
        alpha->destination_mask != 128 || (code[1].operands[0].destination_mask & ~240) ||
        get_mask_component_count(code[1].operands[0].destination_mask) != 3 ||
        !hlsl_scalar_fixed_cbuffer(first_coefficient) ||
        !hlsl_scalar_fixed_cbuffer(second_coefficient) ||
        !is_replicate_swizzle(first_coefficient) || !is_replicate_swizzle(second_coefficient) ||
        first_coefficient->register_index != second_coefficient->register_index ||
        first_coefficient->rel_offset0 != second_coefficient->rel_offset0 ||
        usil_operand_source_component(first_coefficient, 0) ==
            usil_operand_source_component(second_coefficient, 0) ||
        modulation->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, modulation) ||
        modulation->register_index == color || modulation->register_index == difference ||
        weight->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, weight) ||
        weight->register_index != modulation->register_index ||
        usil_operand_source_component(weight, 3) != 3 ||
        !hlsl_scalar_value(ctx, index, 1, 3, &scalar_weight) ||
        old_alpha->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, old_alpha) ||
        old_alpha->register_index != color || usil_operand_source_component(old_alpha, 3) != 3 ||
        !hlsl_scalar_value(ctx, index, 2, 3, &preserved_alpha) || base->type != OPERAND_TYPE_TEMP ||
        base->register_index != code[1].operands[0].register_index) {
        return false;
    }
    int output_lane = 0;
    for (int lane = 0; lane < 3; ++lane) {
        while (!(code[1].operands[0].destination_mask & (16 << output_lane))) {
            ++output_lane;
        }
        const DXBCOperand *old_color = &code[-3].operands[3];
        HLSLScalarValue value;
        if (code[-3].operands[2].type != OPERAND_TYPE_TEMP ||
            code[-3].operands[2].register_index != difference ||
            usil_operand_source_component(&code[-3].operands[2], lane) != lane ||
            !hlsl_scalar_value(ctx, index - 3, 2, lane, &value) ||
            old_color->type != OPERAND_TYPE_TEMP || old_color->register_index != color ||
            usil_operand_source_component(old_color, lane) != lane ||
            !hlsl_scalar_value(ctx, index - 3, 3, lane, &value) ||
            !source_from(ctx, index - 2, 1, lane, index - 3, lane) ||
            usil_operand_source_component(modulation, lane) != lane ||
            !hlsl_scalar_value(ctx, index - 2, 2, lane, &value) ||
            !source_from(ctx, index - 2, 3, lane, index - 3, lane) ||
            !source_from(ctx, index - 1, 2, lane, index - 2, lane) ||
            !source_from(ctx, index - 1, 3, lane, index - 3, lane) ||
            !source_from(ctx, index + 1, 1, output_lane, index, 3) ||
            !source_from(ctx, index + 1, 2, output_lane, index - 1, lane) ||
            usil_operand_source_component(base, output_lane) != output_lane ||
            !hlsl_scalar_value(ctx, index + 1, 3, output_lane, &value)) {
            return false;
        }
        ++output_lane;
    }
    return true;
}

static bool scalar_literal_bits(const DXBCOperand *value, int lane, uint32_t *bits) {
    if (!hlsl_scalar_modifier(value, 0) || value->type != OPERAND_TYPE_IMMEDIATE32 ||
        value->register_index_dim || (value->imm_value_count != 1 && value->imm_value_count != 4) ||
        value->imm_value_count != value->immediate_word_count) {
        return false;
    }
    const int component = usil_operand_source_component(value, lane);
    const int word = value->imm_value_count == 1 ? 0 : component;
    if (component < 0 || component > 3 || word < 0 || word > 3 ||
        value->imm_values[word] != value->immediate_words[word]) {
        return false;
    }
    *bits = value->immediate_words[word];
    return true;
}

static bool float_rgb_temporary(HLSLEmitterContext *ctx, const DXBCOperand *value) {
    if (value->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, value) ||
        value->destination_mask != 112) {
        return false;
    }
    const int reg = value->register_index;
    for (int lane = 0; lane < 3; ++lane) {
        if (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
            ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane]) {
            return false;
        }
    }
    return true;
}

static bool float_rgb_sample(HLSLEmitterContext *ctx, const DXBCOperand *value) {
    if (value->destination_mask != 112 && value->destination_mask != 240) {
        return false;
    }
    DXBCOperand rgb = *value;
    rgb.destination_mask = 112;
    return float_rgb_temporary(ctx, &rgb);
}

static bool sampled_rgb_product(HLSLEmitterContext *ctx, int index) {
    if (index < 1 || index >= ctx->program->instruction_count ||
        !plain_instruction(ctx, index - 1, USIL_OP_SAMPLE, 4, -1) ||
        !plain_instruction(ctx, index, USIL_OP_MUL, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *color = &code[0].operands[0];
    const DXBCOperand *sample = &code[-1].operands[0];
    const int block = ctx->cfg.instruction_block[index];
    if (block < 0 || ctx->cfg.instruction_block[index - 1] != block ||
        !float_rgb_temporary(ctx, color) || sample->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, sample) || sample->register_index != color->register_index ||
        (sample->destination_mask != 112 && sample->destination_mask != 240)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        uint32_t bits;
        if (!source_from(ctx, index, 1, lane, index - 1, lane) ||
            !scalar_literal_bits(&code[0].operands[2], lane, &bits)) {
            return false;
        }
    }
    return true;
}

static bool independent_color_weight(HLSLEmitterContext *ctx, int index, int color_reg) {
    const DXBCOperand *weight = &ctx->program->instructions[index].operands[2];
    if (!hlsl_scalar_register(ctx, weight) ||
        (weight->type == OPERAND_TYPE_TEMP && weight->register_index == color_reg)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        HLSLScalarValue value;
        if (!hlsl_scalar_value(ctx, index, 2, lane, &value)) {
            return false;
        }
    }
    return true;
}

static bool sampled_uniform_response(HLSLEmitterContext *ctx, int index) {
    if (index > ctx->program->instruction_count - 2 ||
        !plain_instruction(ctx, index + 1, USIL_OP_MAD, 4, 3) ||
        ctx->cfg.instruction_block[index + 1] != ctx->cfg.instruction_block[index]) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    DXBCOperand uniform = code[1].operands[3];
    uniform.has_neg = false;
    uniform.extended_token_count = 0;
    uniform.extended_tokens = NULL;
    if (!float_rgb_temporary(ctx, &code[1].operands[0]) || !hlsl_scalar_fixed_cbuffer(&uniform) ||
        !independent_color_weight(ctx, index + 1, code[0].operands[0].register_index)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        if (!source_from(ctx, index + 1, 1, lane, index, lane) ||
            usil_operand_source_component(&uniform, lane) != lane) {
            return false;
        }
    }
    return true;
}

static bool sampled_bias_accumulation(
    HLSLEmitterContext *ctx, int product_index, int bias_index, int sum_index) {
    const int count = ctx->program->instruction_count;
    if (product_index < 0 || product_index >= count || bias_index < 0 || bias_index >= count ||
        sum_index < 0 || sum_index >= count ||
        !plain_instruction(ctx, bias_index, USIL_OP_MUL, 3, -1) ||
        !plain_instruction(ctx, sum_index, USIL_OP_MAD, 4, -1) ||
        ctx->cfg.instruction_block[bias_index] != ctx->cfg.instruction_block[product_index] ||
        ctx->cfg.instruction_block[sum_index] != ctx->cfg.instruction_block[product_index]) {
        return false;
    }
    const DXBCOperand *color = &ctx->program->instructions[product_index].operands[0];
    const USILInstruction *bias_product = ctx->program->instructions + bias_index;
    const DXBCOperand *bias = &bias_product->operands[0];
    const USILInstruction *sum = ctx->program->instructions + sum_index;
    const DXBCOperand *output = &sum->operands[0];
    const DXBCOperand *weight = &sum->operands[2];
    if (!float_rgb_temporary(ctx, bias) || color->register_index == bias->register_index ||
        output->type != OPERAND_TYPE_OUTPUT || output->destination_mask != 112 ||
        output->register_index < 0 || output->register_index >= 8 ||
        output->register_index_dim != 1 || !output->index_has_immediate[0] ||
        output->index_representations[0] || output->index_value_exceeds_int[0] ||
        output->index_values[0] != (unsigned)output->register_index ||
        !independent_color_weight(ctx, sum_index, color->register_index) ||
        (weight->type == OPERAND_TYPE_TEMP && weight->register_index == bias->register_index)) {
        return false;
    }
    uint32_t first_bias_bits = 0;
    for (int lane = 0; lane < 3; ++lane) {
        uint32_t bias_bits;
        if (!source_from(ctx, sum_index, 1, lane, product_index, lane) ||
            !source_from(ctx, sum_index, 3, lane, bias_index, lane) ||
            !scalar_literal_bits(&bias_product->operands[2], lane, &bias_bits) ||
            (lane && bias_bits != first_bias_bits)) {
            return false;
        }
        first_bias_bits = bias_bits;
    }
    return true;
}

static bool sampled_bias_response(HLSLEmitterContext *ctx, int index) {
    return index <= ctx->program->instruction_count - 4 && sampled_rgb_product(ctx, index + 2) &&
           sampled_bias_accumulation(ctx, index, index + 2, index + 3);
}

static bool combined_sampled_rgb_product(HLSLEmitterContext *ctx, int index, bool sampled_bias) {
    const int prefix_count = sampled_bias ? 5 : 4;
    if (index < prefix_count - 1 || index >= ctx->program->instruction_count) {
        return false;
    }
    const int first = index - prefix_count + 1;
    const int combined = first + 2;
    const int block = ctx->cfg.instruction_block[index];
    for (int step = 0; step < prefix_count; ++step) {
        const bool sample = step < 2;
        if (block < 0 || ctx->cfg.instruction_block[first + step] != block ||
            !plain_instruction(
                ctx, first + step, sample ? USIL_OP_SAMPLE : USIL_OP_MUL, sample ? 4 : 3, -1)) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions;
    const DXBCOperand *color = &code[index].operands[0];
    const DXBCOperand *first_sample = &code[first].operands[0];
    const DXBCOperand *second_sample = &code[first + 1].operands[0];
    if (!float_rgb_temporary(ctx, color) ||
        !float_rgb_temporary(ctx, &code[combined].operands[0]) ||
        !float_rgb_sample(ctx, first_sample) || !float_rgb_sample(ctx, second_sample) ||
        color->register_index != code[combined].operands[0].register_index ||
        color->register_index != first_sample->register_index ||
        color->register_index == second_sample->register_index) {
        return false;
    }
    if (sampled_bias &&
        (!float_rgb_temporary(ctx, &code[index - 1].operands[0]) ||
            code[index - 1].operands[0].register_index != second_sample->register_index)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        uint32_t color_bits;
        uint32_t bias_bits;
        if (!source_from(ctx, combined, 1, lane, first, lane) ||
            !source_from(ctx, combined, 2, lane, first + 1, lane) ||
            !source_from(ctx, index, 1, lane, combined, lane) ||
            !scalar_literal_bits(&code[index].operands[2], lane, &color_bits) ||
            (sampled_bias &&
                (!source_from(ctx, index - 1, 1, lane, first + 1, lane) ||
                    !scalar_literal_bits(&code[index - 1].operands[2], lane, &bias_bits)))) {
            return false;
        }
    }
    return true;
}

bool hlsl_response_fences_sampled_color(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        ctx->use_uint_temps || !ctx->compiler_model.claim_owner || !ctx->has_int_temp ||
        !ctx->has_ftoi_temp || !ctx->has_deferred_float || !ctx->has_write_redirect) {
        return false;
    }
    if (sampled_rgb_product(ctx, index)) {
        return sampled_uniform_response(ctx, index) || sampled_bias_response(ctx, index);
    }
    if (combined_sampled_rgb_product(ctx, index, false)) {
        return sampled_uniform_response(ctx, index);
    }
    return combined_sampled_rgb_product(ctx, index, true) &&
           (sampled_uniform_response(ctx, index) ||
               sampled_bias_accumulation(ctx, index, index - 1, index + 1));
}

static int response_destination_lane(const USILInstruction *instruction, unsigned ordinal) {
    for (int lane = 0; lane < 4; ++lane) {
        if (instruction->operands[0].destination_mask & (16 << lane)) {
            if (ordinal == 0) {
                return lane;
            }
            --ordinal;
        }
    }
    return -1;
}

static bool response_vector_from(HLSLEmitterContext *ctx, int use, int operand, int producer) {
    const USILInstruction *code = ctx->program->instructions;
    const int count = get_mask_component_count(code[use].operands[0].destination_mask);
    if (count != get_mask_component_count(code[producer].operands[0].destination_mask)) {
        return false;
    }
    for (int component = 0; component < count; ++component) {
        if (!source_from(ctx,
                use,
                operand,
                response_destination_lane(code + use, component),
                producer,
                response_destination_lane(code + producer, component))) {
            return false;
        }
    }
    return count > 0;
}

static bool response_component_from(
    HLSLEmitterContext *ctx, int use, int operand, int producer, int component) {
    if (component < 0 || component > 3) {
        return false;
    }
    const int mask = ctx->program->instructions[use].operands[0].destination_mask;
    for (int lane = 0; lane < 4; ++lane) {
        if ((mask & (16 << lane)) && !source_from(ctx, use, operand, lane, producer, component)) {
            return false;
        }
    }
    return true;
}

static bool response_rgb_from_full(HLSLEmitterContext *ctx, int use, int operand, int producer) {
    const USILInstruction *code = ctx->program->instructions;
    for (int component = 0; component < 3; ++component) {
        if (!source_from(ctx,
                use,
                operand,
                response_destination_lane(code + use, component),
                producer,
                component)) {
            return false;
        }
    }
    return true;
}

static bool response_literal(HLSLEmitterContext *ctx, int index, int operand, uint32_t expected) {
    const USILInstruction *code = ctx->program->instructions + index;
    for (int lane = 0; lane < 4; ++lane) {
        uint32_t bits;
        if ((code->operands[0].destination_mask & (16 << lane)) &&
            (!scalar_literal_bits(code->operands + operand, lane, &bits) || bits != expected)) {
            return false;
        }
    }
    return true;
}

static bool layered_response_inputs(HLSLEmitterContext *ctx, int first) {
    const USILInstruction *code = ctx->program->instructions + first;
    uint32_t alpha;
    uint32_t other_alpha;
    uint32_t first_lod;
    uint32_t second_lod;
    if (code[0].operands[0].destination_mask != 240 ||
        code[1].operands[0].destination_mask != 240 ||
        code[2].operands[0].destination_mask != 112 ||
        code[9].operands[0].destination_mask != 240 ||
        code[0].operands[0].register_index != code[1].operands[0].register_index ||
        code[1].operands[0].register_index != code[2].operands[0].register_index ||
        !response_vector_from(ctx, first + 1, 1, first) ||
        !response_rgb_from_full(ctx, first + 2, 2, first + 1) ||
        !response_component_from(ctx, first + 5, 2, first + 3, scalar_lane(&code[3].operands[0])) ||
        !response_vector_from(ctx, first + 6, 2, first + 2) ||
        !response_component_from(ctx, first + 6, 1, first + 5, scalar_lane(&code[5].operands[0])) ||
        !response_vector_from(ctx, first + 7, 1, first + 6) ||
        !response_component_from(ctx, first + 7, 2, first + 1, 3) ||
        !response_component_from(ctx, first + 10, 1, first + 9, 3) ||
        !response_component_from(
            ctx, first + 12, 1, first + 4, scalar_lane(&code[4].operands[0])) ||
        !response_component_from(
            ctx, first + 13, 1, first + 12, scalar_lane(&code[12].operands[0])) ||
        !response_component_from(
            ctx, first + 13, 2, first + 11, scalar_lane(&code[11].operands[0])) ||
        !response_literal(
            ctx, first + 4, code[4].opcode == USIL_OP_ADD ? 2 : 3, UINT32_C(0xbf800000)) ||
        !response_literal(ctx, first + 12, 2, UINT32_C(0x3f000000)) ||
        !response_literal(ctx, first + 12, 3, UINT32_C(0x3f800000)) ||
        !scalar_literal_bits(&code[0].operands[4], 0, &first_lod) ||
        !scalar_literal_bits(&code[9].operands[4], 0, &second_lod) ||
        (first_lod & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) ||
        (second_lod & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) ||
        !scalar_literal_bits(&code[1].operands[2], 3, &alpha) ||
        !scalar_literal_bits(
            &code[10].operands[2], scalar_lane(&code[10].operands[0]), &other_alpha) ||
        alpha != other_alpha || !alpha || alpha >= UINT32_C(0x3f800000)) {
        return false;
    }
    if (code[4].opcode == USIL_OP_ADD && !same_value(ctx,
                                             first + 4,
                                             1,
                                             scalar_lane(&code[4].operands[0]),
                                             first + 5,
                                             1,
                                             scalar_lane(&code[5].operands[0]))) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        uint32_t bits;
        const int base_lane = response_destination_lane(code + 7, lane);
        if (!scalar_literal_bits(&code[1].operands[2], lane, &bits) ||
            bits != UINT32_C(0x3f800000) ||
            !same_value(ctx, first + 2, 1, lane, first + 7, 3, base_lane)) {
            return false;
        }
    }
    const DXBCOperand *scale = &code[8].operands[2];
    const DXBCOperand *offset = &code[8].operands[3];
    if (!hlsl_scalar_fixed_cbuffer(scale) || !hlsl_scalar_fixed_cbuffer(offset) ||
        scale->register_index != offset->register_index ||
        scale->rel_offset0 != offset->rel_offset0) {
        return false;
    }
    for (int component = 0; component < 2; ++component) {
        const int lane = response_destination_lane(code + 8, component);
        if (usil_operand_source_component(scale, lane) != component ||
            usil_operand_source_component(offset, lane) != component + 2 ||
            !source_from(ctx, first + 9, 1, component, first + 8, lane)) {
            return false;
        }
    }
    return true;
}

static bool layered_response_matches(HLSLEmitterContext *ctx, int first) {
    enum { SPAN = 20 };
    if (first < 0 || first > ctx->program->instruction_count - SPAN) {
        return false;
    }
    static const USILOpcode opcodes[SPAN] = {USIL_OP_SAMPLE_L,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_SAMPLE,
        USIL_OP_MAD,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MAD,
        USIL_OP_SAMPLE_L,
        USIL_OP_MUL,
        USIL_OP_SAMPLE,
        USIL_OP_MAD,
        USIL_OP_MUL,
        USIL_OP_ADD,
        USIL_OP_MAD,
        USIL_OP_MAD,
        USIL_OP_MUL,
        USIL_OP_ADD,
        USIL_OP_MAD};
    static const int counts[SPAN] = {5, 3, 3, 4, 4, 3, 3, 4, 4, 5, 3, 4, 4, 3, 3, 4, 4, 3, 3, 4};
    static const int widths[SPAN] = {4, 4, 3, 1, 1, 1, 3, 3, 2, 4, 1, 1, 1, 1, 3, 3, 3, 1, 3, 3};
    const USILInstruction *code = ctx->program->instructions + first;
    const bool additive_weight = code[4].opcode == USIL_OP_ADD;
    const int block = ctx->cfg.instruction_block[first];
    for (int step = 0; step < SPAN; ++step) {
        const DXBCOperand *destination = &code[step].operands[0];
        const int negative = step == 14 || step == 15 || step == 16 || step == 18 ? 1 : -1;
        const USILOpcode opcode = step == 4 && additive_weight ? USIL_OP_ADD : opcodes[step];
        const int count = step == 4 && additive_weight ? 3 : counts[step];
        if (block < 0 || ctx->cfg.instruction_block[first + step] != block ||
            !plain_instruction(ctx, first + step, opcode, count, negative) ||
            destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
            (destination->destination_mask & ~240) ||
            get_mask_component_count(destination->destination_mask) != widths[step] ||
            (ctx->saved_mul_id && ctx->saved_mul_id[first + step] &&
                (step != 4 || !hlsl_shared_product_consumer_matches(ctx, first + step)))) {
            return false;
        }
        const int reg = destination->register_index;
        for (int lane = 0; lane < 4; ++lane) {
            if ((destination->destination_mask & (16 << lane)) &&
                (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
                    ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane])) {
                return false;
            }
        }
    }
    return layered_response_inputs(ctx, first) &&
           response_vector_from(ctx, first + 14, 1, first + 7) &&
           response_rgb_from_full(ctx, first + 15, 1, first + 9) &&
           response_vector_from(ctx, first + 16, 1, first + 14) &&
           response_vector_from(ctx, first + 16, 2, first + 15) &&
           response_component_from(
               ctx, first + 17, 1, first + 10, scalar_lane(&code[10].operands[0])) &&
           response_component_from(
               ctx, first + 17, 2, first + 13, scalar_lane(&code[13].operands[0])) &&
           response_vector_from(ctx, first + 18, 1, first + 7) &&
           response_vector_from(ctx, first + 18, 2, first + 16) &&
           response_component_from(
               ctx, first + 19, 1, first + 17, scalar_lane(&code[17].operands[0])) &&
           response_vector_from(ctx, first + 19, 2, first + 18) &&
           response_vector_from(ctx, first + 19, 3, first + 7) &&
           response_literal(ctx, first + 14, 2, UINT32_C(0x3f800000)) &&
           response_literal(ctx, first + 15, 2, UINT32_C(0x3f800000)) &&
           response_literal(ctx, first + 15, 3, UINT32_C(0x3f800000)) &&
           response_literal(ctx, first + 16, 3, UINT32_C(0x3f800000));
}

HLSLLayeredResponseAction hlsl_response_layered_action(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->use_uint_temps || !ctx->compiler_model.claim_owner || !ctx->has_int_temp ||
        !ctx->has_ftoi_temp || !ctx->has_deferred_float || !ctx->has_write_redirect || index < 0 ||
        index >= ctx->program->instruction_count) {
        return HLSL_LAYERED_RESPONSE_NONE;
    }
    static const struct {
        int offset;
        HLSLLayeredResponseAction action;
    } roles[] = {{1, HLSL_LAYERED_RESPONSE_FENCE},
        {2, HLSL_LAYERED_RESPONSE_FENCE},
        {5, HLSL_LAYERED_RESPONSE_SWAP},
        {10, HLSL_LAYERED_RESPONSE_FENCE},
        {15, HLSL_LAYERED_RESPONSE_UNIT_MAD},
        {16, HLSL_LAYERED_RESPONSE_FENCE},
        {17, HLSL_LAYERED_RESPONSE_SWAP}};
    for (unsigned role = 0; role < sizeof(roles) / sizeof(*roles); ++role) {
        if (!layered_response_matches(ctx, index - roles[role].offset)) {
            continue;
        }
        return roles[role].action;
    }
    return HLSL_LAYERED_RESPONSE_NONE;
}

typedef struct {
    int reg;
    int lane;
} ResponseDerivativeLane;

static bool derivative_step(HLSLEmitterContext *ctx,
    int index,
    int block,
    USILOpcode opcode,
    int operands,
    bool saturated) {
    if (!response_instruction_shape(ctx, index, opcode, operands, saturated) ||
        ctx->cfg.instruction_block[index] != block ||
        (ctx->saved_mul_id && ctx->saved_mul_id[index])) {
        return false;
    }
    const DXBCOperand *destination = ctx->program->instructions[index].operands;
    if (destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        !hlsl_scalar_modifier(destination, 0)) {
        return false;
    }
    const int reg = destination->register_index;
    for (int lane = 0; lane < 4; ++lane) {
        if ((destination->destination_mask & (16 << lane)) &&
            (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
                ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane])) {
            return false;
        }
    }
    return true;
}

static bool derivative_lane_equal(ResponseDerivativeLane a, ResponseDerivativeLane b) {
    return a.reg == b.reg && a.lane == b.lane;
}

static ResponseDerivativeLane derivative_destination(const USILInstruction *instruction) {
    return (ResponseDerivativeLane){
        instruction->operands[0].register_index, scalar_lane(instruction->operands)};
}

static bool derivative_plain_sources(const USILInstruction *instruction) {
    for (int operand = 1; operand < instruction->operand_count; ++operand) {
        if (!hlsl_scalar_modifier(instruction->operands + operand, 0)) {
            return false;
        }
    }
    return true;
}

/* Return which interval differences this writes: seed, extent, or both.
 * A packed ADD and two scalar ADDs retain the same explicit SSA obligations. */
static unsigned derivative_subtraction(HLSLEmitterContext *ctx,
    int index,
    int first,
    int block,
    const ResponseDerivativeLane roles[3]) {
    if (!derivative_step(ctx, index, block, USIL_OP_ADD, 3, false)) {
        return 0;
    }
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = instruction->operands;
    unsigned written = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination->destination_mask & (16 << lane))) {
            continue;
        }
        const ResponseDerivativeLane output = {destination->register_index, lane};
        if (derivative_lane_equal(output, roles[0])) {
            written |= 1u;
        } else if (derivative_lane_equal(output, roles[1])) {
            written |= 2u;
        } else {
            return 0;
        }
    }
    for (int negative = 1; written && negative <= 2; ++negative) {
        const int positive = 3 - negative;
        if (!hlsl_scalar_modifier(instruction->operands + negative, 1) ||
            !hlsl_scalar_modifier(instruction->operands + positive, 0) ||
            !response_component_from(ctx, index, negative, first + 4, roles[2].lane)) {
            continue;
        }
        bool valid = true;
        for (int role = 0; role < 2; ++role) {
            if (written & (1u << role)) {
                valid = valid && source_from(ctx,
                                     index,
                                     positive,
                                     roles[role].lane,
                                     first + (role ? 5 : 0),
                                     roles[role].lane);
            }
        }
        if (valid) {
            return written;
        }
    }
    return 0;
}

/* Keep the extent live until both normalized interval differences are formed.
 * This permits packed and split storage without changing their SSA values. */
static bool lighting_derivative_matches(HLSLEmitterContext *ctx, int index) {
    enum { EXTENT = 5 };
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->use_uint_temps || !ctx->compiler_model.claim_owner || !ctx->has_int_temp ||
        !ctx->has_ftoi_temp || !ctx->has_deferred_float || !ctx->has_write_redirect ||
        index < EXTENT + 1 || index > ctx->program->instruction_count - 4) {
        return false;
    }
    const int first = index - EXTENT;
    const int block = ctx->cfg.instruction_block[first];
    if (block < 0 || ctx->cfg.instruction_block[first - 1] != block) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + first;
    static const USILOpcode opcodes[] = {USIL_OP_MAD,
        USIL_OP_DERIV_RTX_COARSE,
        USIL_OP_DERIV_RTY_COARSE,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_ADD};
    static const int counts[] = {4, 2, 2, 3, 3, 3};
    for (int step = 0; step <= EXTENT; ++step) {
        if (!derivative_step(ctx, first + step, block, opcodes[step], counts[step], false)) {
            return false;
        }
    }
    const ResponseDerivativeLane roles[] = {derivative_destination(code),
        derivative_destination(code + 1),
        derivative_destination(code + 2)};
    for (int role = 0; role < 3; ++role) {
        if (roles[role].lane < 0) {
            return false;
        }
        for (int previous = 0; previous < role; ++previous) {
            if (derivative_lane_equal(roles[role], roles[previous])) {
                return false;
            }
        }
    }
    for (int step = 3; step <= EXTENT; ++step) {
        if (!derivative_lane_equal(derivative_destination(code + step), roles[step == 4 ? 2 : 1])) {
            return false;
        }
    }
    HLSLScalarValue incoming;
    if (!derivative_plain_sources(code) || !derivative_plain_sources(code + 1) ||
        !derivative_plain_sources(code + 2) || !derivative_plain_sources(code + 5) ||
        code[0].operands[1].type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_value(ctx, first, 1, roles[0].lane, &incoming) || incoming.variable < 0 ||
        incoming.variable >= ctx->ssa.ssa_var_count ||
        !response_literal(ctx, first, 2, UINT32_C(0x3f000000)) ||
        !response_literal(ctx, first, 3, UINT32_C(0x3f000000))) {
        return false;
    }
    const int dot = ctx->ssa.ssa_var_defs[incoming.variable];
    if (dot < 0 || dot >= first || !derivative_step(ctx, dot, block, USIL_OP_DP3, 3, false) ||
        !derivative_plain_sources(ctx->program->instructions + dot)) {
        return false;
    }
    const int dot_lane = scalar_lane(ctx->program->instructions[dot].operands);
    if (dot_lane < 0 || !source_from(ctx, first, 1, roles[0].lane, dot, dot_lane) ||
        !source_from(ctx, first + 1, 1, roles[1].lane, first, roles[0].lane) ||
        !source_from(ctx, first + 2, 1, roles[2].lane, first, roles[0].lane) ||
        !hlsl_scalar_modifier(code[3].operands + 1, 2) ||
        !hlsl_scalar_modifier(code[3].operands + 2, 2)) {
        return false;
    }
    const bool width_sources =
        (source_from(ctx, first + 3, 1, roles[1].lane, first + 1, roles[1].lane) &&
            source_from(ctx, first + 3, 2, roles[1].lane, first + 2, roles[2].lane)) ||
        (source_from(ctx, first + 3, 2, roles[1].lane, first + 1, roles[1].lane) &&
            source_from(ctx, first + 3, 1, roles[1].lane, first + 2, roles[2].lane));
    bool lower = false;
    for (int negative = 1; negative <= 2; ++negative) {
        uint32_t cutoff;
        lower =
            lower ||
            (hlsl_scalar_modifier(code[4].operands + negative, 1) &&
                hlsl_scalar_modifier(code[4].operands + (3 - negative), 0) &&
                source_from(ctx, first + 4, negative, roles[2].lane, first + 3, roles[1].lane) &&
                scalar_literal_bits(code[4].operands + (3 - negative), roles[2].lane, &cutoff) &&
                cutoff && cutoff < UINT32_C(0x3f800000));
    }
    const bool upper = (source_from(ctx, index, 1, roles[1].lane, first + 3, roles[1].lane) &&
                           response_literal(ctx, index, 2, UINT32_C(0x3f800000))) ||
                       (source_from(ctx, index, 2, roles[1].lane, first + 3, roles[1].lane) &&
                           response_literal(ctx, index, 1, UINT32_C(0x3f800000)));
    if (!width_sources || !lower || !upper) {
        return false;
    }
    int next = index + 1;
    const unsigned first_subtraction = derivative_subtraction(ctx, next, first, block, roles);
    if (!first_subtraction) {
        return false;
    }
    int seed_difference = next;
    int extent_difference = next;
    ++next;
    if (first_subtraction != 3u) {
        const unsigned second_subtraction = derivative_subtraction(ctx, next, first, block, roles);
        if (second_subtraction != (3u ^ first_subtraction)) {
            return false;
        }
        if (first_subtraction == 1u) {
            extent_difference = next;
        } else {
            seed_difference = next;
        }
        ++next;
    }
    if (!derivative_step(ctx, next, block, USIL_OP_DIV, 3, false) ||
        !derivative_plain_sources(ctx->program->instructions + next) ||
        !derivative_lane_equal(
            derivative_destination(ctx->program->instructions + next), roles[1]) ||
        !response_literal(ctx, next, 1, UINT32_C(0x3f800000)) ||
        !source_from(ctx, next, 2, roles[1].lane, extent_difference, roles[1].lane) ||
        !derivative_step(ctx, next + 1, block, USIL_OP_MUL, 3, true) ||
        !derivative_plain_sources(ctx->program->instructions + next + 1) ||
        !derivative_lane_equal(
            derivative_destination(ctx->program->instructions + next + 1), roles[0])) {
        return false;
    }
    return (source_from(ctx, next + 1, 1, roles[0].lane, next, roles[1].lane) &&
               source_from(ctx, next + 1, 2, roles[0].lane, seed_difference, roles[0].lane)) ||
           (source_from(ctx, next + 1, 2, roles[0].lane, next, roles[1].lane) &&
               source_from(ctx, next + 1, 1, roles[0].lane, seed_difference, roles[0].lane));
}

bool hlsl_response_fences_layered_derivative(HLSLEmitterContext *ctx, int index) {
    if (lighting_derivative_matches(ctx, index)) {
        return true;
    }
    enum { PREFIX = 20, EXTENT = 5, SPAN = 9 };
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->use_uint_temps || !ctx->compiler_model.claim_owner || !ctx->has_int_temp ||
        !ctx->has_ftoi_temp || !ctx->has_deferred_float || !ctx->has_write_redirect ||
        index < PREFIX + EXTENT || index > ctx->program->instruction_count - (SPAN - EXTENT) ||
        !layered_response_matches(ctx, index - PREFIX - EXTENT)) {
        return false;
    }
    const int first = index - EXTENT;
    const USILInstruction *code = ctx->program->instructions + first;
    const int seed = scalar_lane(code[0].operands);
    const int width = scalar_lane(code[5].operands);
    const int edge = scalar_lane(code[4].operands);
    if (seed < 0 || width < 0 || edge < 0 || seed == width || seed == edge || width == edge) {
        return false;
    }
    const int reg = code[5].operands[0].register_index;
    const int block = ctx->cfg.instruction_block[first];
    if (block < 0 || ctx->cfg.instruction_block[first - 1] != block) {
        return false;
    }
    const int masks[SPAN] = {16 << seed,
        16 << width,
        16 << edge,
        16 << width,
        16 << edge,
        16 << width,
        (16 << seed) | (16 << width),
        16 << width,
        16 << seed};
    static const USILOpcode opcodes[SPAN] = {USIL_OP_MAD,
        USIL_OP_DERIV_RTX_COARSE,
        USIL_OP_DERIV_RTY_COARSE,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_DIV,
        USIL_OP_MUL};
    static const int counts[SPAN] = {4, 2, 2, 3, 3, 3, 3, 3, 3};
    for (int step = 0; step < SPAN; ++step) {
        const DXBCOperand *destination = code[step].operands;
        if (!response_instruction_shape(
                ctx, first + step, opcodes[step], counts[step], step == 8) ||
            ctx->cfg.instruction_block[first + step] != block ||
            destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
            destination->register_index != reg || destination->destination_mask != masks[step] ||
            (ctx->saved_mul_id && ctx->saved_mul_id[first + step])) {
            return false;
        }
        for (int operand = 0; operand < counts[step]; ++operand) {
            const unsigned modifier = step == 3 && operand > 0                   ? 2u
                                      : (step == 4 || step == 6) && operand == 1 ? 1u
                                                                                 : 0u;
            if (!hlsl_scalar_modifier(code[step].operands + operand, modifier)) {
                return false;
            }
        }
        for (int lane = 0; lane < 4; ++lane) {
            if ((masks[step] & (16 << lane)) &&
                (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
                    ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane])) {
                return false;
            }
        }
    }
    uint32_t cutoff;
    HLSLScalarValue incoming;
    return code[0].operands[1].type == OPERAND_TYPE_TEMP &&
           code[0].operands[1].register_index == reg &&
           usil_operand_source_component(code[0].operands + 1, seed) == seed &&
           hlsl_scalar_value(ctx, first, 1, seed, &incoming) && incoming.variable >= 0 &&
           ctx->ssa.ssa_var_defs[incoming.variable] >= 0 &&
           ctx->ssa.ssa_var_defs[incoming.variable] < first &&
           response_literal(ctx, first, 2, UINT32_C(0x3f000000)) &&
           response_literal(ctx, first, 3, UINT32_C(0x3f000000)) &&
           source_from(ctx, first + 1, 1, width, first, seed) &&
           source_from(ctx, first + 2, 1, edge, first, seed) &&
           source_from(ctx, first + 3, 1, width, first + 2, edge) &&
           source_from(ctx, first + 3, 2, width, first + 1, width) &&
           source_from(ctx, first + 4, 1, edge, first + 3, width) &&
           scalar_literal_bits(code[4].operands + 2, edge, &cutoff) && cutoff &&
           cutoff < UINT32_C(0x3f800000) &&
           source_from(ctx, first + 5, 1, width, first + 3, width) &&
           response_literal(ctx, first + 5, 2, UINT32_C(0x3f800000)) &&
           response_component_from(ctx, first + 6, 1, first + 4, edge) &&
           source_from(ctx, first + 6, 2, seed, first, seed) &&
           source_from(ctx, first + 6, 2, width, first + 5, width) &&
           response_literal(ctx, first + 7, 1, UINT32_C(0x3f800000)) &&
           source_from(ctx, first + 7, 2, width, first + 6, width) &&
           source_from(ctx, first + 8, 1, seed, first + 7, width) &&
           source_from(ctx, first + 8, 2, seed, first + 6, seed);
}

bool hlsl_response_fences_saturated_complement(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->use_uint_temps || !ctx->compiler_model.claim_owner || !ctx->has_int_temp ||
        !ctx->has_ftoi_temp || !ctx->has_deferred_float || !ctx->has_write_redirect || index < 1 ||
        index > ctx->program->instruction_count - 2 ||
        !plain_instruction(ctx, index - 1, USIL_OP_MAD, 4, 1) ||
        !plain_instruction(ctx, index, USIL_OP_ADD, 3, 1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const USILInstruction *sum = code + 1;
    const DXBCOperand *destination = &code[0].operands[0];
    const DXBCOperand *accumulator = &sum->operands[0];
    const int lane = scalar_lane(destination);
    const int sum_lane = scalar_lane(accumulator);
    const int block = ctx->cfg.instruction_block[index];
    if (lane < 0 || sum_lane < 0 || block < 0 || ctx->cfg.instruction_block[index - 1] != block ||
        ctx->cfg.instruction_block[index + 1] != block || destination->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, destination) || accumulator->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, accumulator) ||
        (destination->register_index == accumulator->register_index && lane == sum_lane) ||
        code[-1].operands[0].type != OPERAND_TYPE_TEMP ||
        code[-1].operands[0].register_index != destination->register_index ||
        code[-1].operands[0].destination_mask != destination->destination_mask ||
        !hlsl_scalar_register(ctx, &code[-1].operands[0]) || sum->opcode != USIL_OP_ADD ||
        sum->operand_count != 3 || !sum->saturate || sum->precise_mask ||
        sum->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !usil_instruction_shape_valid(ctx->program, sum) || ctx->skip_instruction[index + 1] ||
        ctx->compiler_model.claim_owner[index + 1] >= 0 ||
        !one_literal(&code[0].operands[2], destination->destination_mask) ||
        !source_from(ctx, index, 1, lane, index - 1, lane) ||
        !source_from(ctx, index + 1, 2, sum_lane, index, lane)) {
        return false;
    }
    for (int operand = 0; operand < 3; ++operand) {
        if (!hlsl_scalar_modifier(sum->operands + operand, 0)) {
            return false;
        }
    }
    const int reg = destination->register_index;
    const int sum_reg = accumulator->register_index;
    if (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
        ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane] ||
        ctx->has_int_temp[sum_reg][sum_lane] || ctx->has_ftoi_temp[sum_reg][sum_lane] ||
        ctx->has_deferred_float[sum_reg][sum_lane] || ctx->has_write_redirect[sum_reg][sum_lane]) {
        return false;
    }
    DXBCOperand coefficient = code[-1].operands[1];
    coefficient.has_neg = false;
    coefficient.extended_token_count = 0;
    coefficient.extended_tokens = NULL;
    uint32_t product_bits;
    uint32_t offset_bits;
    HLSLScalarValue previous;
    return hlsl_scalar_fixed_cbuffer(&coefficient) && is_replicate_swizzle(&coefficient) &&
           scalar_literal_bits(&code[-1].operands[2], lane, &product_bits) &&
           scalar_literal_bits(&code[-1].operands[3], lane, &offset_bits) &&
           product_bits == offset_bits && sum->operands[1].type == OPERAND_TYPE_TEMP &&
           sum->operands[1].register_index == sum_reg &&
           usil_operand_source_component(&sum->operands[1], sum_lane) == sum_lane &&
           hlsl_scalar_value(ctx, index + 1, 1, sum_lane, &previous);
}

void hlsl_detect_response_operand_order(HLSLEmitterContext *ctx) {
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->compiler_model.claim_owner || !ctx->compiler_model.swap_binary_operands) {
        return;
    }
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        if (masked_color_packet(ctx, index)) {
            ctx->compiler_model.swap_binary_operands[index] = 1;
            ctx->compiler_model.swap_binary_operands[index + 2] = 1;
        }
        if (scalar_response_weight(ctx, index) || modulated_color_weight(ctx, index) ||
            modulated_rgb_response(ctx, index) || blended_alpha_weight(ctx, index)) {
            ctx->compiler_model.swap_binary_operands[index] = 1;
        }
    }
}
