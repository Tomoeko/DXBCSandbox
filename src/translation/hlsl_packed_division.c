// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_packed_division.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

static bool shape(HLSLEmitterContext *ctx, int index, USILOpcode opcode, int width) {
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = &instruction->operands[0];
    if (instruction->opcode != opcode || instruction->operand_count != 3 || instruction->saturate ||
        instruction->precise_mask || ctx->skip_instruction[index] ||
        destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        (destination->destination_mask & ~240) ||
        get_mask_component_count(destination->destination_mask) != width) {
        return false;
    }
    for (unsigned operand = 0; operand < 3; ++operand) {
        if (!hlsl_scalar_modifier(instruction->operands + operand, 0)) {
            return false;
        }
    }
    return true;
}

bool hlsl_packed_division_matches(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_DIV, 2) ||
        !shape(ctx, index - 1, USIL_OP_ADD, 1) || ctx->cfg.instruction_block[index] < 0 ||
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
