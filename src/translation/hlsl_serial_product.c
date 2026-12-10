// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_serial_product.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

enum { SERIAL_PRODUCT_COUNT = 4 };

static bool scalar_product(HLSLEmitterContext *ctx, int index, int block, int *lane) {
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = instruction->operands;
    if (instruction->opcode != USIL_OP_MUL || instruction->operand_count != 3 ||
        instruction->saturate || instruction->precise_mask ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index] ||
        ctx->cfg.instruction_block[index] != block || destination->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, destination) || (destination->destination_mask & ~240) ||
        get_mask_component_count(destination->destination_mask) != 1) {
        return false;
    }
    for (int operand = 0; operand < 3; ++operand) {
        if (!hlsl_scalar_modifier(instruction->operands + operand, 0) ||
            instruction->operands[operand].type != OPERAND_TYPE_TEMP) {
            return false;
        }
    }
    for (int component = 0; component < 4; ++component) {
        if (destination->destination_mask == (16 << component)) {
            *lane = component;
            return true;
        }
    }
    return false;
}

static bool fifth_power(HLSLEmitterContext *ctx, int start) {
    if (start < 0 || start > ctx->program->instruction_count - SERIAL_PRODUCT_COUNT) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[start];
    if (block < 0) {
        return false;
    }
    HLSLScalarValue root = {0};
    HLSLScalarValue previous = {0};
    int destination_register = -1;
    int destination_lane = -1;
    for (int step = 0; step < SERIAL_PRODUCT_COUNT; ++step) {
        const int index = start + step;
        int lane = -1;
        HLSLScalarValue left;
        HLSLScalarValue right;
        if (!scalar_product(ctx, index, block, &lane) ||
            !hlsl_scalar_value(ctx, index, 1, lane, &left) ||
            !hlsl_scalar_value(ctx, index, 2, lane, &right)) {
            return false;
        }
        const DXBCOperand *destination = ctx->program->instructions[index].operands;
        if (step == 0) {
            root = left;
            destination_register = destination->register_index;
            destination_lane = lane;
            if (!hlsl_scalar_equal(&left, &right) || root.variable < 0 ||
                ctx->ssa.ssa_var_defs[root.variable] < 0 ||
                ctx->ssa.ssa_var_defs[root.variable] >= start ||
                (root.operand.register_index == destination_register &&
                    root.component == destination_lane)) {
                return false;
            }
        } else {
            const bool retained =
                destination->register_index == destination_register && lane == destination_lane;
            const bool replaces_root = step == SERIAL_PRODUCT_COUNT - 1 &&
                                       destination->register_index == root.operand.register_index &&
                                       lane == root.component;
            if ((!retained && !replaces_root) || !hlsl_scalar_equal(&left, &root) ||
                !hlsl_scalar_equal(&right, &previous)) {
                return false;
            }
        }
        const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
        if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
            ctx->ssa.ssa_var_defs[variable] != index ||
            (step + 1 < SERIAL_PRODUCT_COUNT &&
                ctx->use_def.definition_use_counts[(size_t)index * 4u + (unsigned)lane] != 1)) {
            return false;
        }
        previous =
            (HLSLScalarValue){.operand = *destination, .component = lane, .variable = variable};
    }
    return true;
}

bool hlsl_serial_product_fence(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index >= ctx->program->instruction_count || !ctx->use_def.definition_use_counts ||
        (ctx->program->has_global_flags && ctx->program->global_flags != 1u)) {
        return false;
    }
    for (int preceding = 0; preceding < SERIAL_PRODUCT_COUNT - 1; ++preceding) {
        if (fifth_power(ctx, index - preceding)) {
            return true;
        }
    }
    return false;
}
