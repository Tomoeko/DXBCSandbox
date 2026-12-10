// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_product_order.h"
#include "hlsl_cross_product.h"
#include "hlsl_normal_scale.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

enum { PRODUCT_SEARCH_LIMIT = 256, PRODUCT_COMPONENTS = 3, HALF_CLAMP_SEARCH_LIMIT = 16 };

static bool shape_with_modifier(HLSLEmitterContext *ctx,
    int index,
    USILOpcode opcode,
    int operands,
    int width,
    int modified,
    unsigned modifier,
    bool saturated) {
    if (index < 0 || index >= ctx->program->instruction_count) {
        return false;
    }
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = &instruction->operands[0];
    if (instruction->opcode != opcode || instruction->operand_count != operands ||
        instruction->saturate != saturated || instruction->precise_mask ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index] ||
        destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        (destination->destination_mask & ~240) ||
        get_mask_component_count(destination->destination_mask) != width) {
        return false;
    }
    for (int operand = 0; operand < operands; ++operand) {
        if (!hlsl_scalar_modifier(
                instruction->operands + operand, operand == modified ? modifier : 0u)) {
            return false;
        }
    }
    return true;
}

static bool shape_with_saturation(HLSLEmitterContext *ctx,
    int index,
    USILOpcode opcode,
    int operands,
    int width,
    int negative,
    bool saturated) {
    return shape_with_modifier(ctx, index, opcode, operands, width, negative, 1u, saturated);
}

static bool shape(
    HLSLEmitterContext *ctx, int index, USILOpcode opcode, int operands, int width, int negative) {
    return shape_with_saturation(ctx, index, opcode, operands, width, negative, false);
}

static bool values(
    HLSLEmitterContext *ctx, int index, int operand, HLSLScalarValue output[PRODUCT_COMPONENTS]) {
    const unsigned mask =
        usil_operand_destination_lane_mask(&ctx->program->instructions[index].operands[0]);
    unsigned next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (mask & (1u << lane)) {
            if (next == PRODUCT_COMPONENTS ||
                !hlsl_scalar_value(ctx, index, operand, lane, output + next)) {
                return false;
            }
            ++next;
        }
    }
    return next > 0;
}

static bool lane_destination(HLSLEmitterContext *ctx, int index, int lane, HLSLScalarValue *value) {
    const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
    const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
    if (!(destination->destination_mask & (16 << lane)) || variable < 0 ||
        variable >= ctx->ssa.ssa_var_count || ctx->ssa.ssa_var_defs[variable] != index) {
        return false;
    }
    *value = (HLSLScalarValue){.operand = *destination, .component = lane, .variable = variable};
    return true;
}

static bool destinations(
    HLSLEmitterContext *ctx, int index, HLSLScalarValue output[PRODUCT_COMPONENTS]) {
    const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
    unsigned next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination->destination_mask & (16 << lane))) {
            continue;
        }
        if (next == PRODUCT_COMPONENTS || !lane_destination(ctx, index, lane, output + next)) {
            return false;
        }
        ++next;
    }
    return next > 0;
}

static bool equal(const HLSLScalarValue *left, const HLSLScalarValue *right, int width) {
    for (int lane = 0; lane < width; ++lane) {
        if (!hlsl_scalar_equal(left + lane, right + lane)) {
            return false;
        }
    }
    return true;
}

static bool literal_bits(const DXBCOperand *operand, uint32_t bits) {
    if (operand->type != OPERAND_TYPE_IMMEDIATE32 || operand->register_index_dim ||
        (operand->imm_value_count != 1 && operand->imm_value_count != 4) ||
        operand->imm_value_count != operand->immediate_word_count) {
        return false;
    }
    for (int word = 0; word < operand->imm_value_count; ++word) {
        if (operand->imm_values[word] != bits || operand->immediate_words[word] != bits) {
            return false;
        }
    }
    return true;
}

static bool vector_literal_bits(const DXBCOperand *operand, int mask, uint32_t bits) {
    if (operand->type != OPERAND_TYPE_IMMEDIATE32 || operand->register_index_dim ||
        operand->imm_value_count != 4 || operand->immediate_word_count != 4) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t expected = mask & (16 << lane) ? bits : 0;
        if (operand->imm_values[lane] != expected || operand->immediate_words[lane] != expected ||
            usil_operand_source_component(operand, lane) != lane) {
            return false;
        }
    }
    return true;
}

static bool buffer_scalar_reference(
    HLSLEmitterContext *ctx, const DXBCOperand *operand, bool require_static_declaration) {
    if (operand->type != OPERAND_TYPE_CONSTANT_BUFFER || operand->register_index < 0 ||
        operand->rel_offset0 < 0 || operand->register_index_dim != 2 ||
        !operand->index_has_immediate[0] || !operand->index_has_immediate[1] ||
        operand->index_representations[0] || operand->index_representations[1] ||
        operand->index_value_exceeds_int[0] || operand->index_value_exceeds_int[1] ||
        operand->index_values[0] != (unsigned)operand->register_index ||
        operand->index_values[1] != (unsigned)operand->rel_offset0 ||
        !is_replicate_swizzle(operand) || operand->swizzle[0] > 3) {
        return false;
    }
    int declarations = 0;
    for (int index = 0; index < ctx->program->cbuffer_count; ++index) {
        const USILConstantBuffer *buffer = ctx->program->cbuffers + index;
        if (buffer->reg_idx == operand->register_index) {
            if ((require_static_declaration && buffer->dynamic_indexed) ||
                buffer->size <= operand->rel_offset0) {
                return false;
            }
            ++declarations;
        }
    }
    return declarations == 1;
}

static bool buffer_scalar(HLSLEmitterContext *ctx, const DXBCOperand *operand) {
    return buffer_scalar_reference(ctx, operand, true);
}

bool hlsl_product_order_reverses_dot_clamp(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index >= ctx->program->instruction_count || !shape(ctx, index - 1, USIL_OP_DP3, 3, 1, -1) ||
        !shape(ctx, index, USIL_OP_MAX, 3, 1, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    const USILInstruction *clamp = ctx->program->instructions + index;
    const DXBCOperand *literal = clamp->operands + 2;
    if (block < 0 || ctx->cfg.instruction_block[index - 1] != block ||
        literal->type != OPERAND_TYPE_IMMEDIATE32 || literal->imm_value_count != 1 ||
        literal->immediate_word_count != 1 || !literal->imm_values[0] ||
        literal->imm_values[0] >= UINT32_C(0x38d1b718) ||
        literal->imm_values[0] != literal->immediate_words[0]) {
        return false;
    }
    HLSLScalarValue dot[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    const DXBCOperand *previous = ctx->program->instructions[index - 1].operands;
    return previous->register_index == clamp->operands[0].register_index &&
           previous->destination_mask == clamp->operands[0].destination_mask &&
           destinations(ctx, index - 1, dot) && values(ctx, index, 1, input) &&
           hlsl_scalar_equal(dot, input);
}

static int clamped_blend_index(HLSLEmitterContext *ctx, int index) {
    if (!shape(ctx, index, USIL_OP_MUL, 3, 3, -1)) {
        return -1;
    }
    int clamp = index + 1;
    if (shape(ctx, clamp, USIL_OP_MAD, 4, 3, -1)) {
        HLSLScalarValue light[PRODUCT_COMPONENTS];
        HLSLScalarValue input[PRODUCT_COMPONENTS];
        if (!shape(ctx, clamp + 1, USIL_OP_MAX, 3, 3, -1) || !destinations(ctx, clamp, light) ||
            !values(ctx, clamp + 1, 1, input) || !equal(light, input, 3)) {
            return -1;
        }
        ++clamp;
    }
    if (!shape(ctx, clamp, USIL_OP_MAX, 3, 3, -1) ||
        !shape(ctx, clamp + 1, USIL_OP_MAD, 4, 3, -1)) {
        return -1;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index; node <= clamp + 1; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return -1;
        }
    }
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    return destinations(ctx, clamp, base) && values(ctx, clamp + 1, 3, input) &&
                   equal(base, input, 3)
               ? clamp + 1
               : -1;
}

typedef enum {
    FOG_BLEND_NONE,
    FOG_BLEND_VECTOR_PRODUCT,
    FOG_BLEND_LITERAL_PRODUCT
} FogBlendProduct;

static FogBlendProduct fog_blend_product(HLSLEmitterContext *ctx, int index, int blend) {
    if (blend < 0 || blend > ctx->program->instruction_count - 4 ||
        !shape(ctx, blend + 1, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, blend + 2, USIL_OP_DIV, 3, 1, -1)) {
        return FOG_BLEND_NONE;
    }
    const USILInstruction *code = ctx->program->instructions;
    const DXBCOperand *product = code[index].operands;
    const bool literal_first = product[2].type == OPERAND_TYPE_IMMEDIATE32;
    const FogBlendProduct kind =
        literal_first ? FOG_BLEND_LITERAL_PRODUCT : FOG_BLEND_VECTOR_PRODUCT;
    const DXBCOperand *scale = literal_first ? product + 2 : code[blend + 1].operands + 2;
    if (product[0].destination_mask != 112 || code[blend + 1].operands[0].destination_mask != 112 ||
        (literal_first ? !ctx->use_uint_temps
                       : product[2].type != OPERAND_TYPE_TEMP ||
                             product[0].register_index != product[2].register_index) ||
        !scale->imm_values[0] || scale->imm_values[0] >= UINT32_C(0x3f800000) ||
        !vector_literal_bits(scale, 112, scale->imm_values[0]) ||
        code[blend + 2].operands[1].type != OPERAND_TYPE_INPUT ||
        !buffer_scalar_reference(ctx, code[blend + 2].operands + 2, false)) {
        return FOG_BLEND_NONE;
    }
    HLSLScalarValue original[PRODUCT_COMPONENTS];
    HLSLScalarValue scaled[PRODUCT_COMPONENTS];
    HLSLScalarValue accumulated[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index, original) ||
        !values(ctx, blend + 1, literal_first ? 2 : 1, input) || !equal(original, input, 3) ||
        !destinations(ctx, blend + 1, scaled) || !destinations(ctx, blend, accumulated)) {
        return FOG_BLEND_NONE;
    }
    for (int operand = 1; operand <= (literal_first ? 1 : 2); ++operand) {
        if (!values(ctx, index, operand, input)) {
            return FOG_BLEND_NONE;
        }
        unsigned components = 0;
        for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
            const unsigned bit = 1u << (unsigned)input[lane].component;
            if (input[lane].operand.type != OPERAND_TYPE_TEMP ||
                (operand == 1 && input[lane].component != lane) || (components & bit) ||
                input[lane].variable < 0 ||
                ctx->ssa.ssa_var_defs[input[lane].variable] == HLSL_DEFINITION_UNKNOWN) {
                return FOG_BLEND_NONE;
            }
            components |= bit;
        }
    }
    if (literal_first) {
        if (!values(ctx, blend + 1, 1, input)) {
            return FOG_BLEND_NONE;
        }
        for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
            if (input[lane].operand.type != OPERAND_TYPE_TEMP || input[lane].component != lane ||
                input[lane].variable < 0 ||
                ctx->ssa.ssa_var_defs[input[lane].variable] == HLSL_DEFINITION_UNKNOWN) {
                return FOG_BLEND_NONE;
            }
        }
    }
    const int block = ctx->cfg.instruction_block[index];
    const int available = ctx->program->instruction_count - blend - 1;
    const int last =
        blend + (available < HALF_CLAMP_SEARCH_LIMIT ? available : HALF_CLAMP_SEARCH_LIMIT);
    for (int later = blend + 1; later <= last; ++later) {
        if (block < 0 || ctx->cfg.instruction_block[later] != block) {
            return FOG_BLEND_NONE;
        }
        if (later <= blend + 2) {
            continue;
        }
        if (shape(ctx, later, USIL_OP_MAD, 4, 3, -1)) {
            HLSLScalarValue weight[PRODUCT_COMPONENTS];
            const bool joined = values(ctx, later, 1, weight) &&
                                hlsl_scalar_equal(weight, weight + 1) &&
                                hlsl_scalar_equal(weight, weight + 2) && weight[0].variable >= 0 &&
                                ctx->ssa.ssa_var_defs[weight[0].variable] >= 0 &&
                                values(ctx, later, 2, input) && equal(scaled, input, 3) &&
                                values(ctx, later, 3, input) && equal(accumulated, input, 3);
            return joined ? kind : FOG_BLEND_NONE;
        }
        const USILInstruction *instruction = code + later;
        if (instruction->operands[0].type != OPERAND_TYPE_TEMP ||
            get_mask_component_count(instruction->operands[0].destination_mask) != 1 ||
            ctx->skip_instruction[later]) {
            return FOG_BLEND_NONE;
        }
    }
    return FOG_BLEND_NONE;
}

static int fog_weight_blend(HLSLEmitterContext *ctx,
    int first,
    const HLSLScalarValue retained[PRODUCT_COMPONENTS],
    const HLSLScalarValue lighting[PRODUCT_COMPONENTS]) {
    if (first < 1 || first > ctx->program->instruction_count - 6 ||
        !shape(ctx, first - 1, USIL_OP_MAD, 4, 3, -1) ||
        !shape(ctx, first, USIL_OP_DIV, 3, 1, -1) || !shape(ctx, first + 1, USIL_OP_ADD, 3, 1, 1) ||
        !shape(ctx, first + 2, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, first + 3, USIL_OP_MAX, 3, 1, -1)) {
        return -1;
    }
    const USILInstruction *code = ctx->program->instructions + first;
    const bool linear = code[4].opcode == USIL_OP_MAD;
    const bool squared = !linear && code[5].opcode == USIL_OP_MUL;
    if (!linear && first > ctx->program->instruction_count - 8) {
        return -1;
    }
    const bool clamped = !linear && (!squared || code[7].opcode == USIL_OP_MIN);
    const int exponential = squared ? 6 : 5;
    const int blend = linear ? 5 : squared && clamped ? 8 : 7;
    if (first > ctx->program->instruction_count - blend - 1 ||
        !shape(ctx, first + blend, USIL_OP_MAD, 4, 3, -1)) {
        return -1;
    }
    const DXBCOperand *denominator = code[0].operands + 2;
    const DXBCOperand *scale = code[2].operands + 2;
    const DXBCOperand *range = code[4].operands + 2;
    const DXBCOperand *bias = code[4].operands + 3;
    if (code[0].operands[1].type != OPERAND_TYPE_INPUT ||
        !hlsl_scalar_register(ctx, code[0].operands + 1) ||
        !buffer_scalar_reference(ctx, denominator, false) ||
        !buffer_scalar_reference(ctx, scale, false) || !buffer_scalar(ctx, range) ||
        denominator->register_index != scale->register_index ||
        denominator->rel_offset0 != scale->rel_offset0 ||
        denominator->swizzle[0] == scale->swizzle[0] ||
        !literal_bits(code[1].operands + 2, UINT32_C(0x3f800000)) ||
        !literal_bits(code[3].operands + 2, 0)) {
        return -1;
    }
    if (linear) {
        if (!shape_with_saturation(ctx, first + 4, USIL_OP_MAD, 4, 1, -1, true) ||
            !buffer_scalar(ctx, bias) || range->register_index != bias->register_index ||
            range->rel_offset0 != bias->rel_offset0 || range->swizzle[0] == bias->swizzle[0]) {
            return -1;
        }
    } else if (!shape(ctx, first + 4, USIL_OP_MUL, 3, 1, -1) ||
               (squared && !shape(ctx, first + 5, USIL_OP_MUL, 3, 1, 2)) ||
               !shape(ctx, first + exponential, USIL_OP_EXP, 2, 1, squared ? -1 : 1) ||
               (clamped &&
                   (!shape(ctx, first + blend - 1, USIL_OP_MIN, 3, 1, -1) ||
                       !literal_bits(code[blend - 1].operands + 2, UINT32_C(0x3f800000))))) {
        return -1;
    }
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue accumulated[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    if (!values(ctx, first - 1, 3, input) || !equal(lighting, input, 3) ||
        !destinations(ctx, first - 1, accumulated)) {
        return -1;
    }
    for (int step = 0; step < blend - 1; ++step) {
        if (!destinations(ctx, first + step, weight) || !values(ctx, first + step + 1, 1, input) ||
            !hlsl_scalar_equal(weight, input)) {
            return -1;
        }
        if (squared && step == 4 &&
            (!values(ctx, first + 5, 2, input) || !hlsl_scalar_equal(weight, input))) {
            return -1;
        }
    }
    return destinations(ctx, first + blend - 1, weight) && values(ctx, first + blend, 1, input) &&
                   hlsl_scalar_equal(weight, input) && hlsl_scalar_equal(weight, input + 1) &&
                   hlsl_scalar_equal(weight, input + 2) && values(ctx, first + blend, 2, input) &&
                   equal(retained, input, 3) && values(ctx, first + blend, 3, input) &&
                   equal(accumulated, input, 3)
               ? first + blend
               : -1;
}

/* A clamped lighting tuple and a retained RGB product meet after the scalar
 * fog interval. Keep this independent product's source order through FXC. */
static bool retained_fog_product(HLSLEmitterContext *ctx, int index) {
    if (ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE || !ctx->use_uint_temps ||
        !ctx->compiler_model.claim_owner || index < 1 ||
        !shape(ctx, index - 1, USIL_OP_MAX, 3, 3, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 3, -1) ||
        (ctx->saved_mul_id && ctx->saved_mul_id[index])) {
        return false;
    }
    const DXBCOperand *operands = ctx->program->instructions[index].operands;
    if (operands[0].destination_mask != 112 || operands[1].type != OPERAND_TYPE_TEMP ||
        operands[2].type != OPERAND_TYPE_TEMP ||
        operands[0].register_index != operands[2].register_index ||
        operands[0].register_index == operands[1].register_index ||
        !literal_bits(ctx->program->instructions[index - 1].operands + 2, 0)) {
        return false;
    }
    HLSLScalarValue retained[PRODUCT_COMPONENTS];
    HLSLScalarValue lighting[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index, retained) || !destinations(ctx, index - 1, lighting)) {
        return false;
    }
    for (int operand = 1; operand <= 2; ++operand) {
        if (!values(ctx, index, operand, input)) {
            return false;
        }
        for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
            if (input[lane].component != lane || input[lane].variable < 0 ||
                ctx->ssa.ssa_var_defs[input[lane].variable] < 0) {
                return false;
            }
        }
    }
    const int block = ctx->cfg.instruction_block[index];
    const int remaining = ctx->program->instruction_count - index - 1;
    const int last = index + (remaining < 40 ? remaining : 40);
    for (int node = index - 1; node <= last; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block || ctx->skip_instruction[node] ||
            ctx->compiler_model.claim_owner[node] >= 0) {
            return false;
        }
        const int blend = node > index ? fog_weight_blend(ctx, node, retained, lighting) : -1;
        if (blend >= 0 && blend <= last) {
            for (int tail = node + 1; tail <= blend; ++tail) {
                if (ctx->cfg.instruction_block[tail] != block || ctx->skip_instruction[tail] ||
                    ctx->compiler_model.claim_owner[tail] >= 0) {
                    return false;
                }
            }
            return true;
        }
    }
    return false;
}

bool hlsl_product_order_reverses_final_blend(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index > ctx->program->instruction_count - 4) {
        return false;
    }
    if (retained_fog_product(ctx, index)) {
        return true;
    }
    if (index >= 3 && clamped_blend_index(ctx, index - 3) == index - 1 &&
        fog_blend_product(ctx, index - 3, index - 1) == FOG_BLEND_LITERAL_PRODUCT) {
        return true;
    }
    const int blend = clamped_blend_index(ctx, index);
    if (blend < 0) {
        return false;
    }
    if (fog_blend_product(ctx, index, blend) == FOG_BLEND_VECTOR_PRODUCT) {
        return true;
    }
    if (!shape(ctx, blend + 1, USIL_OP_MAD, 4, 3, -1) ||
        ctx->cfg.instruction_block[blend + 1] != ctx->cfg.instruction_block[index]) {
        return false;
    }
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue blended[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index, product) || !destinations(ctx, blend, blended) ||
        !values(ctx, blend + 1, 3, input) || !equal(blended, input, 3)) {
        return false;
    }
    bool consumed = false;
    for (int node = blend; node <= blend + 1; ++node) {
        const DXBCOperand *factor = ctx->program->instructions[node].operands + 2;
        if (node == blend && factor->type == OPERAND_TYPE_TEMP) {
            const DXBCOperand *code = ctx->program->instructions[index].operands;
            HLSLScalarValue weight[PRODUCT_COMPONENTS];
            HLSLScalarValue retained[PRODUCT_COMPONENTS];
            if (code[2].type != OPERAND_TYPE_TEMP ||
                code[0].register_index != code[2].register_index ||
                !values(ctx, index, 2, retained) || !values(ctx, node, 2, weight) ||
                !hlsl_scalar_equal(weight, weight + 1) || !hlsl_scalar_equal(weight, weight + 2) ||
                weight[0].variable < 0 || ctx->ssa.ssa_var_defs[weight[0].variable] < 0 ||
                !values(ctx, node, 1, input)) {
                return false;
            }
            unsigned components = 0;
            for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
                const unsigned component = 1u << (unsigned)retained[lane].component;
                if (components & component) {
                    return false;
                }
                components |= component;
            }
            consumed |= equal(product, input, 3);
            continue;
        }
        if (factor->type != OPERAND_TYPE_IMMEDIATE32 ||
            (factor->imm_value_count != 1 && factor->imm_value_count != 4) ||
            factor->imm_value_count != factor->immediate_word_count ||
            !values(ctx, node, 1, input)) {
            return false;
        }
        for (int word = 0; word < factor->imm_value_count; ++word) {
            if (factor->imm_values[word] != factor->immediate_words[word]) {
                return false;
            }
        }
        consumed |= equal(product, input, 3);
    }
    return consumed;
}

