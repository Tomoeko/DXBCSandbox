// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_packed_division.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

static bool shape(
    HLSLEmitterContext *ctx, int index, USILOpcode opcode, int width, bool saturate, int negative) {
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = &instruction->operands[0];
    const int operands = opcode == USIL_OP_MAD ? 4 : 3;
    if (instruction->opcode != opcode || instruction->operand_count != operands ||
        instruction->saturate != saturate || instruction->precise_mask ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index] ||
        destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        (destination->destination_mask & ~240) ||
        get_mask_component_count(destination->destination_mask) != width) {
        return false;
    }
    for (int operand = 0; operand < operands; ++operand) {
        if (!hlsl_scalar_modifier(instruction->operands + operand, operand == negative ? 1u : 0u)) {
            return false;
        }
    }
    return true;
}

bool hlsl_packed_division_matches(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_DIV, 2, false, -1) ||
        !shape(ctx, index - 1, USIL_OP_ADD, 1, false, -1) ||
        ctx->cfg.instruction_block[index] < 0 ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index - 1]) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions;
    const DXBCOperand *sum = &code[index - 1].operands[0];
    int sum_lane = 0;
    while (!(sum->destination_mask & (16 << sum_lane))) {
        ++sum_lane;
    }
    HLSLScalarValue addends[2];
    if (!hlsl_scalar_value(ctx, index - 1, 1, sum_lane, addends) ||
        !hlsl_scalar_value(ctx, index - 1, 2, sum_lane, addends + 1)) {
        return false;
    }
    const int variable = hlsl_scalar_variable(ctx, index - 1, 0, sum_lane);
    if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
        ctx->ssa.ssa_var_defs[variable] != index - 1) {
        return false;
    }
    const HLSLScalarValue added = {.operand = *sum, .component = sum_lane, .variable = variable};
    HLSLScalarValue numerators[2];
    HLSLScalarValue denominators[2];
    unsigned next = 0;
    const unsigned mask = usil_operand_destination_lane_mask(&code[index].operands[0]);
    for (int lane = 0; lane < 4; ++lane) {
        if (mask & (1u << lane)) {
            if (!hlsl_scalar_value(ctx, index, 1, lane, numerators + next) ||
                !hlsl_scalar_value(ctx, index, 2, lane, denominators + next)) {
                return false;
            }
            ++next;
        }
    }
    if (!hlsl_scalar_equal(denominators, denominators + 1) ||
        hlsl_scalar_equal(numerators, numerators + 1)) {
        return false;
    }
    if (hlsl_scalar_equal(addends, addends + 1)) {
        return (hlsl_scalar_equal(numerators, &added) &&
                   hlsl_scalar_equal(numerators + 1, addends)) ||
               (hlsl_scalar_equal(numerators + 1, &added) &&
                   hlsl_scalar_equal(numerators, addends));
    }
    return hlsl_scalar_equal(denominators, &added) &&
           ((hlsl_scalar_equal(numerators, addends) &&
                hlsl_scalar_equal(numerators + 1, addends + 1)) ||
               (hlsl_scalar_equal(numerators, addends + 1) &&
                   hlsl_scalar_equal(numerators + 1, addends)));
}

static bool scalar_destination(HLSLEmitterContext *ctx, int index, HLSLScalarValue *value) {
    const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
    int lane = 0;
    while (!(destination->destination_mask & (16 << lane))) {
        ++lane;
    }
    const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
    if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
        ctx->ssa.ssa_var_defs[variable] != index) {
        return false;
    }
    *value = (HLSLScalarValue){.operand = *destination, .component = lane, .variable = variable};
    return true;
}

static bool reciprocal_numerator(const DXBCOperand *operand) {
    if (operand->type != OPERAND_TYPE_IMMEDIATE32 || operand->register_index_dim ||
        operand->imm_value_count != 4 || operand->immediate_word_count != 4) {
        return false;
    }
    for (unsigned word = 0; word < 4; ++word) {
        if (operand->imm_values[word] != UINT32_C(0x3f800000) ||
            operand->immediate_words[word] != UINT32_C(0x3f800000)) {
            return false;
        }
    }
    return true;
}

