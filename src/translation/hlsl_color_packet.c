// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_color_packet.h"
#include "hlsl_cross_product.h"
#include "hlsl_product_order.h"
#include "hlsl_scalar_value.h"
#include "translation/hlsl_source_quality.h"
#include "translation/usil_validation.h"

#include <stdlib.h>

struct HLSLColorPacketPlan {
    int first;
    int reg;
    bool emitting;
};

static bool fixed_temp(const DXBCOperand *value) {
    return value->type == OPERAND_TYPE_TEMP && value->register_index >= 0 &&
           value->register_index_dim == 1 && value->index_has_immediate[0] &&
           !value->index_representations[0] && !value->index_value_exceeds_int[0] &&
           value->index_values[0] == (unsigned)value->register_index && !value->rel_op0 &&
           !value->rel_op1 && !value->rel_op2;
}

bool hlsl_color_packet_permute(const DXBCOperand *operand, int *write_mask, DXBCOperand *output) {
    static const uint8_t order[4] = {3, 0, 1, 2};
    if (!operand || !write_mask || !output || !fixed_temp(operand) || (*write_mask & ~240) ||
        (operand->destination_mask & ~240)) {
        return false;
    }
    DXBCOperand candidate = *operand;
    int mask = *write_mask;
    if (operand->swizzle_mode == 0) {
        candidate.swizzle_mode = 1;
        for (int lane = 0; lane < 4; ++lane) {
            candidate.swizzle[lane] = order[lane];
        }
        if (!mask) {
            mask = operand->destination_mask ? operand->destination_mask : 240;
        }
    } else if (operand->swizzle_mode == 1 || operand->swizzle_mode == 2) {
        for (int lane = 0; lane < 4; ++lane) {
            const int component = operand->swizzle[operand->swizzle_mode == 2 ? 0 : lane];
            if (component < 0 || component > 3) {
                return false;
            }
            candidate.swizzle[lane] = order[component];
        }
    } else {
        return false;
    }
    *output = candidate;
    *write_mask = mask;
    return true;
}

static bool identity(const DXBCOperand *value) {
    if (!hlsl_scalar_modifier(value, 0) || value->swizzle_mode != 1) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (value->swizzle[lane] != lane) {
            return false;
        }
    }
    return true;
}

static bool node(const USILInstruction *instruction, USILOpcode opcode, int operands) {
    if (instruction->opcode != opcode || instruction->operand_count != operands ||
        instruction->precise_mask || instruction->saturate ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE) {
        return false;
    }
    for (int operand = 0; operand < operands; ++operand) {
        if (!hlsl_scalar_modifier(instruction->operands + operand, 0)) {
            return false;
        }
    }
    return true;
}

static bool buffer_tuple(HLSLEmitterContext *ctx, const DXBCOperand *value) {
    if (value->type != OPERAND_TYPE_CONSTANT_BUFFER || !identity(value) ||
        value->register_index < 0 || value->rel_offset0 < 0 || value->register_index_dim != 2 ||
        !value->index_has_immediate[0] || !value->index_has_immediate[1] ||
        value->index_representations[0] || value->index_representations[1] ||
        value->index_value_exceeds_int[0] || value->index_value_exceeds_int[1] ||
        value->index_values[0] != (unsigned)value->register_index ||
        value->index_values[1] != (unsigned)value->rel_offset0) {
        return false;
    }
    int declarations = 0;
    for (int index = 0; index < ctx->program->cbuffer_count; ++index) {
        const USILConstantBuffer *buffer = ctx->program->cbuffers + index;
        if (buffer->reg_idx == value->register_index) {
            if (buffer->dynamic_indexed || buffer->size <= value->rel_offset0) {
                return false;
            }
            ++declarations;
        }
    }
    return declarations == 1;
}

static bool operand_supported(const DXBCOperand *value, int reg, unsigned depth) {
    if (!value) {
        return true;
    }
    if (depth >= DXBC_MAX_NESTED_OPERAND_TOKENS) {
        return false;
    }
    if (value->type == OPERAND_TYPE_TEMP && value->register_index == reg) {
        DXBCOperand mapped;
        int mask = 0;
        if (!hlsl_color_packet_permute(value, &mask, &mapped)) {
            return false;
        }
    }
    return operand_supported(value->rel_op0, reg, depth + 1) &&
           operand_supported(value->rel_op1, reg, depth + 1) &&
           operand_supported(value->rel_op2, reg, depth + 1);
}

static bool scope_supported(HLSLEmitterContext *ctx, int first, int reg) {
    if (!ctx->has_int_temp || !ctx->has_ftoi_temp || !ctx->has_deferred_float ||
        !ctx->has_write_redirect || is_register_decomposed(ctx, reg)) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
            ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane]) {
            return false;
        }
    }
    const int block = ctx->cfg.instruction_block[first];
    for (int index = first; index < ctx->program->instruction_count; ++index) {
        if (!hlsl_cfg_dominates(&ctx->cfg, block, ctx->cfg.instruction_block[index]) ||
            (ctx->inst_reg_is_scrambled && (hlsl_register_is_scrambled(ctx, index, reg) ||
                                               hlsl_register_is_scrambled(ctx, index + 1, reg)))) {
            return false;
        }
        const USILInstruction *instruction = ctx->program->instructions + index;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            if (!operand_supported(instruction->operands + operand, reg, 0)) {
                return false;
            }
        }
    }
    return true;
}