static bool alpha_test(HLSLEmitterContext *ctx, int index) {
    if (index > ctx->program->instruction_count - 3 ||
        !shape(ctx, index + 1, USIL_OP_LT, 3, 1, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const USILInstruction *discard = code + 2;
    if (!buffer_scalar(ctx, &code[0].operands[3]) || !literal_bits(&code[1].operands[2], 0) ||
        discard->opcode != USIL_OP_DISCARD || discard->operand_count != 1 || discard->saturate ||
        discard->precise_mask || discard->condition_test != DXBC_INSTRUCTION_TEST_NONZERO ||
        ctx->skip_instruction[index + 2] || !hlsl_scalar_modifier(&discard->operands[0], 0) ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index + 1] ||
        !hlsl_cfg_dominates(
            &ctx->cfg, ctx->cfg.instruction_block[index], ctx->cfg.instruction_block[index + 2])) {
        return false;
    }
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    HLSLScalarValue comparison[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue discarded;
    return destinations(ctx, index, product) && destinations(ctx, index + 1, comparison) &&
           values(ctx, index + 1, 1, input) && equal(product, input, 1) &&
           hlsl_scalar_value(ctx, index + 2, 0, 0, &discarded) &&
           hlsl_scalar_equal(&discarded, comparison);
}

static bool terminal_blend(HLSLEmitterContext *ctx, int index) {
    if (!shape(ctx, index + 1, USIL_OP_MAD, 4, 3, -1) ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index + 1]) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    if (code[0].operands[0].register_index != code[1].operands[0].register_index) {
        return false;
    }
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue added[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    return destinations(ctx, index, difference) && values(ctx, index, 3, base) &&
           values(ctx, index + 1, 1, weight) && values(ctx, index + 1, 2, input) &&
           values(ctx, index + 1, 3, added) && equal(difference, input, 3) && equal(base, added, 3);
}

static bool derivative_interval(HLSLEmitterContext *ctx, int product, int blend) {
    if (blend - product > 32 || blend > ctx->program->instruction_count - 3 ||
        ctx->cfg.instruction_block[blend] != ctx->cfg.instruction_block[product] ||
        !shape(ctx, blend + 1, USIL_OP_DIV, 3, 1, -1) ||
        !literal_bits(&ctx->program->instructions[blend + 1].operands[1], UINT32_C(0x3f800000))) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[product];
    HLSLScalarValue output[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue numerator[PRODUCT_COMPONENTS];
    HLSLScalarValue reciprocal[PRODUCT_COMPONENTS];
    if (!destinations(ctx, product, output) || !destinations(ctx, blend, numerator) ||
        !destinations(ctx, blend + 1, reciprocal)) {
        return false;
    }
    unsigned axes = 0;
    for (int index = product + 1; index < blend; ++index) {
        if (ctx->cfg.instruction_block[index] != block) {
            return false;
        }
        const USILOpcode opcode = ctx->program->instructions[index].opcode;
        const unsigned axis = opcode == USIL_OP_DERIV_RTX_COARSE   ? 1u
                              : opcode == USIL_OP_DERIV_RTY_COARSE ? 2u
                                                                   : 0u;
        if (axis && shape(ctx, index, opcode, 2, 1, -1) && values(ctx, index, 1, input) &&
            hlsl_scalar_equal(output, input)) {
            axes |= axis;
        }
    }
    const USILInstruction *clamp = ctx->program->instructions + blend + 2;
    if (axes != 3 || ctx->cfg.instruction_block[blend + 1] != block ||
        ctx->cfg.instruction_block[blend + 2] != block || clamp->opcode != USIL_OP_MUL ||
        clamp->operand_count != 3 || !clamp->saturate || clamp->precise_mask ||
        clamp->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[blend + 2] ||
        clamp->operands[0].type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, clamp->operands) ||
        get_mask_component_count(clamp->operands[0].destination_mask) != 1) {
        return false;
    }
    for (int operand = 0; operand < 3; ++operand) {
        if (!hlsl_scalar_modifier(clamp->operands + operand, 0)) {
            return false;
        }
    }
    HLSLScalarValue first[PRODUCT_COMPONENTS];
    HLSLScalarValue second[PRODUCT_COMPONENTS];
    return values(ctx, blend + 2, 1, first) && values(ctx, blend + 2, 2, second) &&
           ((hlsl_scalar_equal(first, numerator) && hlsl_scalar_equal(second, reciprocal)) ||
               (hlsl_scalar_equal(second, numerator) && hlsl_scalar_equal(first, reciprocal)));
}

bool hlsl_product_order_preserves_shared(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index >= ctx->program->instruction_count || !ctx->use_def.definition_use_counts) {
        return false;
    }
    const USILInstruction *product = ctx->program->instructions + index;
    const int width = get_mask_component_count(product->operands[0].destination_mask);
    if ((width != 1 && width != 3) || !shape(ctx, index, USIL_OP_MUL, 3, width, -1) ||
        product->operands[1].type != OPERAND_TYPE_TEMP ||
        product->operands[2].type != OPERAND_TYPE_TEMP) {
        return false;
    }
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, left) || !values(ctx, index, 2, right)) {
        return false;
    }
    unsigned next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(product->operands[0].destination_mask & (16 << lane))) {
            continue;
        }
        if (!ctx->use_def.definition_use_counts[(size_t)index * 4u + (unsigned)lane] ||
            !hlsl_scalar_equal(right, right + next) || left[next].variable < 0 ||
            right[next].variable < 0 || ctx->ssa.ssa_var_defs[left[next].variable] < 0 ||
            ctx->ssa.ssa_var_defs[right[next].variable] < 0 ||
            (width == 3 && left[next].component != (int)next)) {
            return false;
        }
        ++next;
    }
    const int block = ctx->cfg.instruction_block[index];
    if (block < 0) {
        return false;
    }
    const int remaining = ctx->program->instruction_count - index - 1;
    const int last = index + (remaining < PRODUCT_SEARCH_LIMIT ? remaining : PRODUCT_SEARCH_LIMIT);
    for (int later = index + 1; later <= last; ++later) {
        if (!shape(ctx, later, USIL_OP_MAD, 4, width, 3) ||
            !hlsl_cfg_dominates(&ctx->cfg, block, ctx->cfg.instruction_block[later])) {
            continue;
        }
        HLSLScalarValue first[PRODUCT_COMPONENTS];
        HLSLScalarValue second[PRODUCT_COMPONENTS];
        if (values(ctx, later, 1, first) && values(ctx, later, 2, second) &&
            equal(left, first, width) && equal(right, second, width) &&
            (width == 1 ? alpha_test(ctx, later) || derivative_interval(ctx, index, later)
                        : terminal_blend(ctx, later))) {
            return true;
        }
    }
    return false;
}

