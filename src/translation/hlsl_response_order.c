// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

static bool plain_instruction(
    HLSLEmitterContext *ctx, int index, USILOpcode opcode, int count, int negative_operand) {
    const USILInstruction *code = ctx->program->instructions + index;
    if (code->opcode != opcode || code->operand_count != count || code->saturate ||
        code->precise_mask || code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !usil_instruction_shape_valid(ctx->program, code) || ctx->skip_instruction[index] ||
        ctx->compiler_model.claim_owner[index] >= 0) {
        return false;
    }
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
        if (scalar_response_weight(ctx, index) || modulated_color_weight(ctx, index)) {
            ctx->compiler_model.swap_binary_operands[index] = 1;
        }
    }
}
