// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_lut_scale.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

static bool shape(HLSLEmitterContext *ctx,
    int index,
    USILOpcode opcode,
    int operands,
    bool saturate,
    bool full_width) {
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = &instruction->operands[0];
    const int width = get_mask_component_count(destination->destination_mask);
    if (instruction->opcode != opcode || instruction->operand_count != operands ||
        instruction->saturate != saturate || instruction->precise_mask ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index] ||
        destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        (destination->destination_mask & ~240) ||
        (full_width ? destination->destination_mask != 240 : width < 3)) {
        return false;
    }
    for (int operand = 0; operand < operands; ++operand) {
        if (!hlsl_scalar_modifier(instruction->operands + operand, 0)) {
            return false;
        }
    }
    return true;
}

static bool literal(const DXBCOperand *operand, const uint32_t words[4]) {
    if (operand->type != OPERAND_TYPE_IMMEDIATE32 || operand->register_index_dim ||
        operand->imm_value_count != 4 || operand->immediate_word_count != 4) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (operand->imm_values[lane] != words[lane] ||
            operand->immediate_words[lane] != words[lane] ||
            usil_operand_source_component(operand, lane) != lane) {
            return false;
        }
    }
    return true;
}

static bool source_definition(
    HLSLEmitterContext *ctx, int index, int operand, int definition, const int *components) {
    for (int lane = 0; lane < 4; ++lane) {
        HLSLScalarValue value;
        if (!hlsl_scalar_value(ctx, index, operand, lane, &value) || value.variable < 0 ||
            ctx->ssa.ssa_var_defs[value.variable] != definition ||
            (components && value.component != components[lane])) {
            return false;
        }
    }
    return true;
}

bool hlsl_lut_scale_reciprocal(HLSLEmitterContext *ctx, int index, uint32_t *bits) {
    if (!bits || !hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index > ctx->program->instruction_count - 4 ||
        !shape(ctx, index - 1, USIL_OP_MAD, 4, true, false) ||
        !shape(ctx, index, USIL_OP_MAD, 4, false, true) ||
        !shape(ctx, index + 1, USIL_OP_MOV, 2, true, true) ||
        !shape(ctx, index + 2, USIL_OP_MUL, 3, false, true) ||
        !shape(ctx, index + 3, USIL_OP_ROUND_NI, 2, false, true)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 1; node <= index + 3; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    static const int identity[4] = {0, 1, 2, 3};
    static const int slices[4] = {2, 2, 3, 3};
    if (!source_definition(ctx, index, 1, index - 1, NULL) ||
        !source_definition(ctx, index + 1, 1, index, slices) ||
        !source_definition(ctx, index + 2, 1, index + 1, identity) ||
        !source_definition(ctx, index + 3, 1, index + 2, identity)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    for (unsigned exponent = 1; exponent <= 8; ++exponent) {
        const uint32_t reciprocal = UINT32_C(0x3f800000) - (exponent << 23u);
        const uint32_t resolution = UINT32_C(0x3f800000) + (exponent << 23u);
        const uint32_t scale = UINT32_C(0x3f800000) - (UINT32_C(1) << (24u - exponent));
        const uint32_t scales[4] = {scale, scale, scale, scale};
        const uint32_t offsets[4] = {
            reciprocal - UINT32_C(0x00800000), reciprocal - UINT32_C(0x00800000), 0, reciprocal};
        const uint32_t cells[4] = {
            resolution, UINT32_C(0x3f800000), resolution, UINT32_C(0x3f800000)};
        if (literal(&code[0].operands[2], scales) && literal(&code[0].operands[3], offsets) &&
            literal(&code[2].operands[2], cells)) {
            *bits = reciprocal;
            return true;
        }
    }
    return false;
}