static bool explicit_packed_difference(HLSLEmitterContext *ctx, int index) {
    const USILInstruction *code = ctx->program->instructions + index;
    if (code[0].operands[0].destination_mask != 112) {
        return false;
    }
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue added[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, left) || !values(ctx, index, 2, right) ||
        !values(ctx, index, 3, base) || !destinations(ctx, index, difference) ||
        !values(ctx, index + 1, 1, weight) || !values(ctx, index + 1, 2, input) ||
        !equal(difference, input, 3) || !values(ctx, index + 1, 3, added) ||
        !hlsl_scalar_equal(weight, weight + 1) || !hlsl_scalar_equal(weight, weight + 2)) {
        return false;
    }
    const bool scalar_right =
        hlsl_scalar_equal(right, right + 1) && hlsl_scalar_equal(right, right + 2);
    const HLSLScalarValue *sources[] = {left, right, base, weight, added};
    for (int source = 0; source < 5; ++source) {
        for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
            const HLSLScalarValue *value = sources[source] + lane;
            if (value->operand.type != OPERAND_TYPE_TEMP || value->variable < 0 ||
                ctx->ssa.ssa_var_defs[value->variable] == HLSL_DEFINITION_UNKNOWN) {
                return false;
            }
        }
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (left[lane].component != lane + 1 ||
            base[lane].operand.register_index != code[0].operands[0].register_index ||
            (scalar_right ? base[lane].component != lane
                          : !hlsl_scalar_equal(base + lane, right + lane) ||
                                weight[lane].component != 0 ||
                                weight[lane].operand.register_index !=
                                    left[lane].operand.register_index ||
                                (lane && right[lane].component <= right[lane - 1].component))) {
            return false;
        }
    }
    if (scalar_right) {
        return true;
    }
    if (index < 1 || right[0].component != 0 || right[2].component != 3 ||
        code[1].operands[0].destination_mask != 112 ||
        code[1].operands[0].register_index != code[0].operands[0].register_index ||
        ctx->cfg.instruction_block[index - 1] != ctx->cfg.instruction_block[index] ||
        !shape(ctx, index - 1, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    HLSLScalarValue first[PRODUCT_COMPONENTS];
    HLSLScalarValue second[PRODUCT_COMPONENTS];
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    return values(ctx, index - 1, 1, first) && values(ctx, index - 1, 2, second) &&
           destinations(ctx, index - 1, product) && equal(first, right, 3) &&
           equal(second, left, 3) && equal(product, added, 3);
}

bool hlsl_product_order_explicit_blend(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index > ctx->program->instruction_count - 2 || !shape(ctx, index, USIL_OP_MAD, 4, 3, 1) ||
        !shape(ctx, index + 1, USIL_OP_MAD, 4, 3, -1) || ctx->cfg.instruction_block[index] < 0 ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index + 1]) {
        return false;
    }
    if (explicit_packed_difference(ctx, index)) {
        return true;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int color = code[0].operands[0].register_index;
    if (color != code[1].operands[0].register_index ||
        code[0].operands[0].destination_mask != 112 ||
        code[1].operands[0].destination_mask != 112) {
        return false;
    }
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, left) || !values(ctx, index, 2, right) ||
        !values(ctx, index, 3, base) || !destinations(ctx, index, difference) ||
        !values(ctx, index + 1, 1, weight) || !values(ctx, index + 1, 2, input) ||
        !values(ctx, index + 1, 3, product) || !equal(difference, input, 3) ||
        product[0].variable < 0) {
        return false;
    }
    const int producer = ctx->ssa.ssa_var_defs[product[0].variable];
    if (producer < 0 || producer >= index || !shape(ctx, producer, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    HLSLScalarValue first[PRODUCT_COMPONENTS];
    HLSLScalarValue second[PRODUCT_COMPONENTS];
    HLSLScalarValue output[PRODUCT_COMPONENTS];
    if (!values(ctx, producer, 1, first) || !values(ctx, producer, 2, second) ||
        !destinations(ctx, producer, output) || !equal(left, first, 3) ||
        !equal(right, second, 3) || !equal(product, output, 3)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        if (left[lane].operand.type != OPERAND_TYPE_TEMP ||
            right[lane].operand.type != OPERAND_TYPE_TEMP ||
            base[lane].operand.type != OPERAND_TYPE_TEMP ||
            weight[lane].operand.type != OPERAND_TYPE_TEMP ||
            (base[lane].operand.register_index != color &&
                left[lane].operand.register_index != color) ||
            base[lane].component != lane ||
            weight[lane].operand.register_index != base[lane].operand.register_index ||
            weight[lane].component != 3 || !hlsl_scalar_equal(weight, weight + lane) ||
            !hlsl_scalar_equal(right, right + lane)) {
            return false;
        }
    }
    return true;
}

static bool vector_product(HLSLEmitterContext *ctx,
    int index,
    HLSLScalarValue left[PRODUCT_COMPONENTS],
    HLSLScalarValue right[PRODUCT_COMPONENTS],
    HLSLScalarValue output[PRODUCT_COMPONENTS]) {
    if (!shape(ctx, index, USIL_OP_MUL, 3, 3, -1) || !values(ctx, index, 1, left) ||
        !values(ctx, index, 2, right) || !destinations(ctx, index, output)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (left[lane].operand.type != OPERAND_TYPE_TEMP ||
            right[lane].operand.type != OPERAND_TYPE_TEMP || left[lane].variable < 0 ||
            right[lane].variable < 0 || left[lane].component != lane ||
            right[lane].component != lane || ctx->ssa.ssa_var_defs[left[lane].variable] < 0 ||
            ctx->ssa.ssa_var_defs[right[lane].variable] < 0) {
            return false;
        }
    }
    return true;
}

static bool clamp_blends(HLSLEmitterContext *ctx,
    int minimum,
    int last,
    const HLSLScalarValue left[PRODUCT_COMPONENTS],
    const HLSLScalarValue right[PRODUCT_COMPONENTS]) {
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    if (!destinations(ctx, minimum, base)) {
        return false;
    }
    int cursor = minimum + 1;
    const int block = ctx->cfg.instruction_block[minimum];
    for (unsigned phase = 0; phase < 4; ++phase) {
        const bool subtract = (phase & 1u) == 0;
        bool found = false;
        for (; cursor <= last; ++cursor) {
            if (ctx->cfg.instruction_block[cursor] != block) {
                return false;
            }
            if (!shape(ctx, cursor, USIL_OP_MAD, 4, 3, subtract ? 3 : -1)) {
                continue;
            }
            HLSLScalarValue first[PRODUCT_COMPONENTS];
            HLSLScalarValue second[PRODUCT_COMPONENTS];
            HLSLScalarValue added[PRODUCT_COMPONENTS];
            if (!values(ctx, cursor, 1, first) || !values(ctx, cursor, 2, second) ||
                !values(ctx, cursor, 3, added) || !equal(added, base, 3) ||
                (subtract ? !equal(first, right, 3) || !equal(second, left, 3)
                          : !equal(second, difference, 3)) ||
                (phase == 3 && (!hlsl_scalar_equal(first, first + 1) ||
                                   !hlsl_scalar_equal(first, first + 2)))) {
                continue;
            }
            if (!destinations(ctx, cursor, subtract ? difference : base)) {
                return false;
            }
            ++cursor;
            found = true;
            break;
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

static bool clamped_product(HLSLEmitterContext *ctx, int product, int *minimum) {
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    HLSLScalarValue output[PRODUCT_COMPONENTS];
    if (!vector_product(ctx, product, left, right, output)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[product];
    const int remaining = ctx->program->instruction_count - product - 1;
    const int last =
        product + (remaining < PRODUCT_SEARCH_LIMIT ? remaining : PRODUCT_SEARCH_LIMIT);
    for (int index = product + 1; index <= last; ++index) {
        if (block < 0 || ctx->cfg.instruction_block[index] != block) {
            return false;
        }
        if (!shape(ctx, index, USIL_OP_MIN, 3, 3, -1)) {
            continue;
        }
        HLSLScalarValue first[PRODUCT_COMPONENTS];
        HLSLScalarValue second[PRODUCT_COMPONENTS];
        if (!values(ctx, index, 1, first) || !values(ctx, index, 2, second)) {
            continue;
        }
        const HLSLScalarValue *other = equal(first, output, 3)    ? second
                                       : equal(second, output, 3) ? first
                                                                  : NULL;
        if (!other || other[0].variable < 0) {
            continue;
        }
        const int producer = ctx->ssa.ssa_var_defs[other[0].variable];
        HLSLScalarValue other_left[PRODUCT_COMPONENTS];
        HLSLScalarValue other_right[PRODUCT_COMPONENTS];
        HLSLScalarValue other_output[PRODUCT_COMPONENTS];
        if (producer < 0 || producer == product || producer >= index ||
            ctx->cfg.instruction_block[producer] != block ||
            !vector_product(ctx, producer, other_left, other_right, other_output) ||
            !equal(other, other_output, 3) ||
            (!equal(left, other_left, 3) && !equal(left, other_right, 3))) {
            continue;
        }
        if (!clamp_blends(ctx, index, last, left, right)) {
            return false;
        }
        *minimum = index;
        return true;
    }
    return false;
}

bool hlsl_product_order_reverses_clamp(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index >= ctx->program->instruction_count) {
        return false;
    }
    const USILInstruction *instruction = ctx->program->instructions + index;
    int minimum = -1;
    if (instruction->opcode == USIL_OP_MUL) {
        return clamped_product(ctx, index, &minimum);
    }
    if (!shape(ctx, index, USIL_OP_MIN, 3, 3, -1)) {
        return false;
    }
    for (int operand = 1; operand <= 2; ++operand) {
        HLSLScalarValue source[PRODUCT_COMPONENTS];
        if (values(ctx, index, operand, source) && source[0].variable >= 0) {
            const int product = ctx->ssa.ssa_var_defs[source[0].variable];
            if (product >= 0 && product < index && clamped_product(ctx, product, &minimum) &&
                minimum == index) {
                return true;
            }
        }
    }
    return false;
}

bool hlsl_product_order_reverses_half_clamp(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 2 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MAX, 3, 3, -1)) {
        return false;
    }
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue other[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, input) || !values(ctx, index, 2, other) || input[0].variable < 0) {
        return false;
    }
    const int blend = ctx->ssa.ssa_var_defs[input[0].variable];
    if (blend < 0 || blend >= index || index - blend > HALF_CLAMP_SEARCH_LIMIT ||
        !shape(ctx, blend, USIL_OP_MAD, 4, 3, -1)) {
        return false;
    }
    HLSLScalarValue output[PRODUCT_COMPONENTS];
    HLSLScalarValue multiplied[PRODUCT_COMPONENTS];
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    if (!destinations(ctx, blend, output) || !equal(input, output, 3) ||
        !values(ctx, blend, 1, multiplied) || !values(ctx, blend, 3, base) ||
        multiplied[0].variable < 0) {
        return false;
    }
    const int product = ctx->ssa.ssa_var_defs[multiplied[0].variable];
    const int block = ctx->cfg.instruction_block[index];
    if (product < 0 || product >= blend || index - product > HALF_CLAMP_SEARCH_LIMIT || block < 0 ||
        ctx->cfg.instruction_block[product] != block ||
        ctx->cfg.instruction_block[blend] != block || !shape(ctx, product, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
    const DXBCOperand *blend_destination = &ctx->program->instructions[blend].operands[0];
    const DXBCOperand *half = &ctx->program->instructions[blend].operands[2];
    if (destination->register_index != blend_destination->register_index ||
        destination->destination_mask != blend_destination->destination_mask ||
        half->type != OPERAND_TYPE_IMMEDIATE32 || half->register_index_dim ||
        half->imm_value_count != 4 || half->immediate_word_count != 4) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t bits =
            destination->destination_mask & (16 << lane) ? UINT32_C(0xbf000000) : 0;
        if (half->imm_values[lane] != bits || half->immediate_words[lane] != bits ||
            usil_operand_source_component(half, lane) != lane) {
            return false;
        }
    }
    HLSLScalarValue scale[PRODUCT_COMPONENTS];
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    if (!destinations(ctx, product, output) || !equal(multiplied, output, 3) ||
        !values(ctx, product, 1, scale) || !values(ctx, product, 2, color) ||
        !equal(color, base, 3)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (!hlsl_scalar_equal(scale, scale + lane) ||
            scale[lane].operand.type != OPERAND_TYPE_TEMP ||
            color[lane].operand.type != OPERAND_TYPE_TEMP || color[lane].component != lane ||
            other[lane].operand.type != OPERAND_TYPE_TEMP ||
            other[lane].operand.register_index == destination->register_index ||
            scale[lane].variable < 0 || color[lane].variable < 0 || other[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[scale[lane].variable] < 0 ||
            ctx->ssa.ssa_var_defs[color[lane].variable] < 0 ||
            ctx->ssa.ssa_var_defs[other[lane].variable] < 0) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_reverses_curve_clamp(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 3 ||
        index >= ctx->program->instruction_count || !shape(ctx, index - 3, USIL_OP_MAD, 4, 1, -1) ||
        !shape(ctx, index - 2, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, index - 1, USIL_OP_MAD, 4, 1, 1) || !shape(ctx, index, USIL_OP_MAX, 3, 1, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index - 3;
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 3; node <= index; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    if (!literal_bits(&code[0].operands[2], UINT32_C(0xc0000000)) ||
        !literal_bits(&code[0].operands[3], UINT32_C(0x40400000)) ||
        !literal_bits(&code[2].operands[3], UINT32_C(0x3f800000)) ||
        !literal_bits(&code[3].operands[2], 0) ||
        code[2].operands[0].register_index != code[3].operands[0].register_index ||
        code[2].operands[0].destination_mask != code[3].operands[0].destination_mask) {
        return false;
    }
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    HLSLScalarValue first[PRODUCT_COMPONENTS];
    HLSLScalarValue second[PRODUCT_COMPONENTS];
    HLSLScalarValue polynomial[PRODUCT_COMPONENTS];
    HLSLScalarValue square[PRODUCT_COMPONENTS];
    HLSLScalarValue inverse[PRODUCT_COMPONENTS];
    HLSLScalarValue source[PRODUCT_COMPONENTS];
    return values(ctx, index - 3, 1, weight) && weight[0].variable >= 0 &&
           ctx->ssa.ssa_var_defs[weight[0].variable] >= 0 && values(ctx, index - 2, 1, first) &&
           values(ctx, index - 2, 2, second) && hlsl_scalar_equal(first, weight) &&
           hlsl_scalar_equal(second, weight) && destinations(ctx, index - 3, polynomial) &&
           destinations(ctx, index - 2, square) && values(ctx, index - 1, 1, first) &&
           values(ctx, index - 1, 2, second) && hlsl_scalar_equal(first, polynomial) &&
           hlsl_scalar_equal(second, square) && destinations(ctx, index - 1, inverse) &&
           values(ctx, index, 1, source) && hlsl_scalar_equal(source, inverse);
}

bool hlsl_product_order_reverses_paired_response(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 3 ||
        index >= ctx->program->instruction_count || !shape(ctx, index - 3, USIL_OP_MAD, 4, 1, -1) ||
        !shape(ctx, index - 2, USIL_OP_MAD, 4, 1, -1) ||
        !shape(ctx, index - 1, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 1, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index - 3;
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 3; node <= index; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    if (code[0].operands[0].register_index == code[3].operands[0].register_index ||
        code[2].operands[0].destination_mask != code[3].operands[0].destination_mask) {
        return false;
    }
    HLSLScalarValue weights[2][PRODUCT_COMPONENTS];
    HLSLScalarValue bases[2][PRODUCT_COMPONENTS];
    HLSLScalarValue responses[2][PRODUCT_COMPONENTS];
    HLSLScalarValue curves[2][PRODUCT_COMPONENTS];
    HLSLScalarValue inputs[2][PRODUCT_COMPONENTS];
    HLSLScalarValue factors[2][PRODUCT_COMPONENTS];
    for (int pair = 0; pair < 2; ++pair) {
        if (!values(ctx, index - 3 + pair, 1, weights[pair]) ||
            !values(ctx, index - 3 + pair, 2, curves[pair]) ||
            !values(ctx, index - 3 + pair, 3, bases[pair]) ||
            !destinations(ctx, index - 3 + pair, responses[pair]) ||
            !values(ctx, index - 1 + pair, 1, inputs[pair]) ||
            !values(ctx, index - 1 + pair, 2, factors[pair])) {
            return false;
        }
        const HLSLScalarValue *incoming[] = {
            weights[pair], curves[pair], bases[pair], factors[pair]};
        for (unsigned value = 0; value < sizeof(incoming) / sizeof(*incoming); ++value) {
            const HLSLScalarValue *source = incoming[value];
            if (source->operand.type != OPERAND_TYPE_TEMP || source->variable < 0 ||
                ctx->ssa.ssa_var_defs[source->variable] < 0 ||
                ctx->ssa.ssa_var_defs[source->variable] >= index - 3) {
                return false;
            }
        }
    }
    if (curves[0][0].operand.register_index != responses[0][0].operand.register_index ||
        curves[0][0].component != responses[0][0].component ||
        bases[1][0].operand.register_index != responses[1][0].operand.register_index ||
        bases[1][0].component != responses[1][0].component ||
        code[3].operands[0].destination_mask != (16 << factors[1][0].component)) {
        return false;
    }
    return hlsl_scalar_equal(weights[0], weights[1]) && hlsl_scalar_equal(bases[0], bases[1]) &&
           hlsl_scalar_equal(factors[0], factors[1]) &&
           hlsl_scalar_equal(inputs[0], responses[1]) && hlsl_scalar_equal(inputs[1], responses[0]);
}

static bool squared_vector(
    HLSLEmitterContext *ctx, int index, const HLSLScalarValue vector[PRODUCT_COMPONENTS]) {
    if (!shape(ctx, index, USIL_OP_DP3, 3, 1, -1)) {
        return false;
    }
    for (int operand = 1; operand <= 2; ++operand) {
        for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
            HLSLScalarValue source;
            if (!hlsl_scalar_value(ctx, index, operand, lane, &source) ||
                !hlsl_scalar_equal(&source, vector + lane)) {
                return false;
            }
        }
    }
    return true;
}

static bool bounded_normal_sum(HLSLEmitterContext *ctx,
    int index,
    const HLSLScalarValue vector[PRODUCT_COMPONENTS],
    const HLSLScalarValue scale[PRODUCT_COMPONENTS]) {
    if (index > ctx->program->instruction_count - 5 || !shape(ctx, index, USIL_OP_MAD, 4, 3, -1) ||
        !shape(ctx, index + 2, USIL_OP_MAX, 3, 1, -1) ||
        !shape(ctx, index + 3, USIL_OP_RSQ, 2, 1, -1) ||
        !shape(ctx, index + 4, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index; node < index + 5; ++node) {
        if (ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    HLSLScalarValue first[PRODUCT_COMPONENTS];
    HLSLScalarValue second[PRODUCT_COMPONENTS];
    HLSLScalarValue sum[PRODUCT_COMPONENTS];
    HLSLScalarValue scalar[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, first) || !values(ctx, index, 2, second) ||
        !equal(first, vector, 3) || !equal(second, scale, 3) || !destinations(ctx, index, sum) ||
        !squared_vector(ctx, index + 1, sum) || !destinations(ctx, index + 1, scalar) ||
        !values(ctx, index + 2, 1, input) || !equal(input, scalar, 1) ||
        !literal_bits(&ctx->program->instructions[index + 2].operands[2], UINT32_C(0x3a83126f)) ||
        !destinations(ctx, index + 2, scalar) || !values(ctx, index + 3, 1, input) ||
        !equal(input, scalar, 1) || !destinations(ctx, index + 3, scalar) ||
        !values(ctx, index + 4, 1, first) || !values(ctx, index + 4, 2, second)) {
        return false;
    }
    const HLSLScalarValue *factor = equal(second, sum, 3)  ? first
                                    : equal(first, sum, 3) ? second
                                                           : NULL;
    if (!factor) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (!hlsl_scalar_equal(factor + lane, scalar)) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_preserves_normal_sum(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 2 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MUL, 3, 3, -1) ||
        !ctx->use_def.definition_use_counts) {
        return false;
    }
    HLSLScalarValue vector[PRODUCT_COMPONENTS];
    HLSLScalarValue scale[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, vector) || !values(ctx, index, 2, scale)) {
        return false;
    }
    const int mask = ctx->program->instructions[index].operands[0].destination_mask;
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (vector[lane].operand.type != OPERAND_TYPE_TEMP || vector[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[vector[lane].variable] < 0 ||
            scale[lane].operand.type != OPERAND_TYPE_TEMP || scale[lane].variable < 0 ||
            !hlsl_scalar_equal(scale, scale + lane)) {
            return false;
        }
    }
    for (int lane = 0; lane < 4; ++lane) {
        if ((mask & (16 << lane)) &&
            !ctx->use_def.definition_use_counts[(size_t)index * 4u + (unsigned)lane]) {
            return false;
        }
    }
    const int reciprocal = ctx->ssa.ssa_var_defs[scale[0].variable];
    HLSLScalarValue length[PRODUCT_COMPONENTS];
    if (reciprocal < 1 || reciprocal >= index || !shape(ctx, reciprocal, USIL_OP_RSQ, 2, 1, -1) ||
        !values(ctx, reciprocal, 1, length) || length[0].variable < 0) {
        return false;
    }
    const int dot = ctx->ssa.ssa_var_defs[length[0].variable];
    const int block = ctx->cfg.instruction_block[index];
    if (dot < 0 || dot >= reciprocal || block < 0 || ctx->cfg.instruction_block[dot] != block ||
        ctx->cfg.instruction_block[reciprocal] != block || !squared_vector(ctx, dot, vector)) {
        return false;
    }
    const int remaining = ctx->program->instruction_count - index - 1;
    const int last = index + (remaining < PRODUCT_SEARCH_LIMIT ? remaining : PRODUCT_SEARCH_LIMIT);
    for (int later = index + 1; later <= last; ++later) {
        if (ctx->cfg.instruction_block[later] != block) {
            return false;
        }
        if (bounded_normal_sum(ctx, later, vector, scale)) {
            return true;
        }
    }
    return false;
}

bool hlsl_product_order_reverses_response_clamp(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 9 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MAX, 3, 3, -1) ||
        !literal_bits(&ctx->program->instructions[index].operands[2], 0) ||
        ctx->program->instructions[index].operands[0].destination_mask != 112) {
        return false;
    }
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, input)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        const int product = index - 7 + 3 * lane;
        if (block < 0 || ctx->cfg.instruction_block[product - 2] != block ||
            ctx->cfg.instruction_block[product - 1] != block ||
            ctx->cfg.instruction_block[product] != block ||
            !shape(ctx, product - 2, USIL_OP_EXP, 2, 1, 1) ||
            !shape(ctx, product - 1, USIL_OP_MAD, 4, 1, -1) ||
            !shape(ctx, product, USIL_OP_MUL, 3, 1, -1)) {
            return false;
        }
        HLSLScalarValue exponential[PRODUCT_COMPONENTS];
        HLSLScalarValue response[PRODUCT_COMPONENTS];
        HLSLScalarValue output[PRODUCT_COMPONENTS];
        HLSLScalarValue source[PRODUCT_COMPONENTS];
        if (!destinations(ctx, product - 2, exponential) || !values(ctx, product - 1, 2, source) ||
            !hlsl_scalar_equal(source, exponential) || !destinations(ctx, product - 1, response) ||
            !values(ctx, product, 1, source) || !hlsl_scalar_equal(source, response) ||
            !destinations(ctx, product, output) || !hlsl_scalar_equal(output, input + lane) ||
            !values(ctx, product, 2, source) || source[0].operand.type != OPERAND_TYPE_TEMP ||
            source[0].component != lane ||
            source[0].operand.register_index !=
                ctx->program->instructions[index].operands[0].register_index ||
            source[0].variable < 0 || ctx->ssa.ssa_var_defs[source[0].variable] < 0 ||
            ctx->ssa.ssa_var_defs[source[0].variable] >= index - 9) {
            return false;
        }
    }
    return true;
}

static bool color_carrier_pair(HLSLEmitterContext *ctx, int first) {
    if (first < 1 || first > ctx->program->instruction_count - 2 ||
        !shape(ctx, first - 1, USIL_OP_MOV, 2, 3, -1) ||
        !shape(ctx, first, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, first + 1, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + first;
    const int block = ctx->cfg.instruction_block[first];
    const DXBCOperand *constant = code[-1].operands + 1;
    const int carrier_register = code[-1].operands[0].register_index;
    if (block < 0 || ctx->cfg.instruction_block[first - 1] != block ||
        ctx->cfg.instruction_block[first + 1] != block ||
        (!is_mask_non_contiguous(code[0].operands[0].destination_mask) &&
            !(code[0].operands[0].destination_mask == 112 &&
                code[-1].operands[0].destination_mask == 224)) ||
        code[0].operands[0].register_index != code[1].operands[0].register_index ||
        code[0].operands[0].destination_mask != code[1].operands[0].destination_mask ||
        constant->type != OPERAND_TYPE_IMMEDIATE32 || constant->register_index_dim ||
        constant->imm_value_count != 4 || constant->immediate_word_count != 4) {
        return false;
    }
    for (int word = 0; word < 4; ++word) {
        if (constant->imm_values[word] != constant->immediate_words[word] ||
            usil_operand_source_component(constant, word) != word) {
            return false;
        }
    }
    HLSLScalarValue root = {0};
    HLSLScalarValue previous[PRODUCT_COMPONENTS];
    unsigned literal_lanes = 0;
    unsigned root_uses = 0;
    for (int step = 0; step < 2; ++step) {
        HLSLScalarValue factor[PRODUCT_COMPONENTS];
        HLSLScalarValue color[PRODUCT_COMPONENTS];
        if (!values(ctx, first + step, 1, factor) || !values(ctx, first + step, 2, color) ||
            (step && !equal(color, previous, PRODUCT_COMPONENTS))) {
            return false;
        }
        unsigned lane = 0;
        for (int component = 0; component < 4; ++component) {
            if (!(code[step].operands[0].destination_mask & (16 << component))) {
                continue;
            }
            if (color[lane].operand.type != OPERAND_TYPE_TEMP ||
                color[lane].operand.register_index != code[step].operands[0].register_index ||
                color[lane].component != component || color[lane].variable < 0 ||
                ctx->ssa.ssa_var_defs[color[lane].variable] < 0 ||
                factor[lane].operand.type != OPERAND_TYPE_TEMP ||
                factor[lane].operand.register_index != carrier_register ||
                factor[lane].variable < 0) {
                return false;
            }
            const int definition = ctx->ssa.ssa_var_defs[factor[lane].variable];
            if (definition == first - 1) {
                const unsigned bit = 1u << factor[lane].component;
                if (literal_lanes & bit) {
                    return false;
                }
                literal_lanes |= bit;
            } else {
                if (definition < 0 || definition >= first - 1 ||
                    (root_uses && !hlsl_scalar_equal(&root, factor + lane))) {
                    return false;
                }
                root = factor[lane];
                ++root_uses;
            }
            ++lane;
        }
        if (!destinations(ctx, first + step, previous)) {
            return false;
        }
    }
    return root_uses == 3 &&
           literal_lanes == usil_operand_destination_lane_mask(&code[-1].operands[0]);
}

static bool contiguous_color_carrier(HLSLEmitterContext *ctx, int index) {
    if (index < 1 || !shape(ctx, index - 1, USIL_OP_MOV, 2, 3, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 3, -1) || ctx->cfg.instruction_block[index] < 0 ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index - 1]) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *literal = code[-1].operands + 1;
    if (code[-1].operands[0].destination_mask != 224 ||
        (code[0].operands[0].destination_mask != 112 &&
            code[0].operands[0].destination_mask != 224) ||
        literal->type != OPERAND_TYPE_IMMEDIATE32 || literal->register_index_dim ||
        literal->imm_value_count != 4 || literal->immediate_word_count != 4 ||
        literal->imm_values[0] || literal->imm_values[1] != UINT32_C(0x3f800000)) {
        return false;
    }
    for (int word = 0; word < 4; ++word) {
        if (literal->imm_values[word] != literal->immediate_words[word] ||
            usil_operand_source_component(literal, word) != word) {
            return false;
        }
    }
    HLSLScalarValue factor[PRODUCT_COMPONENTS];
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, factor) || !values(ctx, index, 2, color) || factor[0].variable < 0 ||
        factor[0].component != 1 || ctx->ssa.ssa_var_defs[factor[0].variable] != index - 1 ||
        factor[1].variable < 0 || factor[1].component != 0 ||
        ctx->ssa.ssa_var_defs[factor[1].variable] < 0 ||
        ctx->ssa.ssa_var_defs[factor[1].variable] >= index - 1 ||
        !hlsl_scalar_equal(factor + 1, factor + 2)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (factor[lane].operand.register_index != code[-1].operands[0].register_index ||
            color[lane].operand.type != OPERAND_TYPE_TEMP ||
            color[lane].component != lane + (code[0].operands[0].destination_mask == 224 ? 1 : 0) ||
            color[lane].operand.register_index != code[0].operands[0].register_index ||
            color[lane].variable < 0 || ctx->ssa.ssa_var_defs[color[lane].variable] < 0) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_reverses_color_carrier(HLSLEmitterContext *ctx, int index) {
    return hlsl_scalar_graph_supported(ctx) && index >= 0 &&
           index < ctx->program->instruction_count &&
           (color_carrier_pair(ctx, index) || color_carrier_pair(ctx, index - 1) ||
               contiguous_color_carrier(ctx, index));
}

bool hlsl_product_order_reverses_packed_sample(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 2 ||
        index >= ctx->program->instruction_count - 1 ||
        !shape(ctx, index - 2, USIL_OP_SAMPLE_L, 5, 3, -1) ||
        !shape(ctx, index - 1, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int block = ctx->cfg.instruction_block[index];
    const USILInstruction *end = code + 1;
    if (block < 0 || ctx->cfg.instruction_block[index - 2] != block ||
        ctx->cfg.instruction_block[index - 1] != block || end->opcode != USIL_OP_ENDIF ||
        end->operand_count || end->precise_mask || end->saturate ||
        end->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index + 1] ||
        code[0].operands[0].destination_mask != 112 ||
        code[0].operands[0].register_index == code[-1].operands[0].register_index ||
        !buffer_scalar(ctx, &code[-1].operands[2])) {
        return false;
    }
    HLSLScalarValue sampled[PRODUCT_COMPONENTS];
    HLSLScalarValue scaled[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index - 2, sampled) || !values(ctx, index - 1, 1, input) ||
        !equal(sampled, input, 3) || !destinations(ctx, index - 1, scaled) ||
        !values(ctx, index, 2, input) || !equal(scaled, input, 3) ||
        !values(ctx, index, 1, color)) {
        return false;
    }
    unsigned color_mask = 0;
    int previous = -1;
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (color[lane].operand.type != OPERAND_TYPE_TEMP || color[lane].component <= previous ||
            color[lane].variable < 0 || ctx->ssa.ssa_var_defs[color[lane].variable] < 0 ||
            ctx->ssa.ssa_var_defs[color[lane].variable] >= index - 2) {
            return false;
        }
        previous = color[lane].component;
        color_mask |= 16u << (unsigned)color[lane].component;
    }
    return is_mask_non_contiguous(code[-1].operands[0].destination_mask)
               ? color_mask == 112
               : code[-1].operands[0].destination_mask == 112 &&
                     is_mask_non_contiguous((int)color_mask);
}

static bool merged_unit_scalar(HLSLEmitterContext *ctx, int index, const HLSLScalarValue *value) {
    if (!ctx->ssa.block_phis || value->variable < 0 ||
        ctx->ssa.ssa_var_defs[value->variable] != HLSL_DEFINITION_AMBIGUOUS ||
        ctx->cfg.block_count > 4096) {
        return false;
    }
    int examined = 0;
    for (int block = 0; block < ctx->cfg.block_count; ++block) {
        const HLSLBlockPhis *phis = ctx->ssa.block_phis + block;
        if (phis->phi_count < 0 || phis->phi_count > PRODUCT_SEARCH_LIMIT - examined) {
            return false;
        }
        examined += phis->phi_count;
        for (int entry = 0; entry < phis->phi_count; ++entry) {
            const HLSLPhiNode *phi = phis->phis + entry;
            if (phi->ssa_var != value->variable ||
                phi->register_index != value->operand.register_index ||
                phi->component != value->component) {
                continue;
            }
            const int predecessors = ctx->cfg.blocks[block].predecessor_count;
            if (!phi->incoming_vars || predecessors != 2 ||
                !hlsl_cfg_dominates(&ctx->cfg, block, ctx->cfg.instruction_block[index])) {
                return false;
            }
            bool unit = false;
            for (int edge = 0; edge < predecessors; ++edge) {
                const int variable = phi->incoming_vars[edge];
                if (variable < 0 || variable >= ctx->ssa.ssa_var_count) {
                    return false;
                }
                const int definition = ctx->ssa.ssa_var_defs[variable];
                if (definition < 0 || definition >= index) {
                    return false;
                }
                unit |= shape(ctx, definition, USIL_OP_MOV, 2, 1, -1) &&
                        literal_bits(&ctx->program->instructions[definition].operands[1],
                            UINT32_C(0x3f800000));
            }
            return unit;
        }
    }
    return false;
}

static bool sampled_scalar(HLSLEmitterContext *ctx, int index, const HLSLScalarValue *value) {
    if (value->variable < 0) {
        return false;
    }
    const int product = ctx->ssa.ssa_var_defs[value->variable];
    if (product < 0 || product >= index || index - product > PRODUCT_SEARCH_LIMIT) {
        return false;
    }
    if (shape(ctx, product, USIL_OP_SAMPLE, 4, 1, -1)) {
        return hlsl_cfg_dominates(
            &ctx->cfg, ctx->cfg.instruction_block[product], ctx->cfg.instruction_block[index]);
    }
    if (product < 1 || !shape(ctx, product, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, product - 1, USIL_OP_SAMPLE, 4, 1, -1) ||
        ctx->cfg.instruction_block[product] != ctx->cfg.instruction_block[product - 1]) {
        return false;
    }
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue sample[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    if (!values(ctx, product, 1, base) || !values(ctx, product, 2, input) ||
        !destinations(ctx, product - 1, sample) ||
        !hlsl_cfg_dominates(
            &ctx->cfg, ctx->cfg.instruction_block[product], ctx->cfg.instruction_block[index])) {
        return false;
    }
    const HLSLScalarValue *other = hlsl_scalar_equal(input, sample)  ? base
                                   : hlsl_scalar_equal(base, sample) ? input
                                                                     : NULL;
    return other && other->operand.type == OPERAND_TYPE_TEMP && other->variable >= 0 &&
           ctx->ssa.ssa_var_defs[other->variable] >= 0 &&
           ((other->operand.register_index == value->operand.register_index &&
                other->component == value->component) ||
               (sample[0].operand.register_index == value->operand.register_index &&
                   sample[0].component == value->component));
}

bool hlsl_product_order_reverses_merged_minimum(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MIN, 3, 1, -1) ||
        ctx->cfg.instruction_block[index] < 0) {
        return false;
    }
    HLSLScalarValue merged[PRODUCT_COMPONENTS];
    HLSLScalarValue clamped[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, merged) || !values(ctx, index, 2, clamped) ||
        merged[0].operand.type != OPERAND_TYPE_TEMP ||
        clamped[0].operand.type != OPERAND_TYPE_TEMP || clamped[0].variable < 0) {
        return false;
    }
    const DXBCOperand *destination = ctx->program->instructions[index].operands;
    const bool packed = merged[0].operand.register_index == clamped[0].operand.register_index &&
                        merged[0].component != clamped[0].component;
    const bool in_place = destination->register_index == clamped[0].operand.register_index &&
                          destination->destination_mask == (16 << clamped[0].component);
    if (!packed && !in_place) {
        return false;
    }
    if (!merged_unit_scalar(ctx, index, merged) && !sampled_scalar(ctx, index, merged)) {
        return false;
    }
    const int definition = ctx->ssa.ssa_var_defs[clamped[0].variable];
    if (definition < 0 || definition >= index || index - definition > PRODUCT_SEARCH_LIMIT ||
        ctx->skip_instruction[definition]) {
        return false;
    }
    const USILInstruction *clamp = ctx->program->instructions + definition;
    if (shape_with_saturation(ctx, definition, USIL_OP_DP3, 3, 1, -1, true)) {
        return true;
    }
    if (clamp->opcode != USIL_OP_MOV || clamp->operand_count != 2 || !clamp->saturate ||
        clamp->precise_mask || clamp->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !hlsl_scalar_modifier(clamp->operands, 0) ||
        !hlsl_scalar_modifier(clamp->operands + 1, 0)) {
        return false;
    }
    HLSLScalarValue dot;
    if (!hlsl_scalar_value(ctx, definition, 1, clamped[0].component, &dot) || dot.variable < 0) {
        return false;
    }
    const int product = ctx->ssa.ssa_var_defs[dot.variable];
    return product >= 0 && product < definition && shape(ctx, product, USIL_OP_DP3, 3, 1, -1);
}

static bool fences_terminal_scale(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index > ctx->program->instruction_count - 4 || !shape(ctx, index, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, index + 1, USIL_OP_MAX, 3, 3, -1) ||
        !shape(ctx, index + 2, USIL_OP_MAD, 4, 3, -1) ||
        !shape(ctx, index + 3, USIL_OP_MAD, 4, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *literal = code[0].operands + 2;
    const int block = ctx->cfg.instruction_block[index];
    if (code[0].operands[0].destination_mask != 112 ||
        code[0].operands[1].type != OPERAND_TYPE_TEMP ||
        code[0].operands[0].register_index != code[0].operands[1].register_index ||
        !literal->imm_values[0] || literal->imm_values[0] >= UINT32_C(0x3f800000) ||
        !vector_literal_bits(literal, 112, literal->imm_values[0]) ||
        !literal_bits(code[1].operands + 2, 0)) {
        return false;
    }
    for (int offset = 0; offset < 4; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
    }
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    HLSLScalarValue clamped[PRODUCT_COMPONENTS];
    HLSLScalarValue accumulated[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, color) || !destinations(ctx, index, product) ||
        !destinations(ctx, index + 1, clamped) || !values(ctx, index + 2, 3, input) ||
        !equal(clamped, input, 3) || !destinations(ctx, index + 2, accumulated) ||
        !values(ctx, index + 3, 1, input) || !equal(product, input, 3) ||
        !values(ctx, index + 3, 3, input) || !equal(accumulated, input, 3)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (color[lane].component != lane + 1 || color[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[color[lane].variable] == HLSL_DEFINITION_UNKNOWN) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_fences_retained_scale(HLSLEmitterContext *ctx, int index) {
    if (fences_terminal_scale(ctx, index)) {
        return true;
    }
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 1 ||
        index > ctx->program->instruction_count - 5 ||
        !shape(ctx, index - 1, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, index + 1, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, index + 2, USIL_OP_MAX, 3, 3, -1) ||
        !shape(ctx, index + 3, USIL_OP_MAD, 4, 3, -1) ||
        (!shape(ctx, index + 4, USIL_OP_MAD, 4, 3, -1) &&
            !shape(ctx, index + 4, USIL_OP_MUL, 3, 3, -1))) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 1; node < index + 5; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *literal = code[0].operands + 2;
    if (code[0].operands[0].destination_mask != 112 || literal->type != OPERAND_TYPE_IMMEDIATE32 ||
        literal->register_index_dim || literal->imm_value_count != 4 ||
        literal->immediate_word_count != 4 || !literal->imm_values[0] ||
        literal->imm_values[0] >= UINT32_C(0x3f800000) || literal->imm_values[3] ||
        !literal_bits(&code[2].operands[2], 0)) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (literal->imm_values[lane] != literal->immediate_words[lane] ||
            (lane < 3 && literal->imm_values[lane] != literal->imm_values[0]) ||
            usil_operand_source_component(literal, lane) != lane) {
            return false;
        }
    }
    HLSLScalarValue prior[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue scaled[PRODUCT_COMPONENTS];
    HLSLScalarValue other[PRODUCT_COMPONENTS];
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue first_blend[PRODUCT_COMPONENTS];
    HLSLScalarValue factor[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index - 1, prior) || !values(ctx, index, 1, input) ||
        !equal(prior, input, 3) || !destinations(ctx, index, scaled) ||
        !destinations(ctx, index + 1, other) || !destinations(ctx, index + 2, base) ||
        !values(ctx, index + 3, 1, input) || !equal(scaled, input, 3) ||
        !values(ctx, index + 3, 2, factor) || !values(ctx, index + 3, 3, input) ||
        !equal(base, input, 3) || !destinations(ctx, index + 3, first_blend) ||
        !values(ctx, index + 4, 1, input) || !equal(other, input, 3)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (scaled[lane].operand.register_index != prior[lane].operand.register_index ||
            scaled[lane].component != lane || prior[lane].component != lane ||
            factor[lane].operand.type != OPERAND_TYPE_TEMP || factor[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[factor[lane].variable] == HLSL_DEFINITION_UNKNOWN ||
            !hlsl_scalar_equal(factor, factor + lane)) {
            return false;
        }
    }
    if (code[4].opcode == USIL_OP_MAD) {
        return values(ctx, index + 4, 3, input) && equal(first_blend, input, 3);
    }
    const DXBCOperand *other_scale = code[4].operands + 2;
    if (code[4].operands[0].destination_mask != 112 || !other_scale->imm_values[0] ||
        other_scale->imm_values[0] >= UINT32_C(0x3f800000) ||
        !vector_literal_bits(other_scale, 112, other_scale->imm_values[0]) ||
        !destinations(ctx, index + 4, other)) {
        return false;
    }
    const int remaining = ctx->program->instruction_count - index - 1;
    const int last = index + (remaining < 16 ? remaining : 16);
    for (int later = index + 5; later <= last; ++later) {
        if (ctx->cfg.instruction_block[later] != block) {
            return false;
        }
        HLSLScalarValue weight[PRODUCT_COMPONENTS];
        if (shape(ctx, later, USIL_OP_MAD, 4, 3, -1) && values(ctx, later, 1, weight) &&
            hlsl_scalar_equal(weight, weight + 1) && hlsl_scalar_equal(weight, weight + 2) &&
            values(ctx, later, 2, input) && equal(other, input, 3) &&
            values(ctx, later, 3, input) && equal(first_blend, input, 3)) {
            return true;
        }
    }
    return false;
}

static bool buffer_component(
    HLSLEmitterContext *ctx, const DXBCOperand *operand, int lane, int *component) {
    const int source = usil_operand_source_component(operand, lane);
    if (source < 0 || source > 3) {
        return false;
    }
    DXBCOperand scalar = *operand;
    scalar.has_neg = false;
    scalar.extended_token_count = 0;
    scalar.extended_tokens = NULL;
    scalar.swizzle_mode = 2;
    for (int word = 0; word < 4; ++word) {
        scalar.swizzle[word] = (uint8_t)source;
    }
    if (!buffer_scalar_reference(ctx, &scalar, false)) {
        return false;
    }
    *component = source;
    return true;
}

static bool buffer_components(HLSLEmitterContext *ctx,
    const DXBCOperand *operand,
    int mask,
    int components[PRODUCT_COMPONENTS]) {
    if (operand->type != OPERAND_TYPE_CONSTANT_BUFFER || (mask & ~240)) {
        return false;
    }
    int next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(mask & (16 << lane))) {
            continue;
        }
        if (next >= PRODUCT_COMPONENTS ||
            !buffer_component(ctx, operand, lane, components + next)) {
            return false;
        }
        ++next;
    }
    return next == PRODUCT_COMPONENTS;
}

