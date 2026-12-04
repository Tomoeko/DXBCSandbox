// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_packed_complement.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

static bool unit_literal(const DXBCOperand *operand, int mask) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        operand->register_index_dim ||
        (operand->imm_value_count != 1 && operand->imm_value_count != 4) ||
        operand->imm_value_count != operand->immediate_word_count) {
        return false;
    }
    for (int word = 0; word < operand->imm_value_count; ++word) {
        const uint32_t expected =
            operand->imm_value_count == 1 || (mask & (16 << word)) ? UINT32_C(0x3f800000) : 0;
        if (operand->imm_values[word] != expected || operand->immediate_words[word] != expected ||
            (operand->imm_value_count == 4 &&
                usil_operand_source_component(operand, word) != word)) {
            return false;
        }
    }
    return true;
}

static bool interval_literal(const DXBCOperand *operand, int mask) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        operand->register_index_dim || operand->imm_value_count != 4 ||
        operand->immediate_word_count != 4 || (mask & (mask << 1))) {
        return false;
    }
    int active = 0;
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t bits = operand->imm_values[lane];
        if (bits != operand->immediate_words[lane] ||
            usil_operand_source_component(operand, lane) != lane) {
            return false;
        }
        if (!(mask & (16 << lane))) {
            if (bits) {
                return false;
            }
            continue;
        }
        if (active == 0 ? bits != UINT32_C(0x3f800000) : !bits || bits >= UINT32_C(0x3f800000)) {
            return false;
        }
        ++active;
    }
    return active == 2;
}

bool hlsl_packed_complement_matches(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index >= ctx->program->instruction_count || ctx->skip_instruction[index] ||
        ctx->cfg.instruction_block[index] < 0) {
        return false;
    }
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = &instruction->operands[0];
    const DXBCOperand *source = &instruction->operands[1];
    if (instruction->opcode != USIL_OP_ADD || instruction->operand_count != 3 ||
        instruction->saturate || instruction->precise_mask ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !hlsl_scalar_modifier(destination, 0) || !hlsl_scalar_register(ctx, destination) ||
        destination->type != OPERAND_TYPE_TEMP || (destination->destination_mask & ~240) ||
        get_mask_component_count(destination->destination_mask) != 2 ||
        !hlsl_scalar_modifier(source, 1) || source->type != OPERAND_TYPE_TEMP ||
        source->register_index != destination->register_index) {
        return false;
    }
    const bool interval =
        interval_literal(instruction->operands + 2, destination->destination_mask);
    if (!interval && !unit_literal(instruction->operands + 2, destination->destination_mask)) {
        return false;
    }
    int previous_component = -1;
    for (int lane = 0; lane < 4; ++lane) {
        if (destination->destination_mask & (16 << lane)) {
            HLSLScalarValue value;
            if (!hlsl_scalar_value(ctx, index, 1, lane, &value) ||
                value.component == previous_component ||
                (interval && previous_component < 0 && value.component != lane) ||
                value.variable < 0 || ctx->ssa.ssa_var_defs[value.variable] < 0) {
                return false;
            }
            previous_component = value.component;
        }
    }
    return true;
}