bool hlsl_packed_division_interval_matches(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 4 ||
        index > ctx->program->instruction_count - 3 ||
        !shape(ctx, index - 4, USIL_OP_MAD, 1, false, -1) ||
        !shape(ctx, index - 3, USIL_OP_DP3, 1, false, -1) ||
        !shape(ctx, index - 2, USIL_OP_DP3, 1, false, -1) ||
        !shape(ctx, index - 1, USIL_OP_ADD, 1, false, -1) ||
        !shape(ctx, index, USIL_OP_ADD, 2, false, 1) ||
        !shape(ctx, index + 1, USIL_OP_DIV, 1, false, -1) ||
        !shape(ctx, index + 2, USIL_OP_MUL, 1, true, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 4; node <= index + 2; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    HLSLScalarValue point;
    HLSLScalarValue lower;
    HLSLScalarValue upper_dot;
    HLSLScalarValue upper;
    HLSLScalarValue reciprocal;
    HLSLScalarValue scaled;
    HLSLScalarValue span;
    HLSLScalarValue addends[2];
    if (!scalar_destination(ctx, index - 4, &point) ||
        !scalar_destination(ctx, index - 3, &lower) ||
        !scalar_destination(ctx, index - 2, &upper_dot) ||
        !scalar_destination(ctx, index - 1, &upper) ||
        !scalar_destination(ctx, index + 1, &reciprocal) ||
        !scalar_destination(ctx, index + 2, &scaled) ||
        !hlsl_scalar_value(ctx, index - 4, 2, point.component, &span) ||
        !hlsl_scalar_value(ctx, index - 1, 1, upper.component, addends) ||
        !hlsl_scalar_value(ctx, index - 1, 2, upper.component, addends + 1) ||
        !((hlsl_scalar_equal(addends, &span) && hlsl_scalar_equal(addends + 1, &upper_dot)) ||
            (hlsl_scalar_equal(addends, &upper_dot) && hlsl_scalar_equal(addends + 1, &span))) ||
        !reciprocal_numerator(&ctx->program->instructions[index + 1].operands[1])) {
        return false;
    }
    HLSLScalarValue differences[2];
    HLSLScalarValue endpoints[2];
    unsigned next = 0;
    const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
    if (point.operand.register_index != destination->register_index ||
        upper.operand.register_index != destination->register_index ||
        lower.operand.register_index != destination->register_index) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination->destination_mask & (16 << lane))) {
            continue;
        }
        HLSLScalarValue subtracted;
        const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
        if (!hlsl_scalar_value(ctx, index, 1, lane, &subtracted) ||
            !hlsl_scalar_equal(&subtracted, &lower) ||
            !hlsl_scalar_value(ctx, index, 2, lane, endpoints + next) || variable < 0 ||
            variable >= ctx->ssa.ssa_var_count || ctx->ssa.ssa_var_defs[variable] != index) {
            return false;
        }
        differences[next++] =
            (HLSLScalarValue){.operand = *destination, .component = lane, .variable = variable};
    }
    int numerator = -1;
    if (hlsl_scalar_equal(endpoints, &point) && hlsl_scalar_equal(endpoints + 1, &upper)) {
        numerator = 0;
    } else if (hlsl_scalar_equal(endpoints, &upper) && hlsl_scalar_equal(endpoints + 1, &point)) {
        numerator = 1;
    }
    HLSLScalarValue denominator;
    HLSLScalarValue factors[2];
    return numerator >= 0 &&
           hlsl_scalar_value(ctx, index + 1, 2, reciprocal.component, &denominator) &&
           hlsl_scalar_equal(&denominator, differences + (1 - numerator)) &&
           hlsl_scalar_value(ctx, index + 2, 1, scaled.component, factors) &&
           hlsl_scalar_value(ctx, index + 2, 2, scaled.component, factors + 1) &&
           ((hlsl_scalar_equal(factors, &reciprocal) &&
                hlsl_scalar_equal(factors + 1, differences + numerator)) ||
               (hlsl_scalar_equal(factors + 1, &reciprocal) &&
                   hlsl_scalar_equal(factors, differences + numerator)));
}