static bool same_buffer_vector(HLSLEmitterContext *ctx,
    const DXBCOperand *negative,
    int negative_mask,
    const DXBCOperand *positive,
    int positive_mask) {
    if (negative->type != OPERAND_TYPE_CONSTANT_BUFFER ||
        positive->type != OPERAND_TYPE_CONSTANT_BUFFER ||
        negative->register_index != positive->register_index ||
        negative->rel_offset0 != positive->rel_offset0) {
        return false;
    }
    int components[2][PRODUCT_COMPONENTS];
    if (!buffer_components(ctx, negative, negative_mask, components[0]) ||
        !buffer_components(ctx, positive, positive_mask, components[1])) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (components[0][lane] != components[1][lane]) {
            return false;
        }
    }
    return true;
}

static bool buffer_blend_join(
    HLSLEmitterContext *ctx, int index, const HLSLScalarValue first_blend[PRODUCT_COMPONENTS]) {
    const bool separate_add = shape(ctx, index, USIL_OP_ADD, 3, 3, 2);
    if ((!separate_add && !shape(ctx, index, USIL_OP_MAD, 4, 3, 3)) ||
        !shape(ctx, index + 1, USIL_OP_MAD, 4, 3, -1) ||
        !shape(ctx, index + 2, USIL_OP_ADD, 3, 3, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    const USILInstruction *code = ctx->program->instructions + index;
    if (block < 0 || ctx->cfg.instruction_block[index + 1] != block ||
        ctx->cfg.instruction_block[index + 2] != block ||
        !same_buffer_vector(ctx,
            code[0].operands + (separate_add ? 2 : 3),
            code[0].operands[0].destination_mask,
            code[1].operands + 3,
            code[1].operands[0].destination_mask)) {
        return false;
    }
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    HLSLScalarValue blended[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue other[PRODUCT_COMPONENTS];
    return destinations(ctx, index, difference) && values(ctx, index + 1, 2, input) &&
           equal(difference, input, 3) && values(ctx, index + 1, 1, weight) &&
           hlsl_scalar_equal(weight, weight + 1) && hlsl_scalar_equal(weight, weight + 2) &&
           destinations(ctx, index + 1, blended) && values(ctx, index + 2, 1, input) &&
           values(ctx, index + 2, 2, other) &&
           ((equal(input, first_blend, 3) && equal(other, blended, 3)) ||
               (equal(other, first_blend, 3) && equal(input, blended, 3)));
}

bool hlsl_product_order_reverses_buffer_blend_product(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index > ctx->program->instruction_count - 6) {
        return false;
    }
    const int blend = clamped_blend_index(ctx, index);
    const int block = ctx->cfg.instruction_block[index];
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    HLSLScalarValue first_blend[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    if (blend < 0 || !destinations(ctx, index, product) || !destinations(ctx, blend, first_blend)) {
        return false;
    }
    const int remaining = ctx->program->instruction_count - index - 3;
    const int last = index + (remaining < 16 ? remaining : 16);
    for (int later = blend + 1; later <= last; ++later) {
        if (ctx->cfg.instruction_block[later] != block) {
            return false;
        }
        if (!buffer_blend_join(ctx, later, first_blend) || !values(ctx, later, 1, input) ||
            !equal(product, input, 3)) {
            continue;
        }
        const USILInstruction *code = ctx->program->instructions + later;
        const DXBCOperand *literal = code[0].operands + 2;
        if (literal->type != OPERAND_TYPE_IMMEDIATE32 ||
            (literal->imm_value_count != 1 && literal->imm_value_count != 4) ||
            literal->imm_value_count != literal->immediate_word_count) {
            continue;
        }
        bool intact = true;
        for (int word = 0; word < literal->imm_value_count; ++word) {
            intact &= literal->imm_values[word] == literal->immediate_words[word];
        }
        if (intact) {
            return true;
        }
    }
    return false;
}

bool hlsl_product_order_fences_half_blend(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const USILInstruction *product = ctx->program->instructions + index;
    const bool buffer = vector_literal_bits(product->operands + 1, 112, UINT32_C(0x3f000000)) &&
                        product->operands[2].type == OPERAND_TYPE_CONSTANT_BUFFER;
    const bool temporary = vector_literal_bits(product->operands + 2, 112, UINT32_C(0x3f000000)) &&
                           product->operands[1].type == OPERAND_TYPE_TEMP;
    if (product->operands[0].destination_mask != 112 || (!buffer && !temporary)) {
        return false;
    }
    HLSLScalarValue half[PRODUCT_COMPONENTS];
    HLSLScalarValue source[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index, half) || (temporary && !values(ctx, index, 1, source))) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    const int remaining = ctx->program->instruction_count - index - 2;
    const int last = index + (remaining < 16 ? remaining : 16);
    for (int later = index + 1; later <= last; ++later) {
        if (block < 0 || ctx->cfg.instruction_block[later] != block) {
            return false;
        }
        if (!shape(ctx, later, USIL_OP_MAD, 4, 3, 3) ||
            !shape(ctx, later + 1, USIL_OP_MAD, 4, 3, -1) ||
            ctx->cfg.instruction_block[later + 1] != block) {
            continue;
        }
        HLSLScalarValue input[PRODUCT_COMPONENTS];
        HLSLScalarValue factor[PRODUCT_COMPONENTS];
        HLSLScalarValue base[PRODUCT_COMPONENTS];
        HLSLScalarValue difference[PRODUCT_COMPONENTS];
        HLSLScalarValue weight[PRODUCT_COMPONENTS];
        if (!values(ctx, later, 1, input) || !equal(half, input, 3) ||
            !values(ctx, later, 2, factor) || !hlsl_scalar_equal(factor, factor + 1) ||
            !hlsl_scalar_equal(factor, factor + 2) || !values(ctx, later, 3, base) ||
            base[0].variable < 0 || !destinations(ctx, later, difference) ||
            !values(ctx, later + 1, 2, input) || !equal(difference, input, 3) ||
            !values(ctx, later + 1, 3, input) || !equal(base, input, 3) ||
            !values(ctx, later + 1, 1, weight) || !hlsl_scalar_equal(weight, weight + 1) ||
            !hlsl_scalar_equal(weight, weight + 2)) {
            continue;
        }
        const int original = ctx->ssa.ssa_var_defs[base[0].variable];
        HLSLScalarValue output[PRODUCT_COMPONENTS];
        if (original < 0 || original >= index || ctx->cfg.instruction_block[original] != block ||
            !shape(ctx, original, USIL_OP_MUL, 3, 3, -1) || !destinations(ctx, original, output) ||
            !equal(base, output, 3)) {
            continue;
        }
        const USILInstruction *full = ctx->program->instructions + original;
        for (int operand = 1; operand <= 2; ++operand) {
            HLSLScalarValue color[PRODUCT_COMPONENTS];
            const bool same_buffer = buffer &&
                                     full->operands[operand].type == OPERAND_TYPE_CONSTANT_BUFFER &&
                                     same_buffer_vector(ctx,
                                         product->operands + 2,
                                         112,
                                         full->operands + operand,
                                         full->operands[0].destination_mask);
            const bool same_temporary =
                temporary && values(ctx, original, operand, color) && equal(source, color, 3);
            if ((same_buffer || same_temporary) && values(ctx, original, 3 - operand, input) &&
                equal(factor, input, 3)) {
                return true;
            }
        }
    }
    return false;
}

bool hlsl_product_order_reverses_packed_blend_product(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index > ctx->program->instruction_count - 3 ||
        !shape(ctx, index - 1, USIL_OP_MAD, 4, 3, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 3, -1) || !shape(ctx, index + 1, USIL_OP_MAD, 4, 3, 3) ||
        !shape(ctx, index + 2, USIL_OP_MAD, 4, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *destination = code[0].operands;
    const int block = ctx->cfg.instruction_block[index];
    if (!is_mask_non_contiguous(destination->destination_mask) ||
        code[-1].operands[0].register_index != destination->register_index ||
        code[-1].operands[0].destination_mask != destination->destination_mask) {
        return false;
    }
    for (int node = index - 1; node < index + 3; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    HLSLScalarValue prior[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue factor[PRODUCT_COMPONENTS];
    HLSLScalarValue scalar[PRODUCT_COMPONENTS];
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index - 1, prior) || !values(ctx, index, 1, input) ||
        !equal(prior, input, 3) || !values(ctx, index, 2, factor) ||
        !values(ctx, index - 1, 1, scalar) || !hlsl_scalar_equal(scalar, scalar + 1) ||
        !hlsl_scalar_equal(scalar, scalar + 2) ||
        scalar[0].operand.register_index != destination->register_index ||
        !(destination->destination_mask & (16 << scalar[0].component)) ||
        !values(ctx, index + 1, 1, base) || !values(ctx, index + 1, 3, input) ||
        !equal(base, input, 3) || !destinations(ctx, index + 1, difference) ||
        !values(ctx, index + 2, 2, input) || !equal(difference, input, 3) ||
        !values(ctx, index + 2, 3, input) || !equal(base, input, 3) ||
        !values(ctx, index + 2, 1, weight) || !hlsl_scalar_equal(weight, weight + 1) ||
        !hlsl_scalar_equal(weight, weight + 2)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (factor[lane].operand.type != OPERAND_TYPE_TEMP || factor[lane].component != lane ||
            factor[lane].variable < 0 || ctx->ssa.ssa_var_defs[factor[lane].variable] < 0 ||
            factor[lane].operand.register_index != code[1].operands[0].register_index ||
            factor[lane].operand.register_index != code[2].operands[0].register_index) {
            return false;
        }
    }
    return code[1].operands[0].destination_mask == 112 &&
           code[2].operands[0].destination_mask == 112;
}

bool hlsl_product_order_fences_normal_blend(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index > ctx->program->instruction_count - 6 || !shape(ctx, index, USIL_OP_MUL, 3, 3, 2) ||
        !shape(ctx, index + 1, USIL_OP_MAD, 4, 3, 1) ||
        !shape(ctx, index + 2, USIL_OP_MAD, 4, 3, -1) ||
        !shape(ctx, index + 4, USIL_OP_RSQ, 2, 1, -1) ||
        !shape(ctx, index + 5, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int block = ctx->cfg.instruction_block[index];
    for (int offset = 0; offset < 6; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block ||
            (offset < 3 && code[offset].operands[0].destination_mask != 112)) {
            return false;
        }
    }
    HLSLScalarValue weight[2][PRODUCT_COMPONENTS];
    HLSLScalarValue output[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue sum[PRODUCT_COMPONENTS];
    HLSLScalarValue length[PRODUCT_COMPONENTS];
    HLSLScalarValue inverse[PRODUCT_COMPONENTS];
    HLSLScalarValue normalized_left[PRODUCT_COMPONENTS];
    HLSLScalarValue normalized_right[PRODUCT_COMPONENTS];
    HLSLScalarValue incoming[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, incoming) || !values(ctx, index, 2, weight[0]) ||
        !values(ctx, index + 1, 1, weight[1]) || !destinations(ctx, index, output) ||
        !values(ctx, index + 1, 3, input) || !equal(output, input, 3) ||
        !destinations(ctx, index + 1, output) || !values(ctx, index + 2, 3, input) ||
        !equal(output, input, 3) || !destinations(ctx, index + 2, sum) ||
        !squared_vector(ctx, index + 3, sum) || !destinations(ctx, index + 3, length) ||
        !values(ctx, index + 4, 1, input) || !hlsl_scalar_equal(length, input) ||
        !destinations(ctx, index + 4, inverse) || !values(ctx, index + 5, 1, normalized_left) ||
        !values(ctx, index + 5, 2, normalized_right)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (incoming[lane].operand.type != OPERAND_TYPE_TEMP || incoming[lane].component != lane ||
            incoming[lane].operand.register_index != code[0].operands[0].register_index ||
            incoming[lane].variable < 0 || ctx->ssa.ssa_var_defs[incoming[lane].variable] < 0) {
            return false;
        }
    }
    for (int side = 0; side < 2; ++side) {
        if (weight[side][0].operand.type != OPERAND_TYPE_TEMP || weight[side][0].variable < 0 ||
            ctx->ssa.ssa_var_defs[weight[side][0].variable] < 0 ||
            !hlsl_scalar_equal(weight[side], weight[side] + 1) ||
            !hlsl_scalar_equal(weight[side], weight[side] + 2)) {
            return false;
        }
    }
    if (weight[0][0].operand.register_index != weight[1][0].operand.register_index ||
        weight[0][0].component == weight[1][0].component) {
        return false;
    }
    const HLSLScalarValue *factor = equal(normalized_left, sum, 3)    ? normalized_right
                                    : equal(normalized_right, sum, 3) ? normalized_left
                                                                      : NULL;
    return factor && hlsl_scalar_equal(factor, inverse) && hlsl_scalar_equal(factor + 1, inverse) &&
           hlsl_scalar_equal(factor + 2, inverse);
}

bool hlsl_product_order_reverses_light_product(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index > ctx->program->instruction_count - 3) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int block = ctx->cfg.instruction_block[index];
    if (block < 0 || code[0].operands[0].destination_mask == 112 ||
        code[-1].operands[2].type != OPERAND_TYPE_CONSTANT_BUFFER ||
        code[0].operands[2].type != OPERAND_TYPE_TEMP ||
        code[0].operands[0].register_index != code[0].operands[2].register_index) {
        return false;
    }
    HLSLScalarValue previous[PRODUCT_COMPONENTS];
    for (int offset = -1; offset < 3; ++offset) {
        if (!shape(ctx, index + offset, USIL_OP_MUL, 3, 3, -1) ||
            ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
        HLSLScalarValue left[PRODUCT_COMPONENTS];
        HLSLScalarValue right[PRODUCT_COMPONENTS];
        if (!values(ctx, index + offset, 1, left) ||
            (offset != -1 && !values(ctx, index + offset, 2, right))) {
            return false;
        }
        if (offset == 0) {
            for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
                if (left[lane].operand.type != OPERAND_TYPE_TEMP || left[lane].component != lane ||
                    left[lane].variable < 0 || ctx->ssa.ssa_var_defs[left[lane].variable] < 0) {
                    return false;
                }
            }
        } else if (!hlsl_scalar_equal(left, left + 1) || !hlsl_scalar_equal(left, left + 2)) {
            return false;
        }
        if (offset == -1) {
            int components[PRODUCT_COMPONENTS];
            if (!buffer_components(ctx,
                    code[-1].operands + 2,
                    code[-1].operands[0].destination_mask,
                    components)) {
                return false;
            }
        } else if (!equal(previous, right, 3)) {
            return false;
        }
        if (!destinations(ctx, index + offset, previous)) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_fences_difference_blend(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index > ctx->program->instruction_count - 4 || !shape(ctx, index, USIL_OP_MAD, 4, 3, 1) ||
        !shape(ctx, index + 1, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, index + 2, USIL_OP_ADD, 3, 3, 1) ||
        !shape(ctx, index + 3, USIL_OP_MAD, 4, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int block = ctx->cfg.instruction_block[index];
    if (code[0].operands[0].destination_mask != 112 ||
        !vector_literal_bits(code[0].operands + 3, 112, UINT32_C(0x3f800000))) {
        return false;
    }
    for (int offset = 0; offset < 4; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
    }
    HLSLScalarValue complement[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    HLSLScalarValue added[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index, complement) || !destinations(ctx, index + 1, weight) ||
        !values(ctx, index + 2, 1, base) || !values(ctx, index + 2, 2, input) ||
        !equal(complement, input, 3) || !destinations(ctx, index + 2, difference) ||
        !values(ctx, index + 3, 2, input) || !equal(difference, input, 3) ||
        !values(ctx, index + 3, 3, added) || !equal(base, added, 3) ||
        !values(ctx, index + 3, 1, input)) {
        return false;
    }
    return hlsl_scalar_equal(weight, input) && hlsl_scalar_equal(weight, input + 1) &&
           hlsl_scalar_equal(weight, input + 2);
}

bool hlsl_product_order_reverses_difference_product(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index >= ctx->program->instruction_count ||
        !hlsl_product_order_fences_difference_blend(ctx, index - 1)) {
        return false;
    }
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    HLSLScalarValue output[PRODUCT_COMPONENTS];
    return values(ctx, index, 1, left) && values(ctx, index, 2, right) &&
           destinations(ctx, index, output) && left[0].operand.type == OPERAND_TYPE_TEMP &&
           right[0].operand.type == OPERAND_TYPE_TEMP && left[0].variable >= 0 &&
           right[0].variable >= 0 && ctx->ssa.ssa_var_defs[left[0].variable] >= 0 &&
           ctx->ssa.ssa_var_defs[right[0].variable] >= 0 &&
           left[0].operand.register_index == right[0].operand.register_index &&
           left[0].operand.register_index == output[0].operand.register_index &&
           left[0].component == output[0].component && left[0].component != right[0].component;
}

bool hlsl_product_order_fences_blend_scale(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index >= ctx->program->instruction_count) {
        return false;
    }
    const int blend = clamped_blend_index(ctx, index);
    if (fog_blend_product(ctx, index, blend) == FOG_BLEND_LITERAL_PRODUCT) {
        return true;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *literal = code->operands + 2;
    if (blend < 0 || code->operands[0].destination_mask != 112 ||
        literal->type != OPERAND_TYPE_IMMEDIATE32 || !literal->imm_values[0] ||
        literal->imm_values[0] >= UINT32_C(0x3f800000) ||
        !vector_literal_bits(literal, 112, literal->imm_values[0])) {
        return false;
    }
    HLSLScalarValue scaled[PRODUCT_COMPONENTS];
    HLSLScalarValue first_blend[PRODUCT_COMPONENTS];
    HLSLScalarValue source[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index, scaled) || !destinations(ctx, blend, first_blend) ||
        !values(ctx, index, 1, source)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (source[lane].operand.type != OPERAND_TYPE_TEMP || source[lane].component != lane ||
            source[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[source[lane].variable] == HLSL_DEFINITION_UNKNOWN) {
            return false;
        }
    }
    const int remaining = ctx->program->instruction_count - blend - 1;
    const int last = blend + (remaining < PRODUCT_SEARCH_LIMIT ? remaining : PRODUCT_SEARCH_LIMIT);
    for (int later = blend + 1; later <= last; ++later) {
        HLSLScalarValue product[PRODUCT_COMPONENTS];
        HLSLScalarValue input[PRODUCT_COMPONENTS];
        HLSLScalarValue added[PRODUCT_COMPONENTS];
        const bool buffer_blend = buffer_blend_join(ctx, later, first_blend);
        if ((!buffer_blend && !shape(ctx, later, USIL_OP_MAD, 4, 3, -1)) ||
            !hlsl_cfg_dominates(
                &ctx->cfg, ctx->cfg.instruction_block[index], ctx->cfg.instruction_block[later]) ||
            !values(ctx, later, 1, input) || !equal(scaled, input, 3) ||
            !values(ctx, later, 2, input) || (!buffer_blend && !values(ctx, later, 3, added))) {
            continue;
        }
        bool known = true;
        for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
            known &= input[lane].operand.type == OPERAND_TYPE_TEMP && input[lane].variable >= 0 &&
                     ctx->ssa.ssa_var_defs[input[lane].variable] != HLSL_DEFINITION_UNKNOWN;
        }
        if (!known) {
            continue;
        }
        if (buffer_blend) {
            return true;
        }
        if (equal(first_blend, added, 3)) {
            return true;
        }
        if (shape(ctx, later + 1, USIL_OP_ADD, 3, 3, -1) &&
            ctx->cfg.instruction_block[later] == ctx->cfg.instruction_block[later + 1] &&
            destinations(ctx, later, product) && values(ctx, later + 1, 1, input) &&
            values(ctx, later + 1, 2, added) &&
            ((equal(product, input, 3) && equal(first_blend, added, 3)) ||
                (equal(product, added, 3) && equal(first_blend, input, 3)))) {
            return true;
        }
        if (!destinations(ctx, later, product)) {
            continue;
        }
        const int available = ctx->program->instruction_count - later - 3;
        const int join_limit = later + (available < 16 ? available : 16);
        for (int join = later + 1; join <= join_limit; ++join) {
            if (ctx->cfg.instruction_block[join] != ctx->cfg.instruction_block[later]) {
                break;
            }
            if (shape(ctx, join, USIL_OP_ADD, 3, 3, 2) && values(ctx, join, 1, input) &&
                equal(product, input, 3) && buffer_blend_join(ctx, join, first_blend)) {
                return true;
            }
        }
    }
    return false;
}

static bool normalization_uses(
    HLSLEmitterContext *ctx, int dot, const HLSLScalarValue vector[PRODUCT_COMPONENTS]) {
    if (!squared_vector(ctx, dot, vector) || !shape(ctx, dot + 1, USIL_OP_RSQ, 2, 1, -1) ||
        !shape(ctx, dot + 2, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[dot];
    HLSLScalarValue length[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue inverse[PRODUCT_COMPONENTS];
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    if (block < 0 || ctx->cfg.instruction_block[dot + 1] != block ||
        ctx->cfg.instruction_block[dot + 2] != block || !destinations(ctx, dot, length) ||
        !values(ctx, dot + 1, 1, input) || !hlsl_scalar_equal(length, input) ||
        !destinations(ctx, dot + 1, inverse) || !values(ctx, dot + 2, 1, left) ||
        !values(ctx, dot + 2, 2, right)) {
        return false;
    }
    const HLSLScalarValue *factor = equal(left, vector, 3)    ? right
                                    : equal(right, vector, 3) ? left
                                                              : NULL;
    return factor && hlsl_scalar_equal(factor, inverse) && hlsl_scalar_equal(factor + 1, inverse) &&
           hlsl_scalar_equal(factor + 2, inverse);
}

bool hlsl_product_order_reverses_selected_normal_sum(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index > ctx->program->instruction_count - 4 ||
        !shape(ctx, index - 1, USIL_OP_MOVC, 4, 3, -1) ||
        !shape(ctx, index, USIL_OP_ADD, 3, 3, -1) ||
        ctx->cfg.instruction_block[index - 1] != ctx->cfg.instruction_block[index] ||
        ctx->cfg.instruction_block[index + 1] != ctx->cfg.instruction_block[index]) {
        return false;
    }
    HLSLScalarValue selected[PRODUCT_COMPONENTS];
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    HLSLScalarValue sum[PRODUCT_COMPONENTS];
    const USILInstruction *selection = ctx->program->instructions + index - 1;
    const DXBCOperand *literal = selection->operands + 2;
    if (selection->operands[0].destination_mask != 224 ||
        ctx->program->instructions[index].operands[0].destination_mask != 112 ||
        literal->type != OPERAND_TYPE_IMMEDIATE32 || literal->register_index_dim ||
        literal->imm_value_count != 4 || literal->immediate_word_count != 4 ||
        literal->imm_values[0] || !destinations(ctx, index - 1, selected) ||
        !values(ctx, index, 1, left) || !values(ctx, index, 2, right) ||
        !equal(selected, right, 3) || !destinations(ctx, index, sum) ||
        !normalization_uses(ctx, index + 1, sum)) {
        return false;
    }
    for (int word = 0; word < 4; ++word) {
        if (literal->imm_values[word] != literal->immediate_words[word] ||
            usil_operand_source_component(literal, word) != word) {
            return false;
        }
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (left[lane].operand.type != OPERAND_TYPE_TEMP ||
            left[lane].component != (lane + 1) % 3 || left[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[left[lane].variable] < 0) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_normal_weight(HLSLEmitterContext *ctx, int index, DXBCOperand *weight) {
    if (!weight || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index > ctx->program->instruction_count - 5 ||
        !shape(ctx, index + 1, USIL_OP_MAD, 4, 3, -1)) {
        return false;
    }
    const bool direct = shape(ctx, index, USIL_OP_SAMPLE, 4, 1, -1);
    if (!direct && (index < 1 || !shape(ctx, index - 1, USIL_OP_SAMPLE, 4, 1, -1) ||
                       !shape(ctx, index, USIL_OP_MUL, 3, 1, -1))) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int offset = direct ? 0 : -1; offset < 5; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
    }
    HLSLScalarValue sample[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue other[PRODUCT_COMPONENTS];
    HLSLScalarValue vector[PRODUCT_COMPONENTS];
    HLSLScalarValue sum[PRODUCT_COMPONENTS];
    HLSLScalarValue scalar[PRODUCT_COMPONENTS];
    if (!direct && (!destinations(ctx, index - 1, sample) || !values(ctx, index, 1, input) ||
                       !values(ctx, index, 2, other) ||
                       (!hlsl_scalar_equal(sample, input) && !hlsl_scalar_equal(sample, other)))) {
        return false;
    }
    if (!values(ctx, index + 1, 1, vector) || !values(ctx, index + 1, 2, scalar) ||
        !hlsl_scalar_equal(scalar, scalar + 1) || !hlsl_scalar_equal(scalar, scalar + 2) ||
        scalar[0].operand.type != OPERAND_TYPE_TEMP || scalar[0].variable < 0 ||
        ctx->ssa.ssa_var_defs[scalar[0].variable] < 0 || !destinations(ctx, index + 1, sum) ||
        !normalization_uses(ctx, index + 2, sum)) {
        return false;
    }
    const DXBCOperand *destination = ctx->program->instructions[index + 1].operands;
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (vector[lane].operand.type != OPERAND_TYPE_TEMP || vector[lane].component != lane ||
            vector[lane].operand.register_index != destination->register_index ||
            vector[lane].variable < 0 || ctx->ssa.ssa_var_defs[vector[lane].variable] < 0) {
            return false;
        }
    }
    *weight = scalar[0].operand;
    weight->destination_mask = 16 << scalar[0].component;
    return true;
}

static bool luminance_root(HLSLEmitterContext *ctx, int index, HLSLScalarValue *root) {
    if (index < 0 || index > ctx->program->instruction_count - 5 ||
        !shape(ctx, index, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, index + 1, USIL_OP_DP3, 3, 1, -1) ||
        !shape(ctx, index + 2, USIL_OP_NE, 3, 1, -1) ||
        !shape(ctx, index + 3, USIL_OP_MAX, 3, 1, -1) ||
        !shape(ctx, index + 4, USIL_OP_DIV, 3, 1, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int offset = 0; offset < 5; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *coefficients = code[1].operands + 2;
    int components[PRODUCT_COMPONENTS];
    if (!buffer_components(
            ctx, code[0].operands + 2, code[0].operands[0].destination_mask, components) ||
        !literal_bits(code[2].operands + 2, 0) ||
        !literal_bits(code[4].operands + 1, UINT32_C(0x3f800000)) ||
        coefficients->type != OPERAND_TYPE_IMMEDIATE32 || coefficients->register_index_dim ||
        coefficients->imm_value_count != 4 || coefficients->immediate_word_count != 4 ||
        coefficients->imm_values[3]) {
        return false;
    }
    for (int word = 0; word < 4; ++word) {
        if (coefficients->imm_values[word] != coefficients->immediate_words[word] ||
            usil_operand_source_component(coefficients, word) != word ||
            (word < 3 && (!coefficients->imm_values[word] ||
                             coefficients->imm_values[word] >= UINT32_C(0x3f800000)))) {
            return false;
        }
    }
    HLSLScalarValue intensity[PRODUCT_COMPONENTS];
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue luminance[PRODUCT_COMPONENTS];
    HLSLScalarValue maximum[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, intensity) || !hlsl_scalar_equal(intensity, intensity + 1) ||
        !hlsl_scalar_equal(intensity, intensity + 2) ||
        intensity[0].operand.type != OPERAND_TYPE_TEMP || intensity[0].variable < 0 ||
        ctx->ssa.ssa_var_defs[intensity[0].variable] < 0 || !destinations(ctx, index, color) ||
        !destinations(ctx, index + 1, luminance) || !values(ctx, index + 2, 1, input) ||
        !hlsl_scalar_equal(luminance, input) || !values(ctx, index + 3, 1, input) ||
        !hlsl_scalar_equal(luminance, input) || !destinations(ctx, index + 3, maximum) ||
        !values(ctx, index + 4, 2, input) || !hlsl_scalar_equal(maximum, input)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        HLSLScalarValue component;
        if (!hlsl_scalar_value(ctx, index + 1, 1, lane, &component) ||
            !hlsl_scalar_equal(color + lane, &component)) {
            return false;
        }
    }
    *root = intensity[0];
    return true;
}

bool hlsl_product_order_light_intensity(HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 1 ||
        index > ctx->program->instruction_count - 6 || !shape(ctx, index, USIL_OP_MUL, 3, 1, -1)) {
        return false;
    }
    const bool direct = shape(ctx, index - 1, USIL_OP_SAMPLE, 4, 1, -1);
    if (!direct && (index < 3 || !shape(ctx, index - 3, USIL_OP_SAMPLE, 4, 1, -1) ||
                       !shape(ctx, index - 2, USIL_OP_SAMPLE, 4, 1, -1) ||
                       !shape(ctx, index - 1, USIL_OP_MUL, 3, 1, -1))) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int offset = direct ? -1 : -3; offset < 1; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
    }
    HLSLScalarValue first[PRODUCT_COMPONENTS];
    HLSLScalarValue second[PRODUCT_COMPONENTS];
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    HLSLScalarValue previous[PRODUCT_COMPONENTS];
    HLSLScalarValue intensity[PRODUCT_COMPONENTS];
    HLSLScalarValue root;
    if (!direct && (!destinations(ctx, index - 3, first) || !destinations(ctx, index - 2, second) ||
                       !values(ctx, index - 1, 1, left) || !values(ctx, index - 1, 2, right) ||
                       !((hlsl_scalar_equal(first, left) && hlsl_scalar_equal(second, right)) ||
                           (hlsl_scalar_equal(first, right) && hlsl_scalar_equal(second, left))))) {
        return false;
    }
    if (!destinations(ctx, index - 1, previous) || !values(ctx, index, 2, right) ||
        !hlsl_scalar_equal(previous, right) || !values(ctx, index, 1, left) ||
        !destinations(ctx, index, intensity) || left[0].variable < 0 ||
        ctx->ssa.ssa_var_defs[left[0].variable] < 0 ||
        left[0].operand.register_index != intensity[0].operand.register_index ||
        left[0].component != intensity[0].component || !luminance_root(ctx, index + 1, &root) ||
        ctx->cfg.instruction_block[index + 1] != block || !hlsl_scalar_equal(intensity, &root)) {
        return false;
    }
    *value = ctx->program->instructions[index].operands[0];
    return true;
}

bool hlsl_product_order_shadow_value(HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index > ctx->program->instruction_count - 6) {
        return false;
    }
    const bool dot = shape_with_saturation(ctx, index, USIL_OP_DP4, 3, 1, -1, true);
    const USILInstruction *code = ctx->program->instructions + index;
    if (!dot &&
        (!shape(ctx, index, USIL_OP_MAD, 4, 1, -1) || code[1].operands[0].destination_mask != 224 ||
            code[0].operands[0].destination_mask != 16 ||
            code[0].operands[0].register_index != code[1].operands[0].register_index)) {
        return false;
    }
    HLSLScalarValue intensity;
    if (!luminance_root(ctx, index + 1, &intensity) ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index + 1]) {
        return false;
    }
    if (!dot) {
        for (int operand = 1; operand < 4; ++operand) {
            HLSLScalarValue input;
            if (!hlsl_scalar_value(ctx, index, operand, 0, &input) || input.variable < 0 ||
                (ctx->ssa.ssa_var_defs[input.variable] < 0 &&
                    !merged_unit_scalar(ctx, index, &input))) {
                return false;
            }
        }
        *value = code->operands[0];
        return true;
    }
    for (int lane = 0; lane < 4; ++lane) {
        HLSLScalarValue input;
        int component;
        if (!hlsl_scalar_value(ctx, index, 1, lane, &input) || input.variable < 0 ||
            ctx->ssa.ssa_var_defs[input.variable] == HLSL_DEFINITION_UNKNOWN ||
            !buffer_component(ctx, code->operands + 2, lane, &component)) {
            return false;
        }
    }
    *value = code->operands[0];
    return true;
}

bool hlsl_product_order_preserves_color_output(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index >= ctx->program->instruction_count || !shape(ctx, index - 1, USIL_OP_MAD, 4, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *destination = code->operands;
    const DXBCOperand *literal = code->operands + 2;
    if (code->opcode != USIL_OP_MAD || code->operand_count != 4 || code->saturate ||
        code->precise_mask || code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        ctx->skip_instruction[index] || destination->type != OPERAND_TYPE_OUTPUT ||
        destination->register_index || destination->destination_mask != 112 ||
        destination->register_index_dim != 1 || !destination->index_has_immediate[0] ||
        destination->index_representations[0] || destination->index_value_exceeds_int[0] ||
        destination->index_values[0] || !literal->imm_values[0] ||
        literal->imm_values[0] >= UINT32_C(0x38d1b718) ||
        !vector_literal_bits(literal, 112, literal->imm_values[0]) ||
        ctx->cfg.instruction_block[index] < 0 ||
        ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[index - 1]) {
        return false;
    }
    for (int operand = 0; operand < 4; ++operand) {
        if (!hlsl_scalar_modifier(code->operands + operand, 0)) {
            return false;
        }
    }
    HLSLScalarValue prior[PRODUCT_COMPONENTS];
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    HLSLScalarValue carried[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index - 1, prior) || !values(ctx, index, 3, carried) ||
        !equal(prior, carried, 3) || !values(ctx, index, 1, color) ||
        !values(ctx, index - 1, 3, input)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (color[lane].operand.type != OPERAND_TYPE_TEMP || color[lane].component != lane ||
            color[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[color[lane].variable] == HLSL_DEFINITION_UNKNOWN ||
            prior[lane].component != lane || input[lane].operand.type != OPERAND_TYPE_TEMP ||
            input[lane].operand.register_index != prior[lane].operand.register_index ||
            input[lane].component != lane) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_fog_coordinate(HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 2 ||
        index > ctx->program->instruction_count - 2 ||
        !shape(ctx, index - 2, USIL_OP_DIV, 3, 1, -1) ||
        !shape(ctx, index - 1, USIL_OP_ADD, 3, 1, 1) || !shape(ctx, index, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, index + 1, USIL_OP_MAX, 3, 4, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int offset = -2; offset <= 1; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *denominator = code[-2].operands + 2;
    const DXBCOperand *scale = code[0].operands + 2;
    if (!buffer_scalar_reference(ctx, denominator, false) ||
        !buffer_scalar_reference(ctx, scale, false) ||
        denominator->register_index != scale->register_index ||
        denominator->rel_offset0 != scale->rel_offset0 ||
        denominator->swizzle[0] == scale->swizzle[0] ||
        !literal_bits(code[-1].operands + 2, UINT32_C(0x3f800000)) ||
        !literal_bits(code[1].operands + 2, 0)) {
        return false;
    }
    HLSLScalarValue projected[PRODUCT_COMPONENTS];
    HLSLScalarValue complement[PRODUCT_COMPONENTS];
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue incoming;
    if (!values(ctx, index - 2, 1, input) || input[0].operand.type != OPERAND_TYPE_INPUT ||
        !destinations(ctx, index - 2, projected) || !values(ctx, index - 1, 1, input) ||
        !hlsl_scalar_equal(projected, input) || !destinations(ctx, index - 1, complement) ||
        !values(ctx, index, 1, input) || !hlsl_scalar_equal(complement, input) ||
        !destinations(ctx, index, product) || product[0].component != 3 ||
        projected[0].component != 3 || complement[0].component != 3 ||
        projected[0].operand.register_index != product[0].operand.register_index ||
        complement[0].operand.register_index != product[0].operand.register_index ||
        code[1].operands[0].register_index != product[0].operand.register_index ||
        !hlsl_scalar_value(ctx, index + 1, 1, 3, &incoming) ||
        !hlsl_scalar_equal(product, &incoming)) {
        return false;
    }
    *value = code[0].operands[0];
    return true;
}

bool hlsl_product_order_fences_vector_normal(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 2 ||
        index >= ctx->program->instruction_count || !shape(ctx, index - 2, USIL_OP_RSQ, 2, 4, -1) ||
        !shape(ctx, index - 1, USIL_OP_MUL, 3, 4, -1) ||
        !shape(ctx, index, USIL_OP_MAX, 3, 4, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    const USILInstruction *code = ctx->program->instructions + index;
    if (block < 0 || ctx->cfg.instruction_block[index - 1] != block ||
        ctx->cfg.instruction_block[index - 2] != block || !literal_bits(code[0].operands + 2, 0) ||
        code[-1].operands[0].register_index != code[0].operands[0].register_index) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        HLSLScalarValue inverse;
        HLSLScalarValue factor;
        HLSLScalarValue input;
        HLSLScalarValue product;
        HLSLScalarValue used;
        if (!lane_destination(ctx, index - 2, lane, &inverse) ||
            !hlsl_scalar_value(ctx, index - 1, 2, lane, &factor) ||
            !hlsl_scalar_equal(&inverse, &factor) ||
            !hlsl_scalar_value(ctx, index - 1, 1, lane, &input) ||
            input.operand.type != OPERAND_TYPE_TEMP || input.component != lane ||
            input.variable < 0 || ctx->ssa.ssa_var_defs[input.variable] < 0 ||
            input.operand.register_index != code[-1].operands[0].register_index ||
            !lane_destination(ctx, index - 1, lane, &product) ||
            !hlsl_scalar_value(ctx, index, 1, lane, &used) || !hlsl_scalar_equal(&product, &used)) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_product_input(HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index > ctx->program->instruction_count - 3 || !shape(ctx, index, USIL_OP_MUL, 3, 4, -1) ||
        !shape(ctx, index + 1, USIL_OP_MAD, 4, 4, -1) ||
        !shape(ctx, index + 2, USIL_OP_DIV, 3, 4, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    const USILInstruction *code = ctx->program->instructions + index;
    if (block < 0 || ctx->cfg.instruction_block[index + 1] != block ||
        ctx->cfg.instruction_block[index + 2] != block ||
        !literal_bits(code[1].operands + 3, UINT32_C(0x3f800000)) ||
        !literal_bits(code[2].operands + 1, UINT32_C(0x3f800000)) ||
        code[0].operands[1].type != OPERAND_TYPE_TEMP ||
        code[0].operands[1].register_index == code[0].operands[0].register_index ||
        code[0].operands[1].register_index == code[1].operands[0].register_index ||
        code[0].operands[2].register_index != code[1].operands[2].register_index ||
        code[0].operands[2].rel_offset0 != code[1].operands[2].rel_offset0) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        HLSLScalarValue input;
        HLSLScalarValue used;
        HLSLScalarValue sum;
        int left;
        int right;
        if (!hlsl_scalar_value(ctx, index, 1, lane, &input) || input.component != lane ||
            input.variable < 0 || ctx->ssa.ssa_var_defs[input.variable] < 0 ||
            !hlsl_scalar_value(ctx, index + 1, 1, lane, &used) ||
            !hlsl_scalar_equal(&input, &used) ||
            !buffer_component(ctx, code[0].operands + 2, lane, &left) ||
            !buffer_component(ctx, code[1].operands + 2, lane, &right) || left != right ||
            !lane_destination(ctx, index + 1, lane, &sum) ||
            !hlsl_scalar_value(ctx, index + 2, 2, lane, &used) || !hlsl_scalar_equal(&sum, &used)) {
            return false;
        }
    }
    *value = code[0].operands[1];
    value->destination_mask = 240;
    return true;
}

bool hlsl_product_order_reverses_light_scale(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 1 ||
        index > ctx->program->instruction_count - 3 ||
        !shape(ctx, index - 1, USIL_OP_MAD, 4, 1, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, index + 1, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, index + 2, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int offset = -1; offset < 3; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
    }
    const USILInstruction *curve = ctx->program->instructions + index - 1;
    for (int operand = 2; operand <= 3; ++operand) {
        const DXBCOperand *literal = curve->operands + operand;
        if (literal->type != OPERAND_TYPE_IMMEDIATE32 || literal->register_index_dim ||
            literal->imm_value_count != 1 || literal->immediate_word_count != 1 ||
            !literal->imm_values[0] || literal->imm_values[0] >= UINT32_C(0x3f800000) ||
            literal->imm_values[0] != literal->immediate_words[0]) {
            return false;
        }
    }
    HLSLScalarValue factor[PRODUCT_COMPONENTS];
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    HLSLScalarValue response[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    HLSLScalarValue scaled[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, factor) || !values(ctx, index, 2, input) ||
        !destinations(ctx, index, product) || !destinations(ctx, index - 1, response) ||
        factor[0].operand.type != OPERAND_TYPE_TEMP || factor[0].component < 1 ||
        factor[0].variable < 0 || ctx->ssa.ssa_var_defs[factor[0].variable] < 0 ||
        input[0].operand.type != OPERAND_TYPE_TEMP ||
        input[0].operand.register_index != product[0].operand.register_index ||
        input[0].component != product[0].component || !values(ctx, index + 1, 1, weight) ||
        !hlsl_scalar_equal(product, weight) || !hlsl_scalar_equal(product, weight + 1) ||
        !hlsl_scalar_equal(product, weight + 2) || !destinations(ctx, index + 1, color) ||
        !values(ctx, index + 2, 2, scaled) || !equal(color, scaled, 3) ||
        !values(ctx, index + 2, 1, weight)) {
        return false;
    }
    return hlsl_scalar_equal(response, weight) && hlsl_scalar_equal(response, weight + 1) &&
           hlsl_scalar_equal(response, weight + 2);
}

bool hlsl_product_order_lighting_weight(HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index >= ctx->program->instruction_count) {
        return false;
    }
    const int start = ctx->program->instructions[index].opcode == USIL_OP_MAX ? index : index - 4;
    if (start < 3 || start > ctx->program->instruction_count - 9 ||
        (index != start && index != start + 4)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + start;
    const bool clamped_shadow = shape(ctx, start - 1, USIL_OP_MIN, 3, 1, -1) &&
                                literal_bits(code[-1].operands + 2, UINT32_C(0x3f800000));
    const int shadow_offset = clamped_shadow ? -4 : -3;
    const int color_offset = clamped_shadow ? -3 : -2;
    const int normal_offset = clamped_shadow ? -2 : -1;
    if (start + shadow_offset < 0) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[start];
    for (int node = start + shadow_offset; node <= start + 8; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    const USILOpcode opcodes[] = {USIL_OP_MAX,
        USIL_OP_MAD,
        USIL_OP_ADD,
        USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MAD};
    const int operands[] = {3, 4, 3, 3, 4, 3, 3, 4, 4};
    const int widths[] = {1, 1, 1, 1, 1, 1, 4, 3, 3};
    for (int step = 0; step < 9; ++step) {
        const int negative = step == 2 ? 1 : step == 7 ? 3 : -1;
        if (!shape_with_saturation(ctx,
                start + step,
                opcodes[step],
                operands[step],
                widths[step],
                negative,
                step == 3)) {
            return false;
        }
    }
    if ((clamped_shadow ? !shape(ctx, start + shadow_offset, USIL_OP_MAD, 4, 1, -1)
                        : !shape_with_saturation(
                              ctx, start + shadow_offset, USIL_OP_DP4, 3, 1, -1, true)) ||
        !shape(ctx, start + color_offset, USIL_OP_MIN, 3, 3, -1) ||
        !shape(ctx, start + normal_offset, USIL_OP_DP3, 3, 1, -1) ||
        code[color_offset].operands[0].destination_mask != 112 ||
        code[4].operands[0].destination_mask != 128 ||
        code[4].operands[0].register_index != code[color_offset].operands[0].register_index ||
        code[6].operands[0].destination_mask != 240 ||
        code[7].operands[0].destination_mask != 112 ||
        code[8].operands[0].destination_mask != 112 ||
        !vector_literal_bits(code[color_offset].operands + 2, 112, UINT32_C(0x3f800000)) ||
        !literal_bits(code[0].operands + 2, UINT32_C(0x3f000000)) ||
        !literal_bits(code[1].operands + 2, UINT32_C(0x3f000000)) ||
        !literal_bits(code[1].operands + 3, UINT32_C(0x3f000000)) ||
        !literal_bits(code[4].operands + 2, UINT32_C(0xc0000000)) ||
        !literal_bits(code[4].operands + 3, UINT32_C(0x40400000)) ||
        !vector_literal_bits(code[7].operands + 2, 112, UINT32_C(0x3f000000))) {
        return false;
    }
    HLSLScalarValue scalar[6][PRODUCT_COMPONENTS];
    for (int step = 0; step < 6; ++step) {
        if (!destinations(ctx, start + step, scalar[step])) {
            return false;
        }
    }
    const int producers[] = {clamped_shadow ? -1 : shadow_offset, normal_offset, 1, 2, 3, 3};
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    HLSLScalarValue expected[PRODUCT_COMPONENTS];
    if (clamped_shadow &&
        (!values(ctx, start - 1, 1, input) || !destinations(ctx, start + shadow_offset, expected) ||
            !equal(input, expected, 1))) {
        return false;
    }
    for (int step = 0; step < 6; ++step) {
        if (!values(ctx, start + step, 1, input) ||
            !destinations(ctx, start + producers[step], expected) || !equal(input, expected, 1)) {
            return false;
        }
    }
    if (!values(ctx, start + 5, 2, input) || !equal(input, scalar[3], 1)) {
        return false;
    }
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    if (!destinations(ctx, start + color_offset, color) || !values(ctx, start + 7, 1, input) ||
        !equal(color, input, 3) || !destinations(ctx, start + 7, difference) ||
        !values(ctx, start + 8, 2, input) || !equal(difference, input, 3)) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        HLSLScalarValue factor;
        HLSLScalarValue weight;
        HLSLScalarValue product;
        const HLSLScalarValue *wanted_weight = lane ? color + lane - 1 : scalar[4];
        if (!hlsl_scalar_value(ctx, start + 6, 1, lane, &factor) ||
            !hlsl_scalar_equal(&factor, scalar[lane ? 0 : 5]) ||
            !hlsl_scalar_value(ctx, start + 6, 2, lane, &weight) ||
            !hlsl_scalar_equal(&weight, wanted_weight) ||
            !lane_destination(ctx, start + 6, lane, &product)) {
            return false;
        }
        if (lane) {
            if (!hlsl_scalar_value(ctx, start + 7, 3, lane - 1, &factor) ||
                !hlsl_scalar_equal(&factor, &product) ||
                !hlsl_scalar_value(ctx, start + 8, 3, lane - 1, &factor) ||
                !hlsl_scalar_equal(&factor, &product)) {
                return false;
            }
        } else if (!values(ctx, start + 8, 1, input) || !equal(input, &product, 1) ||
                   !equal(input, input + 1, 1) || !equal(input, input + 2, 1)) {
            return false;
        }
    }
    *value = index == start ? code[0].operands[0] : code[color_offset].operands[0];
    if (index != start) {
        value->destination_mask = 240;
    }
    return true;
}

static bool shared_product_values(
    HLSLEmitterContext *ctx, int index, int operand, HLSLScalarValue output[PRODUCT_COMPONENTS]) {
    const DXBCOperand *source = ctx->program->instructions[index].operands + operand;
    if (source->type != OPERAND_TYPE_CONSTANT_BUFFER) {
        return values(ctx, index, operand, output);
    }
    if (!buffer_scalar(ctx, source)) {
        return false;
    }
    const int width =
        get_mask_component_count(ctx->program->instructions[index].operands[0].destination_mask);
    for (int lane = 0; lane < width; ++lane) {
        output[lane] =
            (HLSLScalarValue){.operand = *source, .component = source->swizzle[0], .variable = -1};
    }
    return true;
}

static bool shared_product_equal(
    const HLSLScalarValue *left, const HLSLScalarValue *right, int width) {
    for (int lane = 0; lane < width; ++lane) {
        if (!hlsl_scalar_equal(left + lane, right + lane) ||
            (left[lane].operand.type == OPERAND_TYPE_CONSTANT_BUFFER &&
                left[lane].operand.rel_offset0 != right[lane].operand.rel_offset0)) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_shared_mad_sources(HLSLEmitterContext *ctx, int index, bool *reverse) {
    if (!reverse || !hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index >= ctx->program->instruction_count) {
        return false;
    }
    const USILInstruction *product = ctx->program->instructions + index;
    const int width = get_mask_component_count(product->operands[0].destination_mask);
    if ((width != 1 && width != 3) || !shape(ctx, index, USIL_OP_MUL, 3, width, -1)) {
        return false;
    }
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    if (!shared_product_values(ctx, index, 1, left) ||
        !shared_product_values(ctx, index, 2, right) || shared_product_equal(left, right, width)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    if (block < 0) {
        return false;
    }
    /* Earlier common products determine the source order used when FXC later
     * fuses a copy into MAD. Preserve that order before commoning, rather than
     * attempting to change the already-commoned MAD expression. */
    const int remaining = ctx->program->instruction_count - index - 1;
    const int last = index + (remaining < 32 ? remaining : 32);
    bool found = false;
    bool candidate_reverse = false;
    for (int later = index + 1; later <= last; ++later) {
        if (ctx->cfg.instruction_block[later] != block) {
            break;
        }
        const USILInstruction *blend = ctx->program->instructions + later;
        const int negative = blend->operand_count == 4 && blend->operands[1].has_neg   ? 1
                             : blend->operand_count == 4 && blend->operands[3].has_neg ? 3
                                                                                       : -1;
        if (!shape(ctx, later, USIL_OP_MAD, 4, width, negative)) {
            continue;
        }
        HLSLScalarValue first[PRODUCT_COMPONENTS];
        HLSLScalarValue second[PRODUCT_COMPONENTS];
        if (!shared_product_values(ctx, later, 1, first) ||
            !shared_product_values(ctx, later, 2, second)) {
            continue;
        }
        const bool direct =
            shared_product_equal(left, first, width) && shared_product_equal(right, second, width);
        const bool swapped =
            shared_product_equal(left, second, width) && shared_product_equal(right, first, width);
        if (direct || swapped) {
            if (found && candidate_reverse != swapped) {
                return false;
            }
            candidate_reverse = swapped;
            found = true;
        }
    }
    if (found) {
        *reverse = candidate_reverse;
    }
    return found;
}

static bool raw_select_storage(HLSLEmitterContext *ctx, int index) {
    if (!ctx->has_int_temp || !ctx->has_ftoi_temp || !ctx->has_deferred_float ||
        !ctx->has_write_redirect) {
        return false;
    }
    const USILInstruction *select = ctx->program->instructions + index;
    const int mask = select->operands[0].destination_mask;
    if (ctx->inst_reg_is_scrambled &&
        hlsl_register_is_scrambled(ctx, index + 1, select->operands[0].register_index)) {
        return false;
    }
    for (int operand = 0; operand < 4; ++operand) {
        if (operand == 1) {
            continue;
        }
        const DXBCOperand *value = select->operands + operand;
        if (!hlsl_scalar_register(ctx, value) || value->type != OPERAND_TYPE_TEMP) {
            return false;
        }
        for (int lane = 0; lane < 4; ++lane) {
            if (!(mask & (16 << lane))) {
                continue;
            }
            const int component = operand ? usil_operand_source_component(value, lane) : lane;
            if (component < 0 || component > 3 ||
                ctx->has_write_redirect[value->register_index][component]) {
                return false;
            }
        }
        if (hlsl_operand_backing_storage(ctx, value, mask, operand == 0) !=
                HLSL_BACKING_STORAGE_UINT ||
            (ctx->inst_reg_is_scrambled &&
                hlsl_register_is_scrambled(ctx, index, value->register_index))) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_reverses_unit_pair(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 1 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MOVC, 4, 2, -1)) {
        return false;
    }
    const USILInstruction *select = ctx->program->instructions + index;
    if (!buffer_scalar(ctx, select->operands + 1)) {
        return false;
    }
    if (!raw_select_storage(ctx, index)) {
        return false;
    }
    HLSLScalarValue selected[PRODUCT_COMPONENTS];
    HLSLScalarValue fallback[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 2, selected) || !values(ctx, index, 3, fallback) ||
        selected[0].variable < 0 || selected[1].variable < 0 ||
        selected[0].component <= selected[1].component ||
        hlsl_scalar_equal(fallback, fallback + 1)) {
        return false;
    }
    const int unit = ctx->ssa.ssa_var_defs[selected[0].variable];
    const int value = ctx->ssa.ssa_var_defs[selected[1].variable];
    const int block = ctx->cfg.instruction_block[index];
    return unit >= 0 && unit < index && index - unit <= 16 && value >= 0 && value < index &&
           index - value <= 16 && block >= 0 && ctx->cfg.instruction_block[unit] == block &&
           ctx->cfg.instruction_block[value] == block && shape(ctx, unit, USIL_OP_MOV, 2, 1, -1) &&
           literal_bits(ctx->program->instructions[unit].operands + 1, UINT32_C(0x3f800000)) &&
           shape(ctx, value, USIL_OP_MOVC, 4, 1, -1);
}

bool hlsl_product_order_rotates_buffer_select(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 3 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MOVC, 4, 3, -1) ||
        !raw_select_storage(ctx, index)) {
        return false;
    }
    const USILInstruction *select = ctx->program->instructions + index;
    const DXBCOperand *condition = select->operands + 1;
    const int block = ctx->cfg.instruction_block[index];
    if (select->operands[0].destination_mask != 112 || block < 0 ||
        condition->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, condition) ||
        !is_replicate_swizzle(condition) ||
        condition->register_index == select->operands[0].register_index) {
        return false;
    }
    HLSLScalarValue selected[PRODUCT_COMPONENTS];
    HLSLScalarValue fallback[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 2, selected) || !values(ctx, index, 3, fallback)) {
        return false;
    }
    int definitions[PRODUCT_COMPONENTS];
    const int first_component = selected[1].component;
    if (first_component < 0 || first_component > 1) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (selected[lane].component != first_component + (lane + 2) % PRODUCT_COMPONENTS ||
            fallback[lane].component != lane || fallback[lane].variable < 0) {
            return false;
        }
        definitions[lane] = ctx->ssa.ssa_var_defs[fallback[lane].variable];
        if (definitions[lane] < 0 || definitions[lane] >= index || index - definitions[lane] > 16 ||
            !shape(ctx, definitions[lane], USIL_OP_MOV, 2, 1, -1) ||
            ctx->cfg.instruction_block[definitions[lane]] != block) {
            return false;
        }
    }
    const DXBCOperand *first = ctx->program->instructions[definitions[1]].operands + 1;
    if (!buffer_scalar(ctx, first)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        const int row = (lane + 2) % PRODUCT_COMPONENTS;
        const USILInstruction *load = ctx->program->instructions + definitions[lane];
        const DXBCOperand *source = load->operands + 1;
        if (load->operands[0].register_index != fallback[lane].operand.register_index ||
            load->operands[0].destination_mask != (16 << lane) || !buffer_scalar(ctx, source) ||
            source->register_index != first->register_index ||
            source->rel_offset0 - row != first->rel_offset0 ||
            source->swizzle[0] != first->swizzle[0]) {
            return false;
        }
    }
    return true;
}

static bool vector_exports_at(
    HLSLEmitterContext *ctx, int index, int offset, HLSLVectorExportPair *order) {
    if (!order || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps ||
        !ctx->cfg.instruction_flow || index < 0 ||
        index >= ctx->program->instruction_count - offset ||
        !shape(ctx, index, USIL_OP_MOVC, 4, 3, -1) ||
        !shape(ctx, index + offset, USIL_OP_MOVC, 4, 3, -1) || !raw_select_storage(ctx, index) ||
        !raw_select_storage(ctx, index + offset)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *first_condition = code[0].operands + 1;
    const DXBCOperand *second_condition = code[offset].operands + 1;
    const int first = code[0].operands[0].register_index;
    const int second = code[offset].operands[0].register_index;
    if (first <= second || code[0].operands[0].destination_mask != 112 ||
        code[offset].operands[0].destination_mask != 112 || !buffer_scalar(ctx, first_condition) ||
        !buffer_scalar(ctx, second_condition) ||
        first_condition->register_index != second_condition->register_index ||
        (offset == 1 && (first_condition->rel_offset0 != second_condition->rel_offset0 ||
                            first_condition->swizzle[0] == second_condition->swizzle[0]))) {
        return false;
    }
    const int branch = ctx->cfg.instruction_flow[index].parent;
    HLSLIfRegion region;
    if (branch < 0 || !hlsl_cfg_if_region(ctx, branch, &region) ||
        region.else_instruction <= index + offset || region.end_instruction - branch > 256 ||
        ctx->cfg.instruction_flow[index + offset].parent != branch) {
        return false;
    }
    HLSLScalarValue selected[2][PRODUCT_COMPONENTS];
    HLSLScalarValue base[2][PRODUCT_COMPONENTS];
    if (!values(ctx, index, 2, selected[0]) || !values(ctx, index + offset, 2, selected[1]) ||
        !values(ctx, index, 3, base[0]) || !values(ctx, index + offset, 3, base[1]) ||
        !equal(selected[0], selected[1], 3) || !equal(base[0], base[1], 3)) {
        return false;
    }
    if (offset == 2) {
        const DXBCOperand *middle = code[1].operands + 1;
        HLSLScalarValue middle_selected[PRODUCT_COMPONENTS];
        HLSLScalarValue middle_base[PRODUCT_COMPONENTS];
        if (!shape(ctx, index + 1, USIL_OP_MOVC, 4, 3, -1) || !raw_select_storage(ctx, index + 1) ||
            !buffer_scalar(ctx, middle) || ctx->cfg.instruction_flow[index + 1].parent != branch ||
            code[1].operands[0].destination_mask != 112 ||
            code[1].operands[0].register_index == first ||
            code[1].operands[0].register_index == second || first_condition->swizzle[0] != 3 ||
            second_condition->swizzle[0] != 1 || middle->swizzle[0] != 0 ||
            middle->register_index != first_condition->register_index ||
            second_condition->rel_offset0 - 1 != first_condition->rel_offset0 ||
            middle->rel_offset0 != second_condition->rel_offset0 ||
            !values(ctx, index + 1, 2, middle_selected) ||
            !values(ctx, index + 1, 3, middle_base) || !equal(selected[0], middle_selected, 3) ||
            !equal(base[0], middle_base, 3)) {
            return false;
        }
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (selected[0][lane].operand.register_index != second ||
            selected[0][lane].component != lane || base[0][lane].component != lane ||
            base[0][lane].operand.register_index == first ||
            base[0][lane].operand.register_index == second) {
            return false;
        }
    }
    int copies[2] = {-1, -1};
    const int registers[2] = {first, second};
    for (int node = region.else_instruction + 1; node < region.end_instruction; ++node) {
        for (int item = 0; item < 2; ++item) {
            unsigned reads = 0;
            unsigned writes = 0;
            if (!hlsl_compiler_temp_access_masks(ctx->program,
                    ctx->program->instructions + node,
                    registers[item],
                    &reads,
                    &writes) ||
                (reads & 7u)) {
                return false;
            }
            if (!(writes & 7u)) {
                continue;
            }
            HLSLScalarValue copied[PRODUCT_COMPONENTS];
            if (copies[item] >= 0 || writes != 7u || !shape(ctx, node, USIL_OP_MOV, 2, 3, -1) ||
                !values(ctx, node, 1, copied) || !equal(base[0], copied, 3)) {
                return false;
            }
            copies[item] = node;
        }
    }
    if (copies[0] < 0 || copies[1] <= copies[0]) {
        return false;
    }
    *order = (HLSLVectorExportPair){.first = first, .second = second};
    return true;
}

bool hlsl_product_order_vector_exports(
    HLSLEmitterContext *ctx, int index, HLSLVectorExportPair *order) {
    return vector_exports_at(ctx, index, 1, order) || vector_exports_at(ctx, index, 2, order);
}

static bool source_is(
    HLSLEmitterContext *ctx, int index, int operand, const HLSLScalarValue *expected, int width) {
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    return values(ctx, index, operand, input) && equal(input, expected, width);
}

static bool condition_is(HLSLEmitterContext *ctx, int index, const HLSLScalarValue *expected) {
    HLSLScalarValue input[PRODUCT_COMPONENTS];
    return values(ctx, index, 1, input) && hlsl_scalar_equal(input, expected) &&
           hlsl_scalar_equal(input + 1, expected) && hlsl_scalar_equal(input + 2, expected);
}

static bool mode_sum(HLSLEmitterContext *ctx,
    int index,
    const HLSLScalarValue left[PRODUCT_COMPONENTS],
    const HLSLScalarValue right[PRODUCT_COMPONENTS]) {
    if (shape(ctx, index, USIL_OP_ADD, 3, 3, -1)) {
        return source_is(ctx, index, 1, left, 3) && source_is(ctx, index, 2, right, 3);
    }
    if (!shape(ctx, index, USIL_OP_MAD, 4, 3, -1) || left[0].variable < 0 ||
        !source_is(ctx, index, 3, right, 3)) {
        return false;
    }
    const int product = ctx->ssa.ssa_var_defs[left[0].variable];
    HLSLScalarValue output[PRODUCT_COMPONENTS];
    HLSLScalarValue first[2][PRODUCT_COMPONENTS];
    HLSLScalarValue second[2][PRODUCT_COMPONENTS];
    return product >= 0 && product < index && index - product <= 16 &&
           ctx->cfg.instruction_block[product] == ctx->cfg.instruction_block[index] &&
           shape(ctx, product, USIL_OP_MUL, 3, 3, -1) && destinations(ctx, product, output) &&
           equal(output, left, 3) && values(ctx, product, 1, first[0]) &&
           values(ctx, product, 2, second[0]) && values(ctx, index, 1, first[1]) &&
           values(ctx, index, 2, second[1]) &&
           ((equal(first[0], first[1], 3) && equal(second[0], second[1], 3)) ||
               (equal(first[0], second[1], 3) && equal(second[0], first[1], 3)));
}

bool hlsl_product_order_reverses_mode_blend(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index >= ctx->program->instruction_count) {
        return false;
    }
    const USILOpcode opcode = ctx->program->instructions[index].opcode;
    const int start = opcode == USIL_OP_ADD   ? index
                      : opcode == USIL_OP_MUL ? index - 1
                      : opcode == USIL_OP_MAX ? index - 5
                                              : -1;
    if (start < 0 || start > ctx->program->instruction_count - 10 ||
        !shape(ctx, start + 1, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    static const USILOpcode opcodes[] = {USIL_OP_IEQ,
        USIL_OP_MOVC,
        USIL_OP_MAD,
        USIL_OP_MAX,
        USIL_OP_MOVC,
        USIL_OP_MOVC,
        USIL_OP_ADD,
        USIL_OP_MAD};
    static const int counts[] = {3, 4, 4, 3, 4, 4, 3, 4};
    const int block = ctx->cfg.instruction_block[start];
    HLSLScalarValue output[10][PRODUCT_COMPONENTS];
    for (int offset = 0; offset < 10; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[start + offset] != block ||
            (offset >= 2 && !shape(ctx,
                                start + offset,
                                opcodes[offset - 2],
                                counts[offset - 2],
                                3,
                                offset == 4 || offset == 8 ? 1 : -1)) ||
            !destinations(ctx, start + offset, output[offset])) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + start;
    const DXBCOperand *modes = code[2].operands + 2;
    const int mode_mask = code[2].operands[0].destination_mask;
    const int first_mode = mode_mask == 112 ? 0 : mode_mask == 224 ? 1 : -1;
    if (first_mode < 0 || !buffer_scalar(ctx, code[2].operands + 1) ||
        modes->type != OPERAND_TYPE_IMMEDIATE32 || modes->register_index_dim ||
        modes->imm_value_count != 4 || modes->immediate_word_count != 4) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        const unsigned expected =
            lane >= first_mode && lane < first_mode + 3 ? (unsigned)(lane - first_mode) + 1u : 0u;
        if (modes->imm_values[lane] != expected || modes->immediate_words[lane] != expected ||
            usil_operand_source_component(modes, lane) != lane) {
            return false;
        }
    }
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    if (!values(ctx, start + 1, 1, left) || !values(ctx, start + 1, 2, right) ||
        equal(left, right, 3)) {
        return false;
    }
    if (opcode == USIL_OP_MAX && source_is(ctx, start + 3, 3, right, 3)) {
        for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
            const HLSLScalarValue value = left[lane];
            left[lane] = right[lane];
            right[lane] = value;
        }
    }
    if (!mode_sum(ctx, start, left, right)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (left[lane].operand.type != OPERAND_TYPE_TEMP ||
            right[lane].operand.type != OPERAND_TYPE_TEMP || left[lane].variable < 0 ||
            right[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[left[lane].variable] == HLSL_DEFINITION_UNKNOWN ||
            ctx->ssa.ssa_var_defs[right[lane].variable] == HLSL_DEFINITION_UNKNOWN) {
            return false;
        }
    }
    return condition_is(ctx, start + 3, output[2]) && source_is(ctx, start + 3, 2, output[0], 3) &&
           source_is(ctx, start + 3, 3, left, 3) && source_is(ctx, start + 4, 1, right, 3) &&
           source_is(ctx, start + 4, 2, left, 3) && source_is(ctx, start + 4, 3, output[0], 3) &&
           source_is(ctx, start + 5, 1, right, 3) && source_is(ctx, start + 5, 2, output[4], 3) &&
           condition_is(ctx, start + 6, output[2] + 1) &&
           source_is(ctx, start + 6, 2, output[5], 3) &&
           source_is(ctx, start + 6, 3, output[3], 3) &&
           condition_is(ctx, start + 7, output[2] + 2) &&
           source_is(ctx, start + 7, 2, output[1], 3) &&
           source_is(ctx, start + 7, 3, output[6], 3) && source_is(ctx, start + 8, 1, right, 3) &&
           source_is(ctx, start + 8, 2, output[7], 3) && values(ctx, start + 9, 1, weight) &&
           source_is(ctx, start + 9, 2, output[8], 3) && source_is(ctx, start + 9, 3, right, 3);
}

static bool selection_copy_origin(HLSLEmitterContext *ctx, int first, HLSLScalarValue *value) {
    for (unsigned copies = 0; copies < 4; ++copies) {
        if (value->variable < 0) {
            return false;
        }
        const int definition = ctx->ssa.ssa_var_defs[value->variable];
        if (definition < first) {
            return definition != HLSL_DEFINITION_UNKNOWN;
        }
        const USILInstruction *copy = ctx->program->instructions + definition;
        const int width = get_mask_component_count(copy->operands[0].destination_mask);
        if (ctx->cfg.instruction_block[definition] != ctx->cfg.instruction_block[first] ||
            !shape(ctx, definition, USIL_OP_MOV, 2, width, -1) ||
            !hlsl_scalar_value(ctx, definition, 1, value->component, value)) {
            return false;
        }
    }
    return false;
}

bool hlsl_product_order_reverses_chroma_minimum(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 4 ||
        index > ctx->program->instruction_count - 3 ||
        !shape(ctx, index - 4, USIL_OP_LT, 3, 1, -1) ||
        !shape(ctx, index - 3, USIL_OP_MOV, 2, 3, -1) ||
        !shape(ctx, index - 2, USIL_OP_MOV, 2, 3, -1) ||
        !shape(ctx, index - 1, USIL_OP_MOVC, 4, 4, -1) ||
        !shape(ctx, index, USIL_OP_MIN, 3, 1, -1) || !shape(ctx, index + 1, USIL_OP_ADD, 3, 1, 1) ||
        !shape(ctx, index + 2, USIL_OP_ADD, 3, 1, 1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 4; node <= index + 2; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    HLSLScalarValue comparison[PRODUCT_COMPONENTS];
    HLSLScalarValue lesser[PRODUCT_COMPONENTS];
    HLSLScalarValue greater[PRODUCT_COMPONENTS];
    HLSLScalarValue selected[4];
    HLSLScalarValue choices[2][4];
    if (!destinations(ctx, index - 4, comparison) || !values(ctx, index - 4, 1, lesser) ||
        !values(ctx, index - 4, 2, greater)) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        HLSLScalarValue condition;
        if (!lane_destination(ctx, index - 1, lane, selected + lane) ||
            !hlsl_scalar_value(ctx, index - 1, 1, lane, &condition) ||
            !hlsl_scalar_equal(&condition, comparison) ||
            !hlsl_scalar_value(ctx, index - 1, 2, lane, choices[0] + lane) ||
            !hlsl_scalar_value(ctx, index - 1, 3, lane, choices[1] + lane) ||
            !selection_copy_origin(ctx, index - 3, choices[0] + lane) ||
            !selection_copy_origin(ctx, index - 3, choices[1] + lane)) {
            return false;
        }
    }
    HLSLScalarValue minimum[PRODUCT_COMPONENTS];
    return hlsl_scalar_equal(choices[0], greater) && hlsl_scalar_equal(choices[0] + 3, lesser) &&
           hlsl_scalar_equal(choices[1], lesser) && hlsl_scalar_equal(choices[1] + 3, greater) &&
           hlsl_scalar_equal(choices[0] + 1, choices[1] + 1) &&
           source_is(ctx, index, 1, selected + 1, 1) && source_is(ctx, index, 2, selected + 3, 1) &&
           destinations(ctx, index, minimum) && source_is(ctx, index + 1, 1, minimum, 1) &&
           source_is(ctx, index + 1, 2, selected, 1) &&
           source_is(ctx, index + 2, 1, selected + 1, 1) &&
           source_is(ctx, index + 2, 2, selected + 3, 1);
}

bool hlsl_product_order_reverses_directional_response(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 2 ||
        index > ctx->program->instruction_count - 2 ||
        !shape(ctx, index - 2, USIL_OP_MAD, 4, 1, 3) ||
        !shape(ctx, index - 1, USIL_OP_MAD, 4, 1, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, index + 1, USIL_OP_MUL, 3, 1, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int block = ctx->cfg.instruction_block[index];
    for (int node = index - 2; node <= index + 1; ++node) {
        if (block < 0 || ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    HLSLScalarValue range[PRODUCT_COMPONENTS];
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, range) || !values(ctx, index, 2, base) || range[0].variable < 0 ||
        base[0].variable < 0 ||
        code[0].operands[0].register_index != base[0].operand.register_index ||
        code[0].operands[0].destination_mask != (16 << base[0].component) ||
        !buffer_scalar(ctx, code[-1].operands + 1) || !buffer_scalar(ctx, code[1].operands + 2) ||
        code[-1].operands[1].register_index != code[1].operands[2].register_index ||
        code[-1].operands[1].rel_offset0 != code[1].operands[2].rel_offset0 ||
        code[-1].operands[1].swizzle[0] != code[1].operands[2].swizzle[0]) {
        return false;
    }
    const int range_definition = ctx->ssa.ssa_var_defs[range[0].variable];
    const int base_definition = ctx->ssa.ssa_var_defs[base[0].variable];
    return range_definition >= 0 && range_definition < index - 2 &&
           index - range_definition <= 32 &&
           ctx->cfg.instruction_block[range_definition] == block &&
           shape_with_saturation(ctx, range_definition, USIL_OP_DIV, 3, 1, -1, true) &&
           base_definition >= 0 && base_definition < index - 2 && index - base_definition <= 32 &&
           ctx->cfg.instruction_block[base_definition] == block &&
           shape(ctx, base_definition, USIL_OP_MOVC, 4, 1, -1) &&
           literal_bits(ctx->program->instructions[base_definition].operands + 2, 0) &&
           source_is(ctx, index - 2, 1, base, 1) && source_is(ctx, index - 2, 3, base, 1) &&
           destinations(ctx, index - 2, difference) &&
           source_is(ctx, index - 1, 2, difference, 1) && source_is(ctx, index - 1, 3, base, 1) &&
           destinations(ctx, index, product) && source_is(ctx, index + 1, 1, product, 1);
}

bool hlsl_product_order_reverses_packed_color_response(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 0 ||
        index > ctx->program->instruction_count - 3 || !shape(ctx, index, USIL_OP_MUL, 3, 3, -1) ||
        !shape(ctx, index + 1, USIL_OP_MAD, 4, 3, 3) ||
        !shape(ctx, index + 2, USIL_OP_MAD, 4, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *destination = code[0].operands;
    const int block = ctx->cfg.instruction_block[index];
    if (block < 0 || ctx->cfg.instruction_block[index + 1] != block ||
        ctx->cfg.instruction_block[index + 2] != block ||
        !is_mask_non_contiguous(destination->destination_mask) ||
        code[1].operands[0].destination_mask != 112 ||
        code[2].operands[0].register_index != destination->register_index ||
        code[2].operands[0].destination_mask != destination->destination_mask ||
        !buffer_scalar(ctx, code[2].operands + 1)) {
        return false;
    }
    HLSLScalarValue incoming[PRODUCT_COMPONENTS];
    HLSLScalarValue factor[PRODUCT_COMPONENTS];
    HLSLScalarValue product[PRODUCT_COMPONENTS];
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, incoming) || !values(ctx, index, 2, factor) ||
        !destinations(ctx, index, product) || !destinations(ctx, index + 1, difference)) {
        return false;
    }
    int next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination->destination_mask & (16 << lane))) {
            continue;
        }
        if (incoming[next].operand.type != OPERAND_TYPE_TEMP ||
            incoming[next].operand.register_index != destination->register_index ||
            incoming[next].component != lane || incoming[next].variable < 0 ||
            ctx->ssa.ssa_var_defs[incoming[next].variable] == HLSL_DEFINITION_UNKNOWN ||
            factor[next].operand.type != OPERAND_TYPE_TEMP || factor[next].component != next ||
            factor[next].variable < 0 ||
            ctx->ssa.ssa_var_defs[factor[next].variable] == HLSL_DEFINITION_UNKNOWN) {
            return false;
        }
        ++next;
    }
    HLSLScalarValue color[PRODUCT_COMPONENTS];
    return source_is(ctx, index + 1, 1, product, 3) && values(ctx, index + 1, 2, color) &&
           source_is(ctx, index + 1, 3, product, 3) &&
           source_is(ctx, index + 2, 2, difference, 3) && source_is(ctx, index + 2, 3, product, 3);
}

static bool absolute_scale_remainder(
    HLSLEmitterContext *ctx, int index, const HLSLScalarValue *scale) {
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *constant = instruction->operands + 2;
    const int lane = instruction->operands[0].destination_mask;
    if (instruction->opcode != USIL_OP_ADD || instruction->operand_count != 3 ||
        !instruction->saturate || instruction->precise_mask ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index] ||
        instruction->operands[0].type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, instruction->operands) || (lane & ~240) ||
        get_mask_component_count(lane) != 1 || !hlsl_scalar_modifier(instruction->operands, 0) ||
        !hlsl_scalar_modifier(instruction->operands + 1, 3) || !hlsl_scalar_modifier(constant, 0) ||
        constant->type != OPERAND_TYPE_IMMEDIATE32 || constant->imm_value_count != 1 ||
        constant->immediate_word_count != 1 ||
        constant->imm_values[0] != constant->immediate_words[0] ||
        constant->imm_values[0] >= UINT32_C(0x7f800000)) {
        return false;
    }
    return source_is(ctx, index, 1, scale, 1);
}

static bool raw_value_storage(HLSLEmitterContext *ctx, int index, const DXBCOperand *value) {
    if (!ctx->has_int_temp || !ctx->has_ftoi_temp || !ctx->has_deferred_float ||
        !ctx->has_write_redirect || !hlsl_scalar_register(ctx, value) ||
        value->type != OPERAND_TYPE_TEMP ||
        hlsl_operand_backing_storage(ctx, value, value->destination_mask, true) !=
            HLSL_BACKING_STORAGE_UINT ||
        (ctx->inst_reg_is_scrambled &&
            (hlsl_register_is_scrambled(ctx, index, value->register_index) ||
                hlsl_register_is_scrambled(ctx, index + 1, value->register_index)))) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if ((value->destination_mask & (16 << lane)) &&
            ctx->has_write_redirect[value->register_index][lane]) {
            return false;
        }
    }
    return true;
}

static int single_lane(int mask) {
    for (int lane = 0; lane < 4; ++lane) {
        if (mask == (16 << lane)) {
            return lane;
        }
    }
    return -1;
}

static bool fallback_joined(
    HLSLEmitterContext *ctx, const HLSLIfRegion *region, int branch, int definition) {
    const DXBCOperand *destination = ctx->program->instructions[definition].operands;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination->destination_mask & (16 << lane))) {
            continue;
        }
        int other = -1;
        if (!hlsl_scalar_join_definition(
                ctx, region->join_block, destination->register_index, lane, definition, &other) ||
            other <= branch || other >= region->else_instruction) {
            return false;
        }
    }
    return true;
}

