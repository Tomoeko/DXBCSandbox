// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_scalar_lifetime.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

enum { SCALAR_LIFETIME_SEARCH_LIMIT = 128 };

static bool instruction(
    HLSLEmitterContext *ctx, int index, USILOpcode opcode, int count, int width, int negative) {
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *destination = code->operands;
    if (code->opcode != opcode || code->operand_count != count || code->saturate ||
        code->precise_mask || code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        ctx->skip_instruction[index] || destination->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, destination) || (destination->destination_mask & ~240) ||
        get_mask_component_count(destination->destination_mask) != width) {
        return false;
    }
    for (int operand = 0; operand < count; ++operand) {
        if (!hlsl_scalar_modifier(code->operands + operand, operand == negative ? 1u : 0u)) {
            return false;
        }
    }
    return true;
}

static bool scalar_literal(const DXBCOperand *operand, uint32_t bits) {
    return operand->type == OPERAND_TYPE_IMMEDIATE32 && !operand->register_index_dim &&
           operand->imm_value_count == 1 && operand->immediate_word_count == 1 &&
           operand->imm_values[0] == bits && operand->immediate_words[0] == bits;
}

static bool output(HLSLEmitterContext *ctx, int index, HLSLScalarValue *value) {
    const DXBCOperand *destination = ctx->program->instructions[index].operands;
    if (destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        !hlsl_scalar_modifier(destination, 0) || (destination->destination_mask & ~240)) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (destination->destination_mask != (16 << lane)) {
            continue;
        }
        const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
        if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
            ctx->ssa.ssa_var_defs[variable] != index) {
            return false;
        }
        *value =
            (HLSLScalarValue){.operand = *destination, .component = lane, .variable = variable};
        return true;
    }
    return false;
}

static bool source_equals(
    HLSLEmitterContext *ctx, int index, int operand, int lane, const HLSLScalarValue *expected) {
    HLSLScalarValue source;
    return hlsl_scalar_value(ctx, index, operand, lane, &source) &&
           hlsl_scalar_equal(&source, expected);
}

static bool complement_power(HLSLEmitterContext *ctx, int index, const HLSLScalarValue *root) {
    if (!instruction(ctx, index, USIL_OP_ADD, 3, 1, 1) ||
        !scalar_literal(&ctx->program->instructions[index].operands[2], UINT32_C(0x3f800000))) {
        return false;
    }
    HLSLScalarValue complement;
    HLSLScalarValue square;
    HLSLScalarValue fourth;
    if (!output(ctx, index, &complement) ||
        !source_equals(ctx, index, 1, complement.component, root)) {
        return false;
    }
    for (int step = 1; step <= 3; ++step) {
        if (ctx->cfg.instruction_block[index + step] != ctx->cfg.instruction_block[index] ||
            !instruction(ctx, index + step, USIL_OP_MUL, 3, 1, -1)) {
            return false;
        }
    }
    return output(ctx, index + 1, &square) && output(ctx, index + 2, &fourth) &&
           source_equals(ctx, index + 1, 1, square.component, &complement) &&
           source_equals(ctx, index + 1, 2, square.component, &complement) &&
           source_equals(ctx, index + 2, 1, fourth.component, &square) &&
           source_equals(ctx, index + 2, 2, fourth.component, &square) &&
           ctx->program->instructions[index + 3].operands[0].register_index ==
               root->operand.register_index &&
           ctx->program->instructions[index + 3].operands[0].destination_mask ==
               (16 << root->component) &&
           source_equals(ctx, index + 3, 1, root->component, &complement) &&
           source_equals(ctx, index + 3, 2, root->component, &fourth);
}