static bool response_packet(HLSLEmitterContext *ctx, int first) {
    unsigned pairs = 0;
    bool cross_join = false;
    for (int index = first + 1; index < ctx->program->instruction_count; ++index) {
        pairs += hlsl_product_order_reverses_unit_pair(ctx, index) ? 1u : 0u;
        DXBCOperand joined;
        cross_join |= hlsl_cross_product_join(ctx, index, &joined);
    }
    return pairs >= 2 && cross_join;
}

bool hlsl_color_packet_orders_product(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->use_uint_temps || ctx->color_packet_plan || !ctx->cfg.instruction_flow || index < 0 ||
        index >= ctx->program->instruction_count) {
        return false;
    }
    const USILInstruction *product = ctx->program->instructions + index;
    if (!node(product, USIL_OP_MUL, 3) || ctx->skip_instruction[index] ||
        ctx->cfg.instruction_flow[index].parent >= 0 || !fixed_temp(product->operands) ||
        product->operands[0].register_index >= ctx->temp_state_count ||
        product->operands[0].destination_mask != 240 || !fixed_temp(product->operands + 1) ||
        product->operands[1].register_index >= ctx->temp_state_count ||
        product->operands[1].register_index == product->operands[0].register_index ||
        !scope_supported(ctx, index, product->operands[0].register_index)) {
        return false;
    }
    static const uint8_t components[4] = {0, 3, 1, 2};
    for (int operand = 1; operand <= 2; ++operand) {
        for (int lane = 0; lane < 4; ++lane) {
            if (usil_operand_source_component(product->operands + operand, lane) !=
                components[lane]) {
                return false;
            }
        }
    }
    DXBCOperand color = product->operands[2];
    color.swizzle_mode = 1;
    for (int lane = 0; lane < 4; ++lane) {
        color.swizzle[lane] = (uint8_t)lane;
    }
    return buffer_tuple(ctx, &color) && response_packet(ctx, index);
}

static bool candidate(HLSLEmitterContext *ctx, int first, int reg) {
    const USILInstruction *product = ctx->program->instructions + first;
    if (!node(product, USIL_OP_MUL, 3) || !fixed_temp(product->operands) ||
        product->operands[0].register_index != reg ||
        product->operands[0].destination_mask != 240 || ctx->skip_instruction[first] ||
        ctx->cfg.instruction_flow[first].parent >= 0) {
        return false;
    }
    const int factor = product->operands[1].type == OPERAND_TYPE_CONSTANT_BUFFER ? 1 : 2;
    const DXBCOperand *input = product->operands + (3 - factor);
    if (!buffer_tuple(ctx, product->operands + factor) || !fixed_temp(input) || !identity(input) ||
        input->register_index == reg || !scope_supported(ctx, first, reg)) {
        return false;
    }
    return response_packet(ctx, first);
}

bool hlsl_color_packet_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->color_packet_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->use_uint_temps || !ctx->cfg.instruction_flow || ctx->program->instruction_count < 4) {
        return true;
    }
    const int count = ctx->program->instruction_count;
    const USILInstruction *output = ctx->program->instructions + count - 2;
    if (!node(output + 1, USIL_OP_RET, 0) || !node(output, USIL_OP_MOV, 2) ||
        output->operands[0].type != OPERAND_TYPE_OUTPUT ||
        output->operands[0].register_index != 0 || output->operands[0].destination_mask != 240 ||
        !fixed_temp(output->operands + 1) || !identity(output->operands + 1)) {
        return true;
    }
    const int reg = output->operands[1].register_index;
    if (reg >= ctx->temp_state_count) {
        return true;
    }
    int selected = -1;
    for (int first = 0; first < count - 2; ++first) {
        if (candidate(ctx, first, reg)) {
            if (selected >= 0) {
                return true;
            }
            selected = first;
        }
    }
    if (selected < 0) {
        return true;
    }
    ctx->color_packet_plan = calloc(1, sizeof(*ctx->color_packet_plan));
    if (!ctx->color_packet_plan) {
        return false;
    }
    ctx->color_packet_plan->first = selected;
    ctx->color_packet_plan->reg = reg;
    return true;
}

void hlsl_color_packet_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->color_packet_plan);
        ctx->color_packet_plan = NULL;
    }
}

void hlsl_color_packet_begin(HLSLEmitterContext *ctx) {
    if (ctx && ctx->color_packet_plan) {
        ctx->color_packet_plan->emitting = true;
        hlsl_source_quality_emission(ctx,
            HLSL_SOURCE_ARTIFACT_LANE_TRANSPORT | HLSL_SOURCE_ARTIFACT_INSTRUCTION_ASSIGNMENT,
            false,
            ctx->color_packet_plan->first);
    }
}

void hlsl_color_packet_end(HLSLEmitterContext *ctx) {
    if (ctx && ctx->color_packet_plan) {
        ctx->color_packet_plan->emitting = false;
    }
}

int hlsl_color_packet_operand(
    HLSLEmitterContext *ctx, const DXBCOperand *operand, int *write_mask, DXBCOperand *output) {
    const struct HLSLColorPacketPlan *plan = ctx ? ctx->color_packet_plan : NULL;
    if (!plan || !plan->emitting || ctx->current_instruction_index < plan->first ||
        ctx->current_instruction_index >= ctx->program->instruction_count || !operand ||
        operand->type != OPERAND_TYPE_TEMP || operand->register_index != plan->reg) {
        return 0;
    }
    return hlsl_color_packet_permute(operand, write_mask, output) ? 1 : -1;
}
