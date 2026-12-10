// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_scalar_value.h"
#include "hlsl_product_order.h"
#include "translation/usil_validation.h"

enum { SHARED_PRODUCT_DISTANCE = 512 };

static bool product_shape(HLSLEmitterContext *ctx, int index, USILOpcode opcode, bool registered) {
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *destination = &code->operands[0];
    if (code->opcode != opcode || code->operand_count != (opcode == USIL_OP_MUL ? 3 : 4) ||
        code->saturate || code->precise_mask ||
        code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !usil_instruction_shape_valid(ctx->program, code) || ctx->skip_instruction[index] ||
        (!registered && ctx->saved_mul_id[index]) || ctx->compiler_model.claim_owner[index] >= 0 ||
        destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        !destination->destination_mask || (destination->destination_mask & ~240)) {
        return false;
    }
    for (unsigned operand = 0; operand < 3; ++operand) {
        const DXBCOperand *value = &code->operands[operand];
        if (!hlsl_scalar_modifier(value, 0) ||
            (!hlsl_scalar_register(ctx, value) && !(operand && hlsl_scalar_fixed_cbuffer(value)))) {
            return false;
        }
    }
    for (unsigned lane = 0; lane < 4; ++lane) {
        const int reg = destination->register_index;
        if ((destination->destination_mask & (16 << lane)) &&
            ((ctx->has_deferred_float && ctx->has_deferred_float[reg][lane]) ||
                (ctx->has_write_redirect && ctx->has_write_redirect[reg][lane]))) {
            return false;
        }
    }
    return true;
}

static bool product_instruction(HLSLEmitterContext *ctx, int index, USILOpcode opcode) {
    return product_shape(ctx, index, opcode, false);
}

static bool same_factor(HLSLEmitterContext *ctx,
    int first,
    int operand,
    int lane,
    int second,
    int other_operand,
    int other_lane) {
    const DXBCOperand *left = &ctx->program->instructions[first].operands[operand];
    const DXBCOperand *right = &ctx->program->instructions[second].operands[other_operand];
    if (left->type != right->type) {
        return false;
    }
    if (left->type == OPERAND_TYPE_CONSTANT_BUFFER) {
        return left->register_index == right->register_index &&
               left->rel_offset0 == right->rel_offset0 &&
               usil_operand_source_component(left, lane) ==
                   usil_operand_source_component(right, other_lane);
    }
    HLSLScalarValue first_value;
    HLSLScalarValue second_value;
    return hlsl_scalar_value(ctx, first, operand, lane, &first_value) &&
           hlsl_scalar_value(ctx, second, other_operand, other_lane, &second_value) &&
           hlsl_scalar_equal(&first_value, &second_value);
}

/* A named product preserves the compiler's expression identity even after its
 * physical destination is overwritten. Match every consumer lane against the
 * producer's factors and current SSA values, not register spelling.
 * Keep the original MUL and MAD destinations and all intervening effects. */
static unsigned shared_component_map(
    HLSLEmitterContext *ctx, int first, int second, bool reverse, bool registered) {
    if (!product_shape(ctx, second, USIL_OP_MAD, registered) ||
        is_mask_non_contiguous(ctx->program->instructions[second].operands[0].destination_mask) ||
        !hlsl_cfg_dominates(
            &ctx->cfg, ctx->cfg.instruction_block[first], ctx->cfg.instruction_block[second])) {
        return 0;
    }
    const int source_mask = ctx->program->instructions[first].operands[0].destination_mask;
    const int destination_mask = ctx->program->instructions[second].operands[0].destination_mask;
    unsigned components = 0;
    unsigned count = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination_mask & (16 << lane))) {
            continue;
        }
        unsigned packed_lane = 0;
        bool found = false;
        for (int source_lane = 0; source_lane < 4; ++source_lane) {
            if (!(source_mask & (16 << source_lane))) {
                continue;
            }
            if (same_factor(ctx, first, 1, source_lane, second, reverse ? 2 : 1, lane) &&
                same_factor(ctx, first, 2, source_lane, second, reverse ? 1 : 2, lane)) {
                components |= packed_lane << (2 * count);
                found = true;
                break;
            }
            ++packed_lane;
        }
        if (!found) {
            return 0;
        }
        ++count;
    }
    return components | (count << 8);
}

static unsigned shared_components(HLSLEmitterContext *ctx, int first, int second, bool reverse) {
    return shared_component_map(ctx, first, second, reverse, false);
}