bool hlsl_product_order_fallback_field(HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps ||
        !ctx->cfg.instruction_flow || index < 0 || index >= ctx->program->instruction_count) {
        return false;
    }
    const int edge = ctx->cfg.instruction_flow[index].parent;
    if (edge < 0 || ctx->program->instructions[edge].opcode != USIL_OP_ELSE) {
        return false;
    }
    const int end = ctx->cfg.instruction_flow[edge].end;
    if (end <= index || end >= ctx->program->instruction_count) {
        return false;
    }
    const int branch = ctx->cfg.instruction_flow[end].jump_scope;
    HLSLIfRegion region;
    if (branch < 0 || !hlsl_cfg_if_region(ctx, branch, &region) ||
        region.else_instruction != edge || index <= region.else_instruction ||
        index >= region.end_instruction || region.end_instruction - branch > PRODUCT_SEARCH_LIMIT) {
        return false;
    }
    const int first = region.else_instruction + 1;
    const int count = region.end_instruction - first;
    const USILInstruction *code = ctx->program->instructions + first;
    int selected = -1;
    if ((count == 3 || count == 4) && (index == first || index == first + 1) &&
        shape(ctx, first, USIL_OP_MOV, 2, 3, -1) && shape(ctx, first + 1, USIL_OP_MOV, 2, 1, -1) &&
        shape(ctx, region.end_instruction - 1, USIL_OP_MOV, 2, 1, -1) &&
        code[0].operands[0].destination_mask == 112 &&
        literal_bits(code[count - 1].operands + 1, 0)) {
        int components[PRODUCT_COMPONENTS];
        const DXBCOperand *color = code[0].operands + 1;
        const DXBCOperand *alpha = code[1].operands + 1;
        if (!buffer_components(ctx, color, 112, components) || components[0] != 0 ||
            components[1] != 1 || components[2] != 2 || !buffer_scalar(ctx, alpha) ||
            alpha->register_index != color->register_index ||
            alpha->rel_offset0 != color->rel_offset0 || alpha->swizzle[0] != 3 ||
            (count == 4 && (!shape(ctx, first + 2, USIL_OP_MOV, 2, 3, -1) ||
                               code[2].operands[1].type != OPERAND_TYPE_TEMP))) {
            return false;
        }
        for (int item = 0; item < count; ++item) {
            if (ctx->cfg.instruction_block[first + item] != ctx->cfg.instruction_block[first]) {
                return false;
            }
            for (int previous = 0; previous < item; ++previous) {
                if (code[item].operands[0].register_index ==
                    code[previous].operands[0].register_index) {
                    return false;
                }
            }
        }
        selected = index;
    } else if (count >= 2 && index == region.end_instruction - 1 &&
               shape(ctx, index - 1, USIL_OP_MOV, 2, 1, -1) &&
               shape(ctx, index, USIL_OP_MOV, 2, 3, -1) &&
               ctx->cfg.instruction_block[index - 1] == ctx->cfg.instruction_block[index] &&
               buffer_scalar(ctx, ctx->program->instructions[index - 1].operands + 1) &&
               vector_literal_bits(
                   ctx->program->instructions[index].operands + 1, 112, UINT32_C(0x3f800000)) &&
               ctx->program->instructions[index].operands[0].destination_mask == 112 &&
               ctx->program->instructions[index - 1].operands[0].register_index !=
                   ctx->program->instructions[index].operands[0].register_index) {
        selected = index - 1;
    }
    if (selected < 0 || !fallback_joined(ctx, &region, branch, selected) ||
        !raw_value_storage(ctx, index, ctx->program->instructions[selected].operands)) {
        return false;
    }
    *value = ctx->program->instructions[selected].operands[0];
    return true;
}

