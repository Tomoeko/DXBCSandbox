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

bool hlsl_scalar_lifetime_fence(HLSLEmitterContext *ctx, int index, DXBCOperand *preserved) {
    if (!preserved || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 2 ||
        index > ctx->program->instruction_count - 5 ||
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