bool hlsl_shared_product_consumer_matches(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->saved_mul_id || !ctx->saved_mul_is_definition || !ctx->saved_mul_components ||
        !ctx->saved_mul_reverse_definition || !ctx->compiler_model.claim_owner || index < 1 ||
        index >= ctx->program->instruction_count || ctx->saved_mul_count < 1 ||
        ctx->saved_mul_count > ctx->program->instruction_count) {
        return false;
    }
    const int saved = ctx->saved_mul_id[index];
    if (saved < 1 || saved > ctx->saved_mul_count || ctx->saved_mul_is_definition[index] ||
        !ctx->saved_mul_components[index]) {
        return false;
    }
    const int begin = index < SHARED_PRODUCT_DISTANCE ? 0 : index - SHARED_PRODUCT_DISTANCE + 1;
    int producer = -1;
    for (int first = begin; first < index; ++first) {
        if (ctx->saved_mul_id[first] != saved || !ctx->saved_mul_is_definition[first]) {
            continue;
        }
        if (producer >= 0) {
            return false;
        }
        producer = first;
    }
    if (producer < 0 || ctx->saved_mul_components[producer] ||
        !product_shape(ctx, producer, USIL_OP_MUL, true)) {
        return false;
    }
    const DXBCOperand *destination = ctx->program->instructions[producer].operands;
    const int width = get_mask_component_count(destination->destination_mask);
    return width >= 2 && width <= 3 && !is_mask_non_contiguous(destination->destination_mask) &&
           shared_component_map(
               ctx, producer, index, ctx->saved_mul_reverse_definition[producer], true) ==
               ctx->saved_mul_components[index];
}

static bool packed_product_min(HLSLEmitterContext *ctx, int index) {
    if (index < 2 || !product_instruction(ctx, index - 2, USIL_OP_MUL) ||
        !product_instruction(ctx, index - 1, USIL_OP_MUL)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    if (code->opcode != USIL_OP_MIN || code->operand_count != 3 || code->precise_mask ||
        code->saturate || code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !usil_instruction_shape_valid(ctx->program, code) || ctx->skip_instruction[index] ||
        ctx->compiler_model.claim_owner[index] >= 0 ||
        code->operands[0].type != OPERAND_TYPE_TEMP || code->operands[0].destination_mask != 176 ||
        ctx->program->instructions[index - 2].operands[0].destination_mask != 112 ||
        ctx->program->instructions[index - 1].operands[0].destination_mask != 176) {
        return false;
    }
    for (int operand = 0; operand < 3; ++operand) {
        if (!hlsl_scalar_modifier(&code->operands[operand], 0) ||
            !hlsl_scalar_register(ctx, &code->operands[operand])) {
            return false;
        }
    }
    unsigned packed_lane = 0;
    bool common_first = true;
    bool common_second = true;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(176 & (16 << lane))) {
            continue;
        }
        const DXBCOperand *first = &code->operands[1];
        const DXBCOperand *second = &code->operands[2];
        if (first->type != OPERAND_TYPE_TEMP || second->type != OPERAND_TYPE_TEMP ||
            first->register_index !=
                ctx->program->instructions[index - 2].operands[0].register_index ||
            second->register_index != code->operands[0].register_index ||
            second->register_index !=
                ctx->program->instructions[index - 1].operands[0].register_index ||
            usil_operand_source_component(first, lane) != (int)packed_lane ||
            usil_operand_source_component(second, lane) != lane ||
            hlsl_operand_definition(ctx, index, 1, lane) != index - 2 ||
            hlsl_operand_definition(ctx, index, 2, lane) != index - 1) {
            return false;
        }
        common_first &= same_factor(ctx, index - 2, 1, (int)packed_lane, index - 1, 1, lane);
        common_second &= same_factor(ctx, index - 2, 2, (int)packed_lane, index - 1, 1, lane);
        ++packed_lane;
    }
    return common_first || common_second;
}