bool hlsl_product_order_branch_scale(HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    DXBCOperand cross;
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 3 ||
        index >= ctx->program->instruction_count - 1 ||
        !hlsl_cross_product_join(ctx, index, &cross) ||
        !shape(ctx, index - 2, USIL_OP_MOV, 2, 1, -1) ||
        !shape(ctx, index - 1, USIL_OP_MOV, 2, 1, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *zero = code[-2].operands;
    const DXBCOperand *unit = code[-1].operands;
    if (!literal_bits(code[-2].operands + 1, 0) ||
        !literal_bits(code[-1].operands + 1, UINT32_C(0x3f800000)) ||
        zero->register_index == cross.register_index ||
        unit->register_index == cross.register_index ||
        zero->register_index == unit->register_index || !raw_value_storage(ctx, index, zero) ||
        !raw_value_storage(ctx, index, unit)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index + 1];
    int product = -1;
    int selection = -1;
    const int zero_lane = single_lane(zero->destination_mask);
    const int unit_lane = single_lane(unit->destination_mask);
    if (!hlsl_scalar_join_definition(
            ctx, block, zero->register_index, zero_lane, index - 2, &product) ||
        !hlsl_scalar_join_definition(
            ctx, block, unit->register_index, unit_lane, index - 1, &selection) ||
        product < 1 || product >= selection || selection >= index - 3 ||
        selection - product > PRODUCT_SEARCH_LIMIT ||
        !shape(ctx, product - 1, USIL_OP_SAMPLE, 4, 4, -1) ||
        !shape(ctx, product, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, selection, USIL_OP_MOVC, 4, 1, -1)) {
        return false;
    }
    const int branch = ctx->cfg.instruction_flow[index].jump_scope;
    if (ctx->cfg.instruction_flow[product].parent != branch ||
        ctx->cfg.instruction_flow[selection].parent != branch ||
        ctx->cfg.instruction_block[product - 1] != ctx->cfg.instruction_block[product] ||
        ctx->cfg.instruction_block[selection] != ctx->cfg.instruction_block[product] ||
        !buffer_scalar(ctx, ctx->program->instructions[product].operands + 2) ||
        !buffer_scalar(ctx, ctx->program->instructions[selection].operands + 1) ||
        !literal_bits(ctx->program->instructions[selection].operands + 3, UINT32_C(0x3f800000))) {
        return false;
    }
    HLSLScalarValue sample[PRODUCT_COMPONENTS];
    HLSLScalarValue scale;
    HLSLScalarValue remainder[PRODUCT_COMPONENTS];
    if (!values(ctx, product, 1, sample) || sample[0].variable < 0 ||
        ctx->ssa.ssa_var_defs[sample[0].variable] != product - 1 ||
        !lane_destination(ctx, product, zero_lane, &scale) ||
        !values(ctx, selection, 2, remainder) || remainder[0].variable < 0) {
        return false;
    }
    const int clamped = ctx->ssa.ssa_var_defs[remainder[0].variable];
    if (clamped <= product || clamped >= selection ||
        ctx->cfg.instruction_block[clamped] != ctx->cfg.instruction_block[product] ||
        !absolute_scale_remainder(ctx, clamped, &scale)) {
        return false;
    }
    *value = *zero;
    return true;
}

bool hlsl_product_order_vector_fallbacks(
    HLSLEmitterContext *ctx, int index, HLSLVectorFallbackOrder *order) {
    DXBCOperand scalar;
    DXBCOperand cross;
    if (!order || !hlsl_product_order_branch_scale(ctx, index, &scalar) ||
        !hlsl_cross_product_join(ctx, index, &cross)) {
        return false;
    }
    const int branch = ctx->cfg.instruction_flow[index].jump_scope;
    HLSLIfRegion region;
    if (!hlsl_cfg_if_region(ctx, branch, &region)) {
        return false;
    }
    const int first = region.else_instruction + 1;
    const int count = index - first - 2;
    if (count < 3 || count > HLSL_VECTOR_FALLBACK_LIMIT) {
        return false;
    }
    HLSLVectorFallbackOrder candidate = {.count = (unsigned)count};
    HLSLScalarValue common_base[PRODUCT_COMPONENTS];
    HLSLScalarValue common_selected[PRODUCT_COMPONENTS];
    unsigned copies = 0;
    bool cross_zero = false;
    int minimum = ctx->temp_state_count;
    int maximum = -1;
    for (int item = 0; item < count; ++item) {
        const int node = first + item;
        const USILInstruction *copy = ctx->program->instructions + node;
        const DXBCOperand *destination = copy->operands;
        if (!shape(ctx, node, USIL_OP_MOV, 2, 3, -1) || destination->destination_mask != 112 ||
            !raw_value_storage(ctx, node, destination) ||
            !fallback_joined(ctx, &region, branch, node)) {
            return false;
        }
        const int reg = destination->register_index;
        for (int previous = 0; previous < item; ++previous) {
            if (candidate.registers[previous] == reg) {
                return false;
            }
        }
        candidate.registers[item] = reg;
        minimum = reg < minimum ? reg : minimum;
        maximum = reg > maximum ? reg : maximum;
        if (literal_bits(copy->operands + 1, 0)) {
            cross_zero |= reg == cross.register_index;
            continue;
        }
        int selection = -1;
        for (int lane = 0; lane < 3; ++lane) {
            int other = -1;
            if (!hlsl_scalar_join_definition(ctx, region.join_block, reg, lane, node, &other) ||
                (lane && other != selection)) {
                return false;
            }
            selection = other;
        }
        HLSLScalarValue base[PRODUCT_COMPONENTS];
        HLSLScalarValue selected[PRODUCT_COMPONENTS];
        if (copy->operands[1].type != OPERAND_TYPE_TEMP || !values(ctx, node, 1, base) ||
            !shape(ctx, selection, USIL_OP_MOVC, 4, 3, -1) ||
            !buffer_scalar(ctx, ctx->program->instructions[selection].operands + 1) ||
            !source_is(ctx, selection, 3, base, 3) || !values(ctx, selection, 2, selected) ||
            (copies && (!equal(common_base, base, 3) || !equal(common_selected, selected, 3)))) {
            return false;
        }
        for (int lane = 0; lane < 3; ++lane) {
            common_base[lane] = base[lane];
            common_selected[lane] = selected[lane];
        }
        ++copies;
    }
    if (!cross_zero || copies < 2 || maximum - minimum != count - 1) {
        return false;
    }
    *order = candidate;
    return true;
}

static bool relative_vector_buffer(
    HLSLEmitterContext *ctx, const DXBCOperand *value, int first_lane) {
    const DXBCOperand *index = value->rel_op1;
    if (value->type != OPERAND_TYPE_CONSTANT_BUFFER || value->register_index < 0 ||
        value->register_index_dim != 2 || !value->index_has_immediate[0] ||
        !value->index_has_immediate[1] || value->index_representations[0] ||
        value->index_representations[1] != 3 || value->index_value_exceeds_int[0] ||
        value->index_value_exceeds_int[1] || value->rel_offset0 < 0 ||
        value->index_values[0] != (unsigned)value->register_index ||
        value->index_values[1] != (unsigned)value->rel_offset0 || value->rel_op0 ||
        value->rel_op2 || value->has_neg || value->has_abs || value->min_precision ||
        value->extended_token_count || value->extended_tokens || !index ||
        !hlsl_scalar_modifier(index, 0) || !hlsl_scalar_register(ctx, index) ||
        index->type != OPERAND_TYPE_TEMP || !is_replicate_swizzle(index) || index->swizzle[0] > 3) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (usil_operand_source_component(value, first_lane + lane) != lane) {
            return false;
        }
    }
    int declarations = 0;
    for (int item = 0; item < ctx->program->cbuffer_count; ++item) {
        const USILConstantBuffer *buffer = ctx->program->cbuffers + item;
        if (buffer->reg_idx == value->register_index) {
            if (!buffer->dynamic_indexed || buffer->size <= value->rel_offset0) {
                return false;
            }
            ++declarations;
        }
    }
    return declarations == 1;
}