static bool absolute_sum(
    HLSLEmitterContext *ctx, int index, const HLSLScalarValue *dx, const HLSLScalarValue *dy) {
    const USILInstruction *code = ctx->program->instructions + index;
    HLSLScalarValue destination;
    if (code->opcode != USIL_OP_ADD || code->operand_count != 3 || code->saturate ||
        code->precise_mask || code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        ctx->skip_instruction[index] || !hlsl_scalar_modifier(code->operands, 0) ||
        !hlsl_scalar_modifier(code->operands + 1, 2) ||
        !hlsl_scalar_modifier(code->operands + 2, 2) || !output(ctx, index, &destination)) {
        return false;
    }
    return (source_equals(ctx, index, 1, destination.component, dx) &&
               source_equals(ctx, index, 2, destination.component, dy)) ||
           (source_equals(ctx, index, 2, destination.component, dx) &&
               source_equals(ctx, index, 1, destination.component, dy));
}

static bool saturated_dot(HLSLEmitterContext *ctx, int index) {
    const USILInstruction *code = ctx->program->instructions + index;
    HLSLScalarValue destination;
    if (code->opcode != USIL_OP_DP3 || code->operand_count != 3 || !code->saturate ||
        code->precise_mask || code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        ctx->skip_instruction[index] || !output(ctx, index, &destination)) {
        return false;
    }
    for (int operand = 0; operand < 3; ++operand) {
        if (!hlsl_scalar_modifier(code->operands + operand, 0)) {
            return false;
        }
    }
    return true;
}