static bool packed_branch_product(HLSLEmitterContext *ctx, int index) {
    const USILProgram *program = ctx->program;
    if (index < 2 || index > program->instruction_count - 3 ||
        program->instructions[index - 1].opcode != USIL_OP_ELSE ||
        program->instructions[index + 2].opcode != USIL_OP_ENDIF ||
        !product_instruction(ctx, index, USIL_OP_MUL) ||
        program->instructions[index].operands[0].destination_mask != 176) {
        return false;
    }
    const USILInstruction *one = program->instructions + index + 1;
    const DXBCOperand *value = &one->operands[1];
    if (one->opcode != USIL_OP_MOV || one->operand_count != 2 || one->saturate ||
        one->precise_mask || one->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !usil_instruction_shape_valid(program, one) ||
        !hlsl_scalar_modifier(&one->operands[0], 0) ||
        !hlsl_scalar_register(ctx, &one->operands[0]) ||
        one->operands[0].type != OPERAND_TYPE_TEMP ||
        one->operands[0].register_index !=
            program->instructions[index].operands[0].register_index ||
        one->operands[0].destination_mask != 64 || !hlsl_scalar_modifier(value, 0) ||
        value->type != OPERAND_TYPE_IMMEDIATE32 || value->register_index_dim ||
        value->imm_value_count != 1 || value->immediate_word_count != 1 ||
        value->imm_values[0] != UINT32_C(0x3f800000) ||
        value->immediate_words[0] != UINT32_C(0x3f800000)) {
        return false;
    }
    int first = index - 2;
    while (first >= 0 && index - first < 64 &&
           ctx->cfg.instruction_flow[first].alternate != index - 1) {
        --first;
    }
    if (first < 0 || index - first >= 64 || program->instructions[first].opcode != USIL_OP_IF ||
        ctx->cfg.instruction_flow[first].end != index + 2) {
        return false;
    }
    for (int producer = first + 1; producer < index - 1; ++producer) {
        if (!product_instruction(ctx, producer, USIL_OP_MUL) ||
            program->instructions[producer].operands[0].destination_mask != 112) {
            continue;
        }
        bool equal = true;
        unsigned source_lane = 0;
        for (int lane = 0; lane < 4; ++lane) {
            if (!(176 & (16 << lane))) {
                continue;
            }
            equal &= same_factor(ctx, producer, 1, (int)source_lane, index, 1, lane) &&
                     same_factor(ctx, producer, 2, (int)source_lane, index, 2, lane);
            ++source_lane;
        }
        if (equal) {
            return true;
        }
    }
    return false;
}

void hlsl_detect_shared_fragment_products(HLSLEmitterContext *ctx) {
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->saved_mul_components || !ctx->saved_mul_id || !ctx->saved_mul_is_definition ||
        !ctx->saved_mul_reverse_definition || !ctx->compiler_model.claim_owner ||
        !ctx->compiler_model.swap_binary_operands) {
        return;
    }
    const int count = ctx->program->instruction_count;
    for (int index = 0; index < count; ++index) {
        if (packed_product_min(ctx, index) || packed_branch_product(ctx, index)) {
            ctx->compiler_model.swap_binary_operands[index] = 1;
        }
    }
    for (int first = 0; first < count; ++first) {
        bool existing_order = false;
        if (!product_instruction(ctx, first, USIL_OP_MUL) ||
            hlsl_product_order_multiply_sources(ctx, first, &existing_order)) {
            continue;
        }
        const unsigned width = get_mask_component_count(
            ctx->program->instructions[first].operands[0].destination_mask);
        if (width < 2 || width > 3 ||
            is_mask_non_contiguous(
                ctx->program->instructions[first].operands[0].destination_mask)) {
            continue;
        }
        unsigned short matches[SHARED_PRODUCT_DISTANCE] = {0};
        bool reused = false;
        bool reverse = false;
        for (int distance = 1; distance < SHARED_PRODUCT_DISTANCE && first + distance < count;
            ++distance) {
            if (!reused) {
                reverse = !shared_components(ctx, first, first + distance, false);
            }
            matches[distance] =
                (unsigned short)shared_components(ctx, first, first + distance, reverse);
            reused |= matches[distance] != 0;
        }
        if (!reused) {
            continue;
        }
        const int saved_id = ++ctx->saved_mul_count;
        ctx->saved_mul_id[first] = saved_id;
        ctx->saved_mul_is_definition[first] = true;
        ctx->saved_mul_reverse_definition[first] = reverse;
        for (int distance = 1; distance < SHARED_PRODUCT_DISTANCE && first + distance < count;
            ++distance) {
            if (matches[distance]) {
                ctx->saved_mul_id[first + distance] = saved_id;
                ctx->saved_mul_components[first + distance] = matches[distance];
            }
        }
    }
}
