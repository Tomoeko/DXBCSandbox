// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_mixed_product.h"
#include "hlsl_scalar_value.h"

enum { MIXED_PRODUCT_SEARCH_LIMIT = 8 };

static bool ordinary(const USILInstruction *instruction, int operands) {
    if (instruction->operand_count != operands || instruction->saturate ||
        instruction->precise_mask || instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE) {
        return false;
    }
    for (int operand = 0; operand < operands; ++operand) {
        if (!hlsl_scalar_modifier(instruction->operands + operand, 0)) {
            return false;
        }
    }
    return true;
}

static bool scalar_producer(
    HLSLEmitterContext *ctx, int product, const HLSLScalarValue *value, USILOpcode opcode) {
    if (value->variable < 0) {
        return false;
    }
    const int index = ctx->ssa.ssa_var_defs[value->variable];
    if (index < 0 || index >= product || product - index > MIXED_PRODUCT_SEARCH_LIMIT ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[product] ||
        ctx->skip_instruction[index]) {
        return false;
    }
    const USILInstruction *instruction = ctx->program->instructions + index;
    return instruction->opcode == opcode && ordinary(instruction, 2) &&
           instruction->operands[0].destination_mask == (16 << value->component);
}

bool hlsl_mixed_product_matches(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index >= ctx->program->instruction_count || ctx->skip_instruction[index] ||
        ctx->cfg.instruction_block[index] < 0) {
        return false;
    }
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = instruction->operands;
    const DXBCOperand *literal = instruction->operands + 2;
    if (instruction->opcode != USIL_OP_MUL || !ordinary(instruction, 3) ||
        destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        destination->destination_mask != 240 || literal->type != OPERAND_TYPE_IMMEDIATE32 ||
        literal->register_index_dim || literal->imm_value_count != 4 ||
        literal->immediate_word_count != 4) {
        return false;
    }
    HLSLScalarValue values[4];
    for (int lane = 0; lane < 4; ++lane) {
        if (literal->imm_values[lane] != literal->immediate_words[lane] ||
            literal->swizzle[lane] != lane ||
            !hlsl_scalar_value(ctx, index, 1, lane, values + lane) ||
            values[lane].operand.type != OPERAND_TYPE_TEMP ||
            values[lane].operand.register_index != destination->register_index) {
            return false;
        }
    }
    return values[0].component != values[1].component &&
           hlsl_scalar_equal(values + 1, values + 2) && hlsl_scalar_equal(values + 1, values + 3) &&
           scalar_producer(ctx, index, values, USIL_OP_LOG) &&
           scalar_producer(ctx, index, values + 1, USIL_OP_EXP);
}