bool hlsl_product_order_relative_normal(HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 3 ||
        index >= ctx->program->instruction_count || !shape(ctx, index - 2, USIL_OP_DP3, 3, 1, -1) ||
        !shape(ctx, index - 1, USIL_OP_RSQ, 2, 1, -1) ||
        !shape(ctx, index, USIL_OP_MUL, 3, 3, -1)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index - 3;
    const DXBCOperand *delta = code[0].operands;
    const DXBCOperand *position = code[0].operands + 1;
    const int first_lane = delta->destination_mask == 112 ? 0 : 1;
    if (code[0].opcode != USIL_OP_ADD || code[0].operand_count != 3 || code[0].saturate ||
        code[0].precise_mask || code[0].condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        ctx->skip_instruction[index - 3] || delta->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, delta) ||
        (delta->destination_mask != 112 && delta->destination_mask != 224) ||
        !hlsl_scalar_modifier(delta, 0) || position->type != OPERAND_TYPE_INPUT ||
        !hlsl_scalar_register(ctx, position) || !hlsl_scalar_modifier(position, 1) ||
        !relative_vector_buffer(ctx, code[0].operands + 2, first_lane) ||
        code[1].operands[0].register_index != code[2].operands[0].register_index ||
        code[1].operands[0].destination_mask != code[2].operands[0].destination_mask ||
        (code[1].operands[0].register_index == delta->register_index &&
            (code[1].operands[0].destination_mask & delta->destination_mask)) ||
        code[3].operands[0].register_index == delta->register_index ||
        code[3].operands[0].destination_mask != 112 || !raw_value_storage(ctx, index, delta)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    for (int offset = 0; offset < 4; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index - 3 + offset] != block) {
            return false;
        }
    }
    HLSLScalarValue difference[PRODUCT_COMPONENTS];
    HLSLScalarValue dot[PRODUCT_COMPONENTS];
    HLSLScalarValue reciprocal[PRODUCT_COMPONENTS];
    HLSLScalarValue left[PRODUCT_COMPONENTS];
    HLSLScalarValue right[PRODUCT_COMPONENTS];
    if (!destinations(ctx, index - 3, difference) || !squared_vector(ctx, index - 2, difference) ||
        !destinations(ctx, index - 2, dot) || !source_is(ctx, index - 1, 1, dot, 1) ||
        !destinations(ctx, index - 1, reciprocal) || !values(ctx, index, 1, left) ||
        !values(ctx, index, 2, right)) {
        return false;
    }
    const HLSLScalarValue *factor = equal(left, difference, 3)    ? right
                                    : equal(right, difference, 3) ? left
                                                                  : NULL;
    if (!factor) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (usil_operand_source_component(position, first_lane + lane) != lane ||
            !hlsl_scalar_equal(factor + lane, reciprocal)) {
            return false;
        }
    }
    *value = *delta;
    return true;
}

typedef struct {
    int first;
    int products;
    bool paired_lanes;
    bool packed_coefficients;
    HLSLScalarValue bases[2];
    HLSLScalarValue coefficients[4];
} EllipticPacket;

static bool dot_input(HLSLEmitterContext *ctx, int index, int operand, HLSLScalarValue output[3]) {
    for (int lane = 0; lane < 3; ++lane) {
        if (!hlsl_scalar_value(ctx, index, operand, lane, output + lane)) {
            return false;
        }
    }
    return true;
}