static bool retained_sample_product(HLSLEmitterContext *ctx, int index) {
    if (index < 1 || index > ctx->program->instruction_count - 7 ||
        !instruction(ctx, index - 1, USIL_OP_SAMPLE, 4, 4, -1) ||
        !instruction(ctx, index, USIL_OP_MUL, 3, 1, -1) || !saturated_dot(ctx, index + 1) ||
        !instruction(ctx, index + 2, USIL_OP_MUL, 3, 1, -1) ||
        !instruction(ctx, index + 3, USIL_OP_DERIV_RTX_COARSE, 2, 1, -1) ||
        !instruction(ctx, index + 4, USIL_OP_DERIV_RTY_COARSE, 2, 1, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 1; node < index + 6; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    const DXBCOperand *literal = ctx->program->instructions[index].operands + 2;
    if (literal->type != OPERAND_TYPE_IMMEDIATE32 || literal->register_index_dim ||
        literal->imm_value_count != 1 || literal->immediate_word_count != 1 ||
        !literal->imm_values[0] || literal->imm_values[0] >= UINT32_C(0x3f800000) ||
        literal->imm_values[0] != literal->immediate_words[0]) {
        return false;
    }
    HLSLScalarValue value;
    HLSLScalarValue sample;
    HLSLScalarValue gradient;
    HLSLScalarValue dx;
    HLSLScalarValue dy;
    if (!output(ctx, index, &value) ||
        !hlsl_scalar_value(ctx, index, 1, value.component, &sample) || sample.variable < 0 ||
        ctx->ssa.ssa_var_defs[sample.variable] != index - 1 || !output(ctx, index + 2, &gradient) ||
        !output(ctx, index + 3, &dx) || !output(ctx, index + 4, &dy) ||
        !source_equals(ctx, index + 3, 1, dx.component, &gradient) ||
        !source_equals(ctx, index + 4, 1, dy.component, &gradient) ||
        !absolute_sum(ctx, index + 5, &dx, &dy)) {
        return false;
    }
    const int remaining = ctx->program->instruction_count - index - 1;
    const int last =
        index +
        (remaining < SCALAR_LIFETIME_SEARCH_LIMIT ? remaining : SCALAR_LIFETIME_SEARCH_LIMIT);
    for (int later = index + 6; later <= last; ++later) {
        if (ctx->cfg.instruction_block[later] != block) {
            return false;
        }
        HLSLScalarValue destination;
        if (instruction(ctx, later, USIL_OP_MAD, 4, 1, -1) && output(ctx, later, &destination) &&
            source_equals(ctx, later, 1, destination.component, &value)) {
            return true;
        }
    }
    return false;
}

static bool complement_blend(HLSLEmitterContext *ctx, int index) {
    if (index > ctx->program->instruction_count - 2 ||
        !instruction(ctx, index, USIL_OP_ADD, 3, 1, 1) ||
        !scalar_literal(ctx->program->instructions[index].operands + 2, UINT32_C(0x3f800000))) {
        return false;
    }
    const USILInstruction *blend = ctx->program->instructions + index + 1;
    HLSLScalarValue complement;
    HLSLScalarValue destination;
    HLSLScalarValue source;
    if (blend->opcode != USIL_OP_MAD || blend->operand_count != 4 || !blend->saturate ||
        blend->precise_mask || blend->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        ctx->skip_instruction[index + 1] || ctx->cfg.instruction_block[index] < 0 ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index + 1] ||
        !output(ctx, index, &complement) || !output(ctx, index + 1, &destination) ||
        complement.component != destination.component ||
        complement.operand.register_index != destination.operand.register_index ||
        !source_equals(ctx, index + 1, 3, destination.component, &complement) ||
        !hlsl_scalar_value(ctx, index, 1, complement.component, &source) || source.variable < 0 ||
        ctx->ssa.ssa_var_defs[source.variable] == HLSL_DEFINITION_UNKNOWN) {
        return false;
    }
    for (int operand = 0; operand < 4; ++operand) {
        if (!hlsl_scalar_modifier(blend->operands + operand, 0)) {
            return false;
        }
    }
    const DXBCOperand *factor = blend->operands + 2;
    return factor->type == OPERAND_TYPE_IMMEDIATE32 && !factor->register_index_dim &&
           factor->imm_value_count == 1 && factor->immediate_word_count == 1 &&
           factor->imm_values[0] && factor->imm_values[0] < UINT32_C(0x3f800000) &&
           factor->imm_values[0] == factor->immediate_words[0];
}

static bool retained_sample_alpha(HLSLEmitterContext *ctx, int index) {
    if (index < 1 || index > ctx->program->instruction_count - 7 ||
        !instruction(ctx, index - 1, USIL_OP_SAMPLE_L, 5, 4, -1) ||
        !instruction(ctx, index, USIL_OP_MUL, 3, 1, -1) ||
        !instruction(ctx, index + 1, USIL_OP_SAMPLE, 4, 1, -1) ||
        !instruction(ctx, index + 2, USIL_OP_MUL, 3, 1, -1) ||
        !instruction(ctx, index + 3, USIL_OP_ADD, 3, 3, 1) ||
        !instruction(ctx, index + 4, USIL_OP_MAD, 4, 3, 1) ||
        !instruction(ctx, index + 5, USIL_OP_MAD, 4, 3, 1) ||
        !instruction(ctx, index + 6, USIL_OP_MUL, 3, 1, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 1; node <= index + 6; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    const DXBCOperand *factor = ctx->program->instructions[index].operands + 2;
    if (factor->type != OPERAND_TYPE_IMMEDIATE32 || factor->register_index_dim ||
        factor->imm_value_count != 1 || factor->immediate_word_count != 1 ||
        !factor->imm_values[0] || factor->imm_values[0] >= UINT32_C(0x3f800000) ||
        factor->imm_values[0] != factor->immediate_words[0]) {
        return false;
    }
    HLSLScalarValue value;
    HLSLScalarValue alpha;
    HLSLScalarValue sample;
    HLSLScalarValue mask;
    HLSLScalarValue combined;
    if (!output(ctx, index, &value) || !hlsl_scalar_value(ctx, index, 1, value.component, &alpha) ||
        alpha.component != 3 || alpha.variable < 0 ||
        ctx->ssa.ssa_var_defs[alpha.variable] != index - 1 || !output(ctx, index + 1, &sample) ||
        !output(ctx, index + 2, &mask) ||
        !source_equals(ctx, index + 2, 2, mask.component, &sample) ||
        !output(ctx, index + 6, &combined)) {
        return false;
    }
    return (source_equals(ctx, index + 6, 1, combined.component, &value) &&
               source_equals(ctx, index + 6, 2, combined.component, &mask)) ||
           (source_equals(ctx, index + 6, 2, combined.component, &value) &&
               source_equals(ctx, index + 6, 1, combined.component, &mask));
}

bool hlsl_scalar_lifetime_fence(HLSLEmitterContext *ctx, int index, DXBCOperand *preserved) {
    if (!preserved || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index >= ctx->program->instruction_count) {
        return false;
    }
    if (retained_sample_product(ctx, index) || complement_blend(ctx, index) ||
        retained_sample_alpha(ctx, index)) {
        *preserved = ctx->program->instructions[index].operands[0];
        return true;
    }
    if (index < 2 || index > ctx->program->instruction_count - 5 ||
        !instruction(ctx, index - 2, USIL_OP_DP3, 3, 1, -1) ||
        !instruction(ctx, index - 1, USIL_OP_MAD, 4, 1, -1) ||
        !instruction(ctx, index, USIL_OP_ADD, 3, 2, 1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int block = ctx->cfg.instruction_block[index];
    const DXBCOperand *offsets = code->operands + 2;
    HLSLScalarValue root;
    HLSLScalarValue band;
    if (block < 0 || ctx->cfg.instruction_block[index - 2] != block ||
        ctx->cfg.instruction_block[index - 1] != block || !output(ctx, index - 2, &root) ||
        !output(ctx, index - 1, &band) || root.component == band.component ||
        root.operand.register_index != code->operands[0].register_index ||
        band.operand.register_index != root.operand.register_index ||
        (code->operands[0].destination_mask & (16 << root.component)) ||
        !scalar_literal(&code[-1].operands[2], UINT32_C(0x3f000000)) ||
        !scalar_literal(&code[-1].operands[3], UINT32_C(0x3f000000)) ||
        offsets->type != OPERAND_TYPE_IMMEDIATE32 || offsets->register_index_dim ||
        offsets->imm_value_count != 4 || offsets->immediate_word_count != 4 ||
        (ctx->has_deferred_float &&
            ctx->has_deferred_float[root.operand.register_index][root.component]) ||
        (ctx->has_write_redirect &&
            ctx->has_write_redirect[root.operand.register_index][root.component])) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        const bool active = (code->operands[0].destination_mask & (16 << lane)) != 0;
        if (usil_operand_source_component(offsets, lane) != lane ||
            offsets->imm_values[lane] != offsets->immediate_words[lane] ||
            (active ? !offsets->imm_values[lane] ||
                          offsets->imm_values[lane] >= UINT32_C(0x3f800000)
                    : offsets->imm_values[lane] != 0) ||
            (active && !source_equals(ctx, index, 1, lane, &band))) {
            return false;
        }
    }
    const int remaining = ctx->program->instruction_count - index - 4;
    const int last =
        index +
        (remaining < SCALAR_LIFETIME_SEARCH_LIMIT ? remaining : SCALAR_LIFETIME_SEARCH_LIMIT);
    for (int later = index + 1; later <= last; ++later) {
        if (ctx->cfg.instruction_block[later] != block) {
            return false;
        }
        if (complement_power(ctx, later, &root)) {
            *preserved = root.operand;
            return true;
        }
    }
    return false;
}

bool hlsl_scalar_lifetime_mask(
    HLSLEmitterContext *ctx, int index, DXBCOperand *preserved, DXBCOperand *mask) {
    if (!preserved || !mask || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps ||
        index < 0 || index >= ctx->program->instruction_count - 1 ||
        !instruction(ctx, index, USIL_OP_MAD, 4, 3, -1) ||
        !instruction(ctx, index + 1, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const USILInstruction *color = ctx->program->instructions + index;
    const USILInstruction *product = color + 1;
    if (color->operands[0].destination_mask != 112 ||
        product->operands[0].destination_mask != 112) {
        return false;
    }
    HLSLScalarValue retained;
    if (!hlsl_scalar_value(ctx, index + 1, 1, 0, &retained) || retained.variable < 0) {
        return false;
    }
    const int masked = ctx->ssa.ssa_var_defs[retained.variable];
    if (masked < 0 || masked > index - 4 || index - masked > 32 ||
        !instruction(ctx, masked, USIL_OP_AND, 3, 2, -1) ||
        !instruction(ctx, masked + 1, USIL_OP_ADD, 3, 1, -1) ||
        !instruction(ctx, masked + 2, USIL_OP_DERIV_RTX_COARSE, 2, 1, -1) ||
        !instruction(ctx, masked + 3, USIL_OP_DERIV_RTY_COARSE, 2, 1, -1)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        HLSLScalarValue input;
        if (!source_equals(ctx, index + 1, 1, lane, &retained) ||
            !hlsl_scalar_value(ctx, index + 1, 2, lane, &input) || input.variable < 0 ||
            ctx->ssa.ssa_var_defs[input.variable] != index || input.component != lane ||
            input.operand.register_index != color->operands[0].register_index) {
            return false;
        }
    }
    const USILInstruction *selection = ctx->program->instructions + masked;
    HLSLScalarValue shared;
    if (!hlsl_scalar_value(ctx, masked, 2, retained.component, &shared) || shared.variable < 0 ||
        ctx->ssa.ssa_var_defs[shared.variable] < 0) {
        return false;
    }
    int derivative_lane = -1;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(selection->operands[0].destination_mask & (16 << lane))) {
            continue;
        }
        HLSLScalarValue input;
        if (!source_equals(ctx, masked, 2, lane, &shared) ||
            !hlsl_scalar_value(ctx, masked, 1, lane, &input) || input.variable < 0 ||
            ctx->ssa.ssa_var_defs[input.variable] == HLSL_DEFINITION_UNKNOWN) {
            return false;
        }
        if (lane != retained.component) {
            derivative_lane = lane;
        }
    }
    HLSLScalarValue gradient = {.operand = selection->operands[0],
        .component = derivative_lane,
        .variable =
            derivative_lane < 0 ? -1 : hlsl_scalar_variable(ctx, masked, 0, derivative_lane)};
    for (int step = 1; step <= 3; ++step) {
        HLSLScalarValue destination;
        if (derivative_lane < 0 || !output(ctx, masked + step, &destination) ||
            !source_equals(ctx, masked + step, 1, destination.component, &gradient)) {
            return false;
        }
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = masked; node <= index + 1; ++node) {
        const USILInstruction *code = ctx->program->instructions + node;
        if (block < 0 || ctx->cfg.instruction_block[node] != block || ctx->skip_instruction[node] ||
            code->precise_mask) {
            return false;
        }
        for (int operand = 0; operand < code->operand_count; ++operand) {
            USILOperandUseInfo use;
            if (!usil_instruction_operand_use(ctx->program, code, operand, &use)) {
                return false;
            }
            const DXBCOperand *written = code->operands + operand;
            if (node <= index && use.use == USIL_OPERAND_USE_DESTINATION &&
                written->type == OPERAND_TYPE_TEMP &&
                written->register_index == shared.operand.register_index &&
                (usil_operand_destination_lane_mask(written) & (1u << shared.component))) {
                return false;
            }
        }
    }
    const HLSLScalarValue values[] = {retained, shared};
    for (unsigned value = 0; value < 2; ++value) {
        const int reg = values[value].operand.register_index;
        const int lane = values[value].component;
        if ((ctx->has_deferred_float && ctx->has_deferred_float[reg][lane]) ||
            (ctx->has_write_redirect && ctx->has_write_redirect[reg][lane])) {
            return false;
        }
    }
    *preserved = retained.operand;
    preserved->destination_mask = 16 << retained.component;
    *mask = shared.operand;
    mask->destination_mask = 16 << shared.component;
    return true;
}