static bool elliptic_coefficients(HLSLEmitterContext *ctx, int first, EllipticPacket *packet) {
    if (first < 0 || first > ctx->program->instruction_count - 4) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + first;
    const int block = ctx->cfg.instruction_block[first];
    HLSLScalarValue bases[4][PRODUCT_COMPONENTS];
    HLSLScalarValue output[4][PRODUCT_COMPONENTS];
    for (int item = 0; item < 4; ++item) {
        if (block < 0 || ctx->cfg.instruction_block[first + item] != block ||
            !shape(ctx, first + item, USIL_OP_MUL, 3, 1, -1) ||
            !buffer_scalar(ctx, code[item].operands + 2) ||
            !values(ctx, first + item, 1, bases[item]) || bases[item][0].variable < 0 ||
            ctx->ssa.ssa_var_defs[bases[item][0].variable] == HLSL_DEFINITION_UNKNOWN ||
            !destinations(ctx, first + item, output[item])) {
            return false;
        }
    }
    const DXBCOperand *widths[4] = {
        code[0].operands + 2, code[1].operands + 2, code[2].operands + 2, code[3].operands + 2};
    if (widths[0]->register_index != widths[1]->register_index ||
        widths[0]->register_index != widths[2]->register_index ||
        widths[0]->register_index != widths[3]->register_index ||
        widths[0]->rel_offset0 != widths[1]->rel_offset0 ||
        widths[0]->swizzle[0] == widths[1]->swizzle[0] ||
        widths[2]->rel_offset0 <= widths[1]->rel_offset0 ||
        widths[3]->rel_offset0 <= widths[2]->rel_offset0 ||
        !hlsl_scalar_equal(bases[0], bases[2]) || !hlsl_scalar_equal(bases[1], bases[3]) ||
        hlsl_scalar_equal(bases[0], bases[1]) || bases[0][0].operand.type != OPERAND_TYPE_TEMP ||
        bases[1][0].operand.type != OPERAND_TYPE_TEMP) {
        return false;
    }
    const int reg = output[0][0].operand.register_index;
    bool packed = true;
    for (int item = 0; item < 3; ++item) {
        if (output[item][0].operand.register_index != reg || output[item][0].component != item ||
            reg == bases[0][0].operand.register_index ||
            reg == bases[1][0].operand.register_index) {
            packed = false;
        }
    }
    if (!packed && (output[0][0].operand.register_index == output[1][0].operand.register_index ||
                       output[0][0].operand.register_index == bases[0][0].operand.register_index ||
                       output[0][0].operand.register_index == bases[1][0].operand.register_index ||
                       output[1][0].operand.register_index == bases[0][0].operand.register_index ||
                       output[1][0].operand.register_index == bases[1][0].operand.register_index ||
                       output[2][0].operand.register_index != bases[0][0].operand.register_index ||
                       output[2][0].component != bases[0][0].component)) {
        return false;
    }
    if (output[3][0].operand.register_index != bases[1][0].operand.register_index ||
        output[3][0].component != bases[1][0].component) {
        return false;
    }
    *packet = (EllipticPacket){.first = first,
        .products = -1,
        .packed_coefficients = packed,
        .bases = {bases[0][0], bases[1][0]},
        .coefficients = {output[0][0], output[1][0], output[2][0], output[3][0]}};
    return true;
}

static bool elliptic_products(HLSLEmitterContext *ctx, int first, EllipticPacket *packet) {
    if (first < 4 || first > ctx->program->instruction_count - 11) {
        return false;
    }
    const bool paired = shape(ctx, first + 2, USIL_OP_MUL, 3, 2, -1);
    const int extra = paired ? 0 : 1;
    const int count = 11 + extra;
    if (first > ctx->program->instruction_count - count) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[first];
    HLSLScalarValue output[12][PRODUCT_COMPONENTS];
    for (int item = 0; item < count; ++item) {
        const USILOpcode opcode = item == 7 + extra || item == 9 + extra    ? USIL_OP_DP3
                                  : item == 8 + extra || item == 10 + extra ? USIL_OP_DIV
                                                                            : USIL_OP_MUL;
        if (block < 0 || ctx->cfg.instruction_block[first + item] != block ||
            !shape(ctx, first + item, opcode, 3, paired && item == 2 ? 2 : 1, -1) ||
            !destinations(ctx, first + item, output[item])) {
            return false;
        }
    }
    HLSLScalarValue dots[4];
    HLSLScalarValue direction[PRODUCT_COMPONENTS];
    for (int item = 0; item < 4; ++item) {
        HLSLScalarValue current[PRODUCT_COMPONENTS];
        HLSLScalarValue result[PRODUCT_COMPONENTS];
        const int node = first - 4 + item;
        if (ctx->cfg.instruction_block[node] != block || !shape(ctx, node, USIL_OP_DP3, 3, 1, -1) ||
            !destinations(ctx, node, result) || !dot_input(ctx, node, 2, current) ||
            (item && !equal(current, direction, 3))) {
            return false;
        }
        if (!item) {
            for (int lane = 0; lane < 3; ++lane) {
                direction[lane] = current[lane];
            }
        }
        dots[item] = result[0];
    }
    const HLSLScalarValue *coeff = packet->coefficients;
    HLSLScalarValue pair[PRODUCT_COMPONENTS];
    const bool first_axes =
        paired
            ? values(ctx, first + 2, 1, pair) && hlsl_scalar_equal(pair, coeff + 1) &&
                  hlsl_scalar_equal(pair + 1, coeff) && source_is(ctx, first + 2, 2, dots, 2)
            : source_is(ctx, first + 2, 1, coeff + 1, 1) && source_is(ctx, first + 2, 2, dots, 1) &&
                  source_is(ctx, first + 3, 1, coeff, 1) &&
                  source_is(ctx, first + 3, 2, dots + 1, 1);
    HLSLScalarValue weight[2][PRODUCT_COMPONENTS];
    if (!first_axes ||
        !source_is(ctx, first, 1, coeff + (packet->packed_coefficients ? 1 : 0), 1) ||
        !source_is(ctx, first, 2, coeff + (packet->packed_coefficients ? 0 : 1), 1) ||
        !source_is(ctx, first + 1, 1, coeff + 3, 1) ||
        !source_is(ctx, first + 1, 2, coeff + 2, 1) ||
        !source_is(ctx, first + 3 + extra, 2, output[0], 1) ||
        !source_is(ctx, first + 4 + extra, 1, coeff + 3, 1) ||
        !source_is(ctx, first + 4 + extra, 2, dots + 2, 1) ||
        !source_is(ctx, first + 5 + extra, 1, coeff + 2, 1) ||
        !source_is(ctx, first + 5 + extra, 2, dots + 3, 1) ||
        !source_is(ctx, first + 6 + extra, 2, output[1], 1) ||
        !values(ctx, first + 3 + extra, 1, weight[0]) ||
        !values(ctx, first + 6 + extra, 1, weight[1]) || !hlsl_scalar_equal(weight[0], weight[1])) {
        return false;
    }
    HLSLScalarValue vectors[2][PRODUCT_COMPONENTS] = {
        {output[2][0], paired ? output[2][1] : output[3][0], output[3 + extra][0]},
        {output[4 + extra][0], output[5 + extra][0], output[6 + extra][0]}};
    if (!squared_vector(ctx, first + 7 + extra, vectors[0]) ||
        !source_is(ctx, first + 8 + extra, 1, output[0], 1) ||
        !source_is(ctx, first + 8 + extra, 2, output[7 + extra], 1) ||
        !squared_vector(ctx, first + 9 + extra, vectors[1]) ||
        !source_is(ctx, first + 10 + extra, 1, output[1], 1) ||
        !source_is(ctx, first + 10 + extra, 2, output[9 + extra], 1)) {
        return false;
    }
    packet->paired_lanes = paired;
    return true;
}

static bool elliptic_packet(HLSLEmitterContext *ctx, int first, EllipticPacket *packet) {
    EllipticPacket candidate;
    if (!elliptic_coefficients(ctx, first, &candidate)) {
        return false;
    }
    const int last = ctx->program->instruction_count - 11;
    for (int node = first + 4; node <= last && node - first <= 64; ++node) {
        if (ctx->cfg.instruction_block[node] != ctx->cfg.instruction_block[first]) {
            break;
        }
        if (elliptic_products(ctx, node, &candidate)) {
            candidate.products = node;
            *packet = candidate;
            return true;
        }
    }
    return false;
}

bool hlsl_product_order_elliptic_coefficient(
    HLSLEmitterContext *ctx, int index, DXBCOperand *value) {
    EllipticPacket packet;
    if (!value || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 1 ||
        index >= ctx->program->instruction_count || !elliptic_packet(ctx, index - 1, &packet) ||
        !packet.paired_lanes || !packet.packed_coefficients) {
        return false;
    }
    const DXBCOperand *coefficient = ctx->program->instructions[index - 1].operands;
    if (!raw_value_storage(ctx, index, coefficient)) {
        return false;
    }
    *value = *coefficient;
    return true;
}

static bool elliptic_axis_product(HLSLEmitterContext *ctx, int index) {
    if (index < 0 || index > ctx->program->instruction_count - 9 ||
        !shape(ctx, index, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, index + 1, USIL_OP_MUL, 3, 1, -1) ||
        !shape(ctx, index + 2, USIL_OP_DP3, 3, 1, -1) ||
        !shape(ctx, index + 3, USIL_OP_SQRT, 2, 1, -1) ||
        !shape(ctx, index + 4, USIL_OP_MUL, 3, 1, -1)) {
        return false;
    }
    EllipticPacket packet;
    if (!elliptic_packet(ctx, index + 5, &packet) || !packet.packed_coefficients) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + index;
    const int reg = code[0].operands[0].register_index;
    const int block = ctx->cfg.instruction_block[index];
    if (code[0].operands[0].destination_mask != 16 || code[1].operands[0].register_index != reg ||
        code[1].operands[0].destination_mask != 32 ||
        ctx->cfg.instruction_block[index + 5] != block) {
        return false;
    }
    for (int offset = 0; offset < 5; ++offset) {
        if (block < 0 || ctx->cfg.instruction_block[index + offset] != block) {
            return false;
        }
    }
    HLSLScalarValue dot[2][PRODUCT_COMPONENTS];
    HLSLScalarValue clamp[2][PRODUCT_COMPONENTS];
    HLSLScalarValue vector[PRODUCT_COMPONENTS];
    HLSLScalarValue output[PRODUCT_COMPONENTS];
    HLSLScalarValue root[PRODUCT_COMPONENTS];
    HLSLScalarValue length[PRODUCT_COMPONENTS];
    if (!values(ctx, index, 1, dot[0]) || !values(ctx, index + 1, 2, dot[1]) ||
        !values(ctx, index, 2, clamp[0]) || !values(ctx, index + 1, 1, clamp[1]) ||
        !hlsl_scalar_equal(clamp[0], packet.bases) ||
        !hlsl_scalar_equal(clamp[1], packet.bases + 1) || !destinations(ctx, index, output) ||
        !destinations(ctx, index + 1, root)) {
        return false;
    }
    vector[0] = output[0];
    vector[1] = root[0];
    if (!hlsl_scalar_value(ctx, index + 2, 1, 2, vector + 2) ||
        vector[2].operand.register_index != reg || vector[2].component != 2 ||
        !squared_vector(ctx, index + 2, vector) || !destinations(ctx, index + 2, length) ||
        !source_is(ctx, index + 3, 1, length, 1) || !destinations(ctx, index + 3, root) ||
        !source_is(ctx, index + 4, 1, root, 1)) {
        return false;
    }
    HLSLScalarValue common[PRODUCT_COMPONENTS];
    const DXBCOperand *first_direction = NULL;
    uint32_t lower_bound = 0;
    for (int item = 0; item < 2; ++item) {
        if (dot[item][0].variable < 0 || clamp[item][0].variable < 0) {
            return false;
        }
        const int projection = ctx->ssa.ssa_var_defs[dot[item][0].variable];
        const int minimum = ctx->ssa.ssa_var_defs[clamp[item][0].variable];
        HLSLScalarValue direction[PRODUCT_COMPONENTS];
        if (projection < 0 || projection >= index || minimum < 0 || minimum >= index ||
            index - projection > 32 || index - minimum > 32 ||
            ctx->cfg.instruction_block[projection] != block ||
            ctx->cfg.instruction_block[minimum] != block ||
            !shape(ctx, projection, USIL_OP_DP3, 3, 1, -1) ||
            !shape(ctx, minimum, USIL_OP_MAX, 3, 1, -1)) {
            return false;
        }
        const DXBCOperand *projection_direction =
            ctx->program->instructions[projection].operands + 2;
        if (projection_direction->type == OPERAND_TYPE_CONSTANT_BUFFER) {
            if (!same_buffer_vector(ctx,
                    projection_direction,
                    112,
                    item ? first_direction : projection_direction,
                    112)) {
                return false;
            }
        } else if (!dot_input(ctx, projection, 2, direction) ||
                   (item && (first_direction->type != projection_direction->type ||
                                !equal(common, direction, 3)))) {
            return false;
        }
        const DXBCOperand *constant = ctx->program->instructions[minimum].operands + 2;
        if (constant->type != OPERAND_TYPE_IMMEDIATE32 || constant->imm_value_count != 1 ||
            constant->immediate_word_count != 1 || !constant->imm_values[0] ||
            constant->imm_values[0] >= UINT32_C(0x3f800000) ||
            constant->imm_values[0] != constant->immediate_words[0] ||
            (item && lower_bound != constant->imm_values[0])) {
            return false;
        }
        lower_bound = constant->imm_values[0];
        first_direction = projection_direction;
        if (projection_direction->type != OPERAND_TYPE_CONSTANT_BUFFER) {
            for (int lane = 0; lane < 3; ++lane) {
                common[lane] = direction[lane];
            }
        }
    }
    return true;
}

bool hlsl_product_order_reverses_vertex_minimum(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || index < 3 ||
        index > ctx->program->instruction_count - 4) {
        return false;
    }
    const int first = index - 3;
    const int block = ctx->cfg.instruction_block[index];
    static const USILOpcode opcodes[] = {
        USIL_OP_MUL, USIL_OP_MAD, USIL_OP_MAD, USIL_OP_MIN, USIL_OP_MUL, USIL_OP_MAD, USIL_OP_MAD};
    HLSLScalarValue output[7][PRODUCT_COMPONENTS];
    for (int item = 0; item < 7; ++item) {
        const int count = opcodes[item] == USIL_OP_MAD ? 4 : 3;
        if (block < 0 || ctx->cfg.instruction_block[first + item] != block ||
            !shape(ctx,
                first + item,
                opcodes[item],
                count,
                3,
                item == 1   ? 1
                : item == 5 ? 3
                            : -1) ||
            !destinations(ctx, first + item, output[item])) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + first;
    HLSLScalarValue base[PRODUCT_COMPONENTS];
    HLSLScalarValue vertex[PRODUCT_COMPONENTS];
    HLSLScalarValue light[PRODUCT_COMPONENTS];
    HLSLScalarValue weight[PRODUCT_COMPONENTS];
    HLSLScalarValue factor[PRODUCT_COMPONENTS];
    HLSLScalarValue cap[PRODUCT_COMPONENTS];
    int components[PRODUCT_COMPONENTS];
    if (!is_mask_non_contiguous(code[3].operands[0].destination_mask) ||
        !values(ctx, first, 1, base) || !values(ctx, first, 2, vertex) ||
        !values(ctx, first + 1, 3, light) || !values(ctx, first + 2, 1, weight) ||
        !values(ctx, first + 4, 1, factor) || !values(ctx, index, 1, cap) ||
        !buffer_components(
            ctx, code[4].operands + 2, code[4].operands[0].destination_mask, components)) {
        return false;
    }
    for (int lane = 0; lane < PRODUCT_COMPONENTS; ++lane) {
        if (base[lane].operand.type != OPERAND_TYPE_TEMP || base[lane].variable < 0 ||
            light[lane].operand.type != OPERAND_TYPE_TEMP || light[lane].variable < 0 ||
            vertex[lane].operand.type != OPERAND_TYPE_INPUT ||
            weight[lane].operand.type != OPERAND_TYPE_INPUT ||
            cap[lane].operand.type != OPERAND_TYPE_TEMP || cap[lane].variable < 0 ||
            cap[lane].component != lane ||
            ctx->ssa.ssa_var_defs[base[lane].variable] == HLSL_DEFINITION_UNKNOWN ||
            ctx->ssa.ssa_var_defs[light[lane].variable] == HLSL_DEFINITION_UNKNOWN ||
            ctx->ssa.ssa_var_defs[cap[lane].variable] == HLSL_DEFINITION_UNKNOWN ||
            factor[lane].operand.type != OPERAND_TYPE_TEMP || factor[lane].variable < 0 ||
            ctx->ssa.ssa_var_defs[factor[lane].variable] == HLSL_DEFINITION_UNKNOWN ||
            !hlsl_scalar_equal(factor, factor + lane) || components[lane] != lane) {
            return false;
        }
    }
    return source_is(ctx, first + 1, 1, base, 3) && source_is(ctx, first + 1, 2, vertex, 3) &&
           source_is(ctx, first + 2, 2, output[1], 3) &&
           source_is(ctx, first + 2, 3, output[0], 3) && source_is(ctx, index, 2, output[2], 3) &&
           source_is(ctx, first + 5, 1, light, 3) && source_is(ctx, first + 5, 2, vertex, 3) &&
           source_is(ctx, first + 5, 3, output[3], 3) &&
           source_is(ctx, first + 6, 1, output[4], 3) &&
           source_is(ctx, first + 6, 2, output[5], 3) && source_is(ctx, first + 6, 3, output[3], 3);
}

bool hlsl_product_order_reverses_threshold_pair(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 6 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MOVC, 4, 2, -1) ||
        !raw_select_storage(ctx, index)) {
        return false;
    }
    const int first = index - 6;
    const int block = ctx->cfg.instruction_block[index];
    static const USILOpcode opcodes[] = {
        USIL_OP_LT, USIL_OP_AND, USIL_OP_MUL, USIL_OP_ADD, USIL_OP_DIV, USIL_OP_ADD};
    HLSLScalarValue output[6][PRODUCT_COMPONENTS];
    for (int item = 0; item < 6; ++item) {
        const int negative = item == 3 ? 2 : item == 4 || item == 5 ? 1 : -1;
        if (block < 0 || ctx->cfg.instruction_block[first + item] != block ||
            !shape_with_modifier(
                ctx, first + item, opcodes[item], 3, 1, negative, item == 4 ? 2u : 1u, item == 4) ||
            !destinations(ctx, first + item, output[item])) {
            return false;
        }
    }
    const USILInstruction *code = ctx->program->instructions + first;
    const DXBCOperand *threshold = code[0].operands + 1;
    const DXBCOperand *difference = code[3].operands + 2;
    const DXBCOperand *width = code[4].operands + 2;
    HLSLScalarValue selected[PRODUCT_COMPONENTS];
    HLSLScalarValue fallback[PRODUCT_COMPONENTS];
    HLSLScalarValue incoming[PRODUCT_COMPONENTS];
    if (!buffer_scalar(ctx, threshold) || !buffer_scalar(ctx, difference) ||
        !buffer_scalar(ctx, width) || threshold->register_index != difference->register_index ||
        threshold->rel_offset0 != difference->rel_offset0 ||
        threshold->swizzle[0] != difference->swizzle[0] ||
        threshold->register_index != width->register_index ||
        threshold->rel_offset0 != width->rel_offset0 ||
        threshold->swizzle[0] + 1 != width->swizzle[0] ||
        !literal_bits(code[1].operands + 2, UINT32_C(0x3f800000)) ||
        !literal_bits(code[5].operands + 2, UINT32_C(0x3f800000)) ||
        !values(ctx, index, 2, selected) || !values(ctx, index, 3, fallback) ||
        !values(ctx, first, 2, incoming) ||
        selected[0].operand.register_index != selected[1].operand.register_index ||
        selected[0].component != 1 || selected[1].component != 0 ||
        fallback[0].operand.register_index != fallback[1].operand.register_index ||
        fallback[0].variable < 0 || fallback[1].variable < 0 ||
        fallback[0].component <= fallback[1].component) {
        return false;
    }
    return source_is(ctx, first + 1, 1, output[0], 1) &&
           source_is(ctx, first + 2, 1, output[1], 1) &&
           source_is(ctx, first + 2, 2, fallback, 1) && source_is(ctx, first + 3, 1, incoming, 1) &&
           source_is(ctx, first + 4, 1, output[3], 1) &&
           source_is(ctx, first + 5, 1, output[4], 1) && hlsl_scalar_equal(selected, output[2]) &&
           hlsl_scalar_equal(selected + 1, output[5]);
}

bool hlsl_product_order_reverses_elliptic(HLSLEmitterContext *ctx, int index) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 0 ||
        index >= ctx->program->instruction_count || !shape(ctx, index, USIL_OP_MUL, 3, 1, -1)) {
        return false;
    }
    if (elliptic_axis_product(ctx, index)) {
        return true;
    }
    for (int first = index - 1; first <= index; ++first) {
        HLSLScalarValue left[PRODUCT_COMPONENTS];
        HLSLScalarValue right[PRODUCT_COMPONENTS];
        if (first < 0 || !shape(ctx, first, USIL_OP_MUL, 3, 1, -1) ||
            !values(ctx, first, 1, left) || !values(ctx, first, 2, right) || left[0].variable < 0 ||
            right[0].variable < 0) {
            continue;
        }
        const int coefficients[2] = {
            ctx->ssa.ssa_var_defs[right[0].variable], ctx->ssa.ssa_var_defs[left[0].variable]};
        for (int item = 0; item < 2; ++item) {
            EllipticPacket packet;
            if (coefficients[item] >= 0 && elliptic_packet(ctx, coefficients[item], &packet) &&
                packet.products == first &&
                (index == first + 1 || (index == first && packet.packed_coefficients))) {
                return true;
            }
        }
    }
    return false;
}

bool hlsl_product_order_multiply_sources(HLSLEmitterContext *ctx, int index, bool *reverse) {
    if (!reverse) {
        return false;
    }
    bool handled = false;
    if (hlsl_product_order_preserves_shared(ctx, index) ||
        hlsl_product_order_preserves_normal_sum(ctx, index)) {
        *reverse = false;
        handled = true;
    }
    if (hlsl_normal_unpack_reverses_product(ctx, index) ||
        hlsl_product_order_reverses_clamp(ctx, index) ||
        hlsl_product_order_reverses_final_blend(ctx, index) ||
        hlsl_product_order_reverses_color_carrier(ctx, index) ||
        hlsl_product_order_reverses_packed_sample(ctx, index) ||
        hlsl_product_order_reverses_buffer_blend_product(ctx, index) ||
        hlsl_product_order_reverses_packed_blend_product(ctx, index) ||
        hlsl_product_order_reverses_light_product(ctx, index) ||
        hlsl_product_order_reverses_difference_product(ctx, index) ||
        hlsl_product_order_reverses_light_scale(ctx, index) ||
        hlsl_product_order_reverses_paired_response(ctx, index) ||
        hlsl_product_order_reverses_mode_blend(ctx, index) ||
        hlsl_product_order_reverses_directional_response(ctx, index) ||
        hlsl_product_order_reverses_packed_color_response(ctx, index) ||
        hlsl_product_order_reverses_elliptic(ctx, index)) {
        *reverse = true;
        handled = true;
    }
    handled |= hlsl_product_order_shared_mad_sources(ctx, index, reverse);
    if (hlsl_response_layered_action(ctx, index) == HLSL_LAYERED_RESPONSE_SWAP) {
        *reverse = true;
        handled = true;
    }
    return handled;
}
