// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_texture_blend.h"
#include "hlsl_scalar_value.h"
#include "translation/hlsl_literal.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    BLEND_FILTER_UV,
    BLEND_ADDITIVE_UV,
    BLEND_ADDITIVE_SAMPLE,
    BLEND_ADDITIVE_SCALE,
    BLEND_ADDITIVE_PRODUCT,
    BLEND_FILTER_SAMPLE,
    BLEND_FILTER_DIFFERENCE,
    BLEND_FILTER_FACTOR,
    BLEND_BASE_SAMPLE,
    BLEND_FINAL,
    BLEND_NODE_COUNT,
    BLEND_PLAN_LIMIT = 16,
    BLEND_NAME_COUNT = 4,
    BLEND_RESOURCE_FLOAT = 5
};

typedef struct {
    int first;
    int last;
    int nodes[BLEND_NODE_COUNT];
    HLSLScalarValue uv[2];
    HLSLScalarValue base_uv[2];
    HLSLScalarValue base_value[3];
    bool owns_base_sample;
    DXBCOperand transforms[2];
    DXBCOperand resources[3];
    DXBCOperand samplers[3];
    DXBCOperand outputs[2];
    uint32_t scale[4];
    char names[BLEND_NAME_COUNT][96];
} TextureBlendEntry;

struct HLSLTextureBlendPlan {
    TextureBlendEntry entries[BLEND_PLAN_LIMIT];
    unsigned count;
};

static bool shape(const USILInstruction *instruction, USILOpcode opcode, int operands) {
    return instruction->opcode == opcode && instruction->operand_count == operands &&
           !instruction->saturate && !instruction->precise_mask && !instruction->has_texel_offset;
}

static bool values(
    HLSLEmitterContext *ctx, int index, int operand, int width, HLSLScalarValue result[4]) {
    const DXBCOperand *source = &ctx->program->instructions[index].operands[operand];
    if (!hlsl_scalar_modifier(source, 0)) {
        return false;
    }
    int ordinal = 0;
    const bool coordinate = ctx->program->instructions[index].opcode == USIL_OP_SAMPLE;
    const unsigned mask = coordinate ? (1u << width) - 1u
                                     : usil_operand_destination_lane_mask(
                                           &ctx->program->instructions[index].operands[0]);
    for (int lane = 0; lane < 4 && ordinal < width; ++lane) {
        if (!(mask & (1u << lane))) {
            continue;
        }
        if (!hlsl_scalar_value(ctx, index, operand, lane, &result[ordinal]) ||
            (source->type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
                hlsl_register_is_scrambled(ctx, index, source->register_index))) {
            return false;
        }
        ++ordinal;
    }
    return ordinal == width;
}

static bool definition(
    HLSLEmitterContext *ctx, const HLSLScalarValue value[4], int width, int last, int *index) {
    int found = -1;
    for (int lane = 0; lane < width; ++lane) {
        const HLSLScalarValue *scalar = &value[lane];
        if (scalar->operand.type != OPERAND_TYPE_TEMP || scalar->variable < 0 ||
            scalar->variable >= ctx->ssa.ssa_var_count) {
            return false;
        }
        const int node = ctx->ssa.ssa_var_defs[scalar->variable];
        if (node < 0 || node > last || last - node >= BLEND_NODE_COUNT ||
            (found >= 0 && node != found)) {
            return false;
        }
        found = node;
    }
    *index = found;
    return true;
}

static bool identity(const HLSLScalarValue value[4], int width) {
    for (int lane = 0; lane < width; ++lane) {
        if (value[lane].component != lane) {
            return false;
        }
    }
    return true;
}

static bool destination_tuple(
    HLSLEmitterContext *ctx, int index, const HLSLScalarValue value[4], int width) {
    const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
    if (get_mask_component_count(destination->destination_mask) != width) {
        return false;
    }
    int ordinal = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination->destination_mask & (16 << lane))) {
            continue;
        }
        if (value[ordinal].component != lane ||
            value[ordinal].variable != hlsl_scalar_variable(ctx, index, 0, lane)) {
            return false;
        }
        ++ordinal;
    }
    return ordinal == width;
}

static bool scalar_from(
    HLSLEmitterContext *ctx, int index, int operand, int definition_index, int component) {
    HLSLScalarValue value[4];
    if (!values(ctx, index, operand, 3, value)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        if (value[lane].component != component || value[lane].operand.type != OPERAND_TYPE_TEMP ||
            ctx->ssa.ssa_var_defs[value[lane].variable] != definition_index) {
            return false;
        }
    }
    return true;
}

static bool literal(const DXBCOperand *operand, const uint32_t words[4]) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        operand->register_index_dim || operand->imm_value_count != 4 ||
        operand->immediate_word_count != 4) {
        return false;
    }
    for (int word = 0; word < 4; ++word) {
        if (operand->imm_values[word] != words[word] ||
            operand->immediate_words[word] != words[word]) {
            return false;
        }
    }
    return true;
}

static bool splat_literal(const USILInstruction *instruction, int operand, uint32_t bits) {
    const DXBCOperand *source = &instruction->operands[operand];
    if (!hlsl_scalar_modifier(source, 0) || source->type != OPERAND_TYPE_IMMEDIATE32 ||
        source->register_index_dim || source->imm_value_count != 4 ||
        source->immediate_word_count != 4) {
        return false;
    }
    const int mask = instruction->operands[0].destination_mask;
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t expected = (mask & (16 << lane)) ? bits : 0;
        if (source->imm_values[lane] != expected || source->immediate_words[lane] != expected ||
            usil_operand_source_component(source, lane) != lane) {
            return false;
        }
    }
    return true;
}

static bool fixed_register(const DXBCOperand *operand, DXBCOperandType type, int dimensions) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != type || operand->register_index < 0 ||
        operand->register_index_dim != dimensions ||
        operand->index_values[0] != (unsigned)operand->register_index) {
        return false;
    }
    for (int dimension = 0; dimension < dimensions; ++dimension) {
        if (!operand->index_has_immediate[dimension] || operand->index_representations[dimension] ||
            operand->index_value_exceeds_int[dimension]) {
            return false;
        }
    }
    return true;
}

static bool sample(HLSLEmitterContext *ctx, int index, bool rgba) {
    const USILInstruction *instruction = &ctx->program->instructions[index];
    const DXBCOperand *resource = &instruction->operands[2];
    const DXBCOperand *sampler = &instruction->operands[3];
    const int mask = instruction->operands[0].destination_mask;
    if (!shape(instruction, USIL_OP_SAMPLE, 4) ||
        (rgba ? mask != 240 : mask != 112 && mask != 240) ||
        !fixed_register(resource, OPERAND_TYPE_RESOURCE, 1) ||
        !fixed_register(sampler, OPERAND_TYPE_SAMPLER, 1)) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (usil_operand_source_component(resource, lane) != lane) {
            return false;
        }
    }
    const USILTexture *texture = hlsl_instruction_texture(ctx->program, instruction, 2);
    if (!texture || strcmp(texture->dimension, "2d") || texture->sample_count || texture->stride) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (texture->return_types[lane] != BLEND_RESOURCE_FLOAT) {
            return false;
        }
    }
    const USILProgram *program = ctx->program;
    if (!program->samplers || program->sampler_count < 0 ||
        program->sampler_count > program->sampler_alloc || program->sampler_count > 16) {
        return false;
    }
    for (int item = 0; item < program->sampler_count; ++item) {
        if (program->samplers[item].reg_idx == sampler->register_index) {
            return program->samplers[item].mode == 0;
        }
    }
    return false;
}

static bool uv_transform(HLSLEmitterContext *ctx,
    int sample_index,
    int last,
    int *transform,
    HLSLScalarValue inputs[2],
    DXBCOperand *row) {
    HLSLScalarValue coordinates[4];
    if (!values(ctx, sample_index, 1, 2, coordinates) ||
        !definition(ctx, coordinates, 2, last, transform)) {
        return false;
    }
    const USILInstruction *instruction = &ctx->program->instructions[*transform];
    const DXBCOperand *scale = &instruction->operands[2];
    const DXBCOperand *bias = &instruction->operands[3];
    if (!shape(instruction, USIL_OP_MAD, 4) ||
        get_mask_component_count(instruction->operands[0].destination_mask) != 2 ||
        !hlsl_scalar_modifier(&instruction->operands[1], 0) ||
        !fixed_register(scale, OPERAND_TYPE_CONSTANT_BUFFER, 2) ||
        !fixed_register(bias, OPERAND_TYPE_CONSTANT_BUFFER, 2) ||
        scale->register_index != bias->register_index ||
        scale->index_values[1] != bias->index_values[1] || scale->index_values[1] > INT32_MAX ||
        scale->rel_offset0 != (int)scale->index_values[1] ||
        bias->rel_offset0 != (int)bias->index_values[1]) {
        return false;
    }
    if (!ctx->program->cbuffers || ctx->program->cbuffer_count < 0 ||
        ctx->program->cbuffer_count > ctx->program->cbuffer_alloc ||
        ctx->program->cbuffer_count > 16 ||
        (instruction->operands[1].type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
            instruction->operands[1].register_index >= 0 &&
            instruction->operands[1].register_index < ctx->temp_state_count &&
            hlsl_register_is_scrambled(ctx, *transform, instruction->operands[1].register_index))) {
        return false;
    }
    bool declared = false;
    for (int item = 0; item < ctx->program->cbuffer_count; ++item) {
        const USILConstantBuffer *buffer = &ctx->program->cbuffers[item];
        if (buffer->size > 0 && buffer->reg_idx == scale->register_index &&
            scale->index_values[1] < (unsigned)buffer->size) {
            declared = true;
        }
    }
    if (!declared) {
        return false;
    }
    for (int axis = 0; axis < 2; ++axis) {
        const int lane = coordinates[axis].component;
        if (usil_operand_source_component(scale, lane) != axis ||
            usil_operand_source_component(bias, lane) != axis + 2 ||
            !hlsl_scalar_value(ctx, *transform, 1, lane, &inputs[axis])) {
            return false;
        }
    }
    *row = *scale;
    return true;
}

static bool filter_graph(
    HLSLEmitterContext *ctx, const HLSLScalarValue value[4], TextureBlendEntry *entry) {
    int *nodes = entry->nodes;
    if (!definition(ctx, value, 3, entry->last, &nodes[BLEND_FILTER_FACTOR]) ||
        !destination_tuple(ctx, nodes[BLEND_FILTER_FACTOR], value, 3)) {
        return false;
    }
    const USILInstruction *factor = &ctx->program->instructions[nodes[BLEND_FILTER_FACTOR]];
    if (!shape(factor, USIL_OP_MAD, 4) || !splat_literal(factor, 3, UINT32_C(0x3f800000))) {
        return false;
    }
    for (int data_operand = 1; data_operand <= 2; ++data_operand) {
        HLSLScalarValue difference[4];
        HLSLScalarValue sampled[4];
        if (!values(ctx, nodes[BLEND_FILTER_FACTOR], data_operand, 3, difference) ||
            !definition(ctx, difference, 3, entry->last, &nodes[BLEND_FILTER_DIFFERENCE]) ||
            !destination_tuple(ctx, nodes[BLEND_FILTER_DIFFERENCE], difference, 3)) {
            continue;
        }
        const USILInstruction *subtract =
            &ctx->program->instructions[nodes[BLEND_FILTER_DIFFERENCE]];
        if (!shape(subtract, USIL_OP_ADD, 3) || !splat_literal(subtract, 2, UINT32_C(0xbf800000)) ||
            !values(ctx, nodes[BLEND_FILTER_DIFFERENCE], 1, 3, sampled) || !identity(sampled, 3) ||
            !definition(ctx, sampled, 3, entry->last, &nodes[BLEND_FILTER_SAMPLE]) ||
            !sample(ctx, nodes[BLEND_FILTER_SAMPLE], true) ||
            !scalar_from(
                ctx, nodes[BLEND_FILTER_FACTOR], 3 - data_operand, nodes[BLEND_FILTER_SAMPLE], 3)) {
            continue;
        }
        return true;
    }
    return false;
}

static bool additive_graph(
    HLSLEmitterContext *ctx, const HLSLScalarValue value[4], TextureBlendEntry *entry) {
    int *nodes = entry->nodes;
    if (!definition(ctx, value, 3, entry->last, &nodes[BLEND_ADDITIVE_PRODUCT]) ||
        !destination_tuple(ctx, nodes[BLEND_ADDITIVE_PRODUCT], value, 3)) {
        return false;
    }
    const USILInstruction *product = &ctx->program->instructions[nodes[BLEND_ADDITIVE_PRODUCT]];
    if (!shape(product, USIL_OP_MUL, 3)) {
        return false;
    }
    for (int data_operand = 1; data_operand <= 2; ++data_operand) {
        HLSLScalarValue scaled[4];
        if (!values(ctx, nodes[BLEND_ADDITIVE_PRODUCT], data_operand, 3, scaled) ||
            !identity(scaled, 3) ||
            !definition(ctx, scaled, 3, entry->last, &nodes[BLEND_ADDITIVE_SCALE]) ||
            !scalar_from(ctx,
                nodes[BLEND_ADDITIVE_PRODUCT],
                3 - data_operand,
                nodes[BLEND_ADDITIVE_SCALE],
                3)) {
            continue;
        }
        const USILInstruction *scale = &ctx->program->instructions[nodes[BLEND_ADDITIVE_SCALE]];
        if (!shape(scale, USIL_OP_MUL, 3) || scale->operands[0].destination_mask != 240 ||
            !literal(&scale->operands[2], scale->operands[2].imm_values)) {
            continue;
        }
        bool finite = true;
        for (int lane = 0; lane < 4; ++lane) {
            const uint32_t bits = scale->operands[2].imm_values[lane];
            if ((bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000)) {
                finite = false;
            }
            entry->scale[lane] = bits;
        }
        HLSLScalarValue sampled[4];
        if (!finite || !values(ctx, nodes[BLEND_ADDITIVE_SCALE], 1, 4, sampled) ||
            !identity(sampled, 4) ||
            !definition(ctx, sampled, 4, entry->last, &nodes[BLEND_ADDITIVE_SAMPLE]) ||
            !sample(ctx, nodes[BLEND_ADDITIVE_SAMPLE], true)) {
            continue;
        }
        return true;
    }
    return false;
}

static bool closed_region(HLSLEmitterContext *ctx, TextureBlendEntry *entry) {
    unsigned found = 0;
    const int count = BLEND_NODE_COUNT - (entry->owns_base_sample ? 0 : 1);
    entry->first = entry->last;
    for (int node = 0; node < BLEND_NODE_COUNT; ++node) {
        if (node == BLEND_BASE_SAMPLE && !entry->owns_base_sample) {
            continue;
        }
        const int index = entry->nodes[node];
        const int offset = entry->last - index;
        if (offset < 0 || offset >= count) {
            return false;
        }
        const int mask = ctx->program->instructions[index].operands[0].destination_mask;
        if (((node == BLEND_FILTER_UV || node == BLEND_ADDITIVE_UV) &&
                get_mask_component_count(mask) != 2) ||
            ((node == BLEND_ADDITIVE_SAMPLE || node == BLEND_ADDITIVE_SCALE ||
                 node == BLEND_FILTER_SAMPLE) &&
                mask != 240) ||
            (node == BLEND_BASE_SAMPLE && mask != 112 && mask != 240) ||
            ((node == BLEND_ADDITIVE_PRODUCT || node == BLEND_FILTER_DIFFERENCE ||
                 node == BLEND_FILTER_FACTOR || node == BLEND_FINAL) &&
                get_mask_component_count(mask) != 3)) {
            return false;
        }
        if (found & (1u << offset)) {
            return false;
        }
        found |= 1u << offset;
        if (index < entry->first) {
            entry->first = index;
        }
    }
    if (found != (1u << count) - 1u) {
        return false;
    }
    for (int index = entry->first; index <= entry->last; ++index) {
        const USILInstruction *instruction = &ctx->program->instructions[index];
        const DXBCOperand *write = &instruction->operands[0];
        if (ctx->skip_instruction[index] || ctx->cfg.instruction_block[index] < 0 ||
            ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[entry->last] ||
            write->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, write) ||
            !hlsl_scalar_modifier(write, 0) || !(write->destination_mask & 240) ||
            (write->destination_mask & ~240) ||
            (ctx->inst_reg_is_scrambled &&
                hlsl_register_is_scrambled(ctx, index, write->register_index))) {
            return false;
        }
        unsigned mask = usil_operand_destination_lane_mask(write);
        for (int lane = 0; lane < 4; ++lane) {
            if (!(mask & (1u << lane))) {
                continue;
            }
            const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
            if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
                ctx->ssa.ssa_var_defs[variable] != index) {
                return false;
            }
        }
        for (int later = index + 1; later <= entry->last; ++later) {
            const DXBCOperand *next = &ctx->program->instructions[later].operands[0];
            if (next->type == OPERAND_TYPE_TEMP && next->register_index == write->register_index) {
                mask &= ~(unsigned)usil_operand_destination_lane_mask(next);
            }
        }
        for (int output = entry->owns_base_sample ? 0 : 1; output < 2; ++output) {
            if (entry->outputs[output].register_index == write->register_index) {
                mask &= ~(unsigned)usil_operand_destination_lane_mask(&entry->outputs[output]);
            }
        }
        if (mask && !hlsl_compiler_temp_lanes_dead_in_cfg(
                        ctx, entry->last + 1, write->register_index, mask)) {
            return false;
        }
    }
    for (int input = 0; input < 2; ++input) {
        const HLSLScalarValue *values[2] = {&entry->uv[input], &entry->base_uv[input]};
        for (int family = 0; family < (entry->owns_base_sample ? 2 : 1); ++family) {
            const HLSLScalarValue *value = values[family];
            if (value->operand.type == OPERAND_TYPE_TEMP &&
                ctx->ssa.ssa_var_defs[value->variable] >= entry->first) {
                return false;
            }
        }
    }
    if (!entry->owns_base_sample) {
        for (int lane = 0; lane < 3; ++lane) {
            const HLSLScalarValue *value = &entry->base_value[lane];
            if (value->operand.type == OPERAND_TYPE_TEMP &&
                ctx->ssa.ssa_var_defs[value->variable] >= entry->first) {
                return false;
            }
        }
    }
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int last, TextureBlendEntry *result) {
    if (last < BLEND_NODE_COUNT - 2 || last >= ctx->program->instruction_count) {
        return false;
    }
    const USILInstruction *final = &ctx->program->instructions[last];
    if (!shape(final, USIL_OP_MAD, 4) ||
        get_mask_component_count(final->operands[0].destination_mask) != 3) {
        return false;
    }
    for (int base_operand = 1; base_operand <= 2; ++base_operand) {
        TextureBlendEntry entry = {.last = last};
        for (int node = 0; node < BLEND_NODE_COUNT; ++node) {
            entry.nodes[node] = -1;
        }
        entry.nodes[BLEND_FINAL] = last;
        HLSLScalarValue base[4];
        HLSLScalarValue filter[4];
        HLSLScalarValue additive[4];
        if (!values(ctx, last, base_operand, 3, base) || !identity(base, 3) ||
            !values(ctx, last, 3 - base_operand, 3, filter) || !values(ctx, last, 3, 3, additive) ||
            !filter_graph(ctx, filter, &entry) || !additive_graph(ctx, additive, &entry)) {
            continue;
        }
        entry.owns_base_sample = definition(ctx, base, 3, last, &entry.nodes[BLEND_BASE_SAMPLE]);
        if (entry.owns_base_sample && !sample(ctx, entry.nodes[BLEND_BASE_SAMPLE], false)) {
            continue;
        }
        for (int lane = 0; lane < 3; ++lane) {
            entry.base_value[lane] = base[lane];
        }
        HLSLScalarValue uv[2];
        if (!uv_transform(ctx,
                entry.nodes[BLEND_FILTER_SAMPLE],
                last,
                &entry.nodes[BLEND_FILTER_UV],
                entry.uv,
                &entry.transforms[0]) ||
            !uv_transform(ctx,
                entry.nodes[BLEND_ADDITIVE_SAMPLE],
                last,
                &entry.nodes[BLEND_ADDITIVE_UV],
                uv,
                &entry.transforms[1]) ||
            !hlsl_scalar_equal(&entry.uv[0], &uv[0]) || !hlsl_scalar_equal(&entry.uv[1], &uv[1])) {
            continue;
        }
        if (entry.owns_base_sample) {
            HLSLScalarValue base_uv[4];
            if (!values(ctx, entry.nodes[BLEND_BASE_SAMPLE], 1, 2, base_uv)) {
                continue;
            }
            entry.base_uv[0] = base_uv[0];
            entry.base_uv[1] = base_uv[1];
            entry.outputs[0] =
                ctx->program->instructions[entry.nodes[BLEND_BASE_SAMPLE]].operands[0];
            entry.outputs[0].destination_mask = 112;
        }
        const int roles[3] = {BLEND_BASE_SAMPLE, BLEND_FILTER_SAMPLE, BLEND_ADDITIVE_SAMPLE};
        for (int item = entry.owns_base_sample ? 0 : 1; item < 3; ++item) {
            const USILInstruction *read = &ctx->program->instructions[entry.nodes[roles[item]]];
            entry.resources[item] = read->operands[2];
            entry.samplers[item] = read->operands[3];
        }
        entry.outputs[1] = final->operands[0];
        if ((entry.owns_base_sample &&
                entry.outputs[0].register_index == entry.outputs[1].register_index) ||
            !closed_region(ctx, &entry)) {
            continue;
        }
        *result = entry;
        return true;
    }
    return false;
}

bool hlsl_texture_blend_matches(HLSLEmitterContext *ctx, int last) {
    TextureBlendEntry entry;
    return hlsl_scalar_graph_supported(ctx) && matches(ctx, last, &entry);
}

bool hlsl_texture_blend_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->texture_blend_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx)) {
        return true;
    }
    struct HLSLTextureBlendPlan *plan = NULL;
    for (int last = BLEND_NODE_COUNT - 2; last < ctx->program->instruction_count; ++last) {
        if (plan && plan->count == BLEND_PLAN_LIMIT) {
            break;
        }
        TextureBlendEntry entry;
        if (!matches(ctx, last, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        static const char *const roles[BLEND_NAME_COUNT] = {"uv", "base", "color", "sample"};
        for (int name = 0; name < BLEND_NAME_COUNT; ++name) {
            char candidate[80];
            const int length = snprintf(
                candidate, sizeof(candidate), "dxbc_texture_blend_%s_%d", roles[name], entry.first);
            if (length < 0 || (size_t)length >= sizeof(candidate) ||
                !hlsl_allocate_interface_name(ctx, candidate, entry.names[name])) {
                free(plan);
                return false;
            }
        }
        plan->entries[plan->count++] = entry;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const TextureBlendEntry entry = plan->entries[index];
        if (hlsl_compiler_claim_region(ctx, entry.first, entry.last)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->texture_blend_plan = plan;
    return true;
}

void hlsl_texture_blend_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->texture_blend_plan);
        ctx->texture_blend_plan = NULL;
    }
}

static void format_scalar(HLSLEmitterContext *ctx, const HLSLScalarValue *value, char output[256]) {
    format_operand_hlsl(ctx, &value->operand, false, false, 16, false, output, 256);
}

static void format_transform(
    HLSLEmitterContext *ctx, const DXBCOperand *row, char scale[256], char bias[256]) {
    DXBCOperand operand = *row;
    operand.swizzle_mode = 1;
    for (int lane = 0; lane < 4; ++lane) {
        operand.swizzle[lane] = (uint8_t)(lane % 2);
    }
    format_operand_hlsl(ctx, &operand, false, false, 48, true, scale, 256);
    for (int lane = 0; lane < 4; ++lane) {
        operand.swizzle[lane] += 2;
    }
    format_operand_hlsl(ctx, &operand, false, false, 48, true, bias, 256);
}

static bool emit_output(HLSLEmitterContext *ctx, const DXBCOperand *operand, const char *value) {
    char destination[256];
    format_native_dest_operand_hlsl(
        ctx, operand, operand->destination_mask, false, destination, sizeof(destination));
    const HLSLBackingStorage storage =
        hlsl_operand_backing_storage(ctx, operand, operand->destination_mask, true);
    if (storage == HLSL_BACKING_STORAGE_INVALID || storage == HLSL_BACKING_STORAGE_MIXED) {
        return false;
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s = %s%s%s;\n", destination, cast, value, cast[0] ? ")" : "");
    return sb_ok(ctx->sb);
}

static bool emit_entry(HLSLEmitterContext *ctx, const TextureBlendEntry *entry) {
    char uv[2][256];
    char base_uv[2][256];
    char resources[3][256];
    char samplers[3][256];
    char scale[2][256];
    char bias[2][256];
    char color_scale[4][96];
    for (int axis = 0; axis < 2; ++axis) {
        format_scalar(ctx, &entry->uv[axis], uv[axis]);
        if (entry->owns_base_sample) {
            format_scalar(ctx, &entry->base_uv[axis], base_uv[axis]);
        }
        format_transform(ctx, &entry->transforms[axis], scale[axis], bias[axis]);
    }
    for (int sample_index = entry->owns_base_sample ? 0 : 1; sample_index < 3; ++sample_index) {
        format_operand_hlsl(ctx,
            &entry->resources[sample_index],
            false,
            false,
            0,
            false,
            resources[sample_index],
            sizeof(resources[sample_index]));
        format_operand_hlsl(ctx,
            &entry->samplers[sample_index],
            false,
            false,
            0,
            false,
            samplers[sample_index],
            sizeof(samplers[sample_index]));
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (!format_float_bits_hlsl(
                entry->scale[lane], color_scale[lane], sizeof(color_scale[lane]))) {
            return false;
        }
    }
    const char *coordinates = entry->names[0];
    const char *base = entry->names[1];
    const char *color = entry->names[2];
    const char *sampled = entry->names[3];
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float2 %s = float2(%s, %s);\n", coordinates, uv[0], uv[1]);
    sb_append_spaces(ctx->sb, ctx->indent);
    if (entry->owns_base_sample) {
        sb_appendf(ctx->sb,
            "float3 %s = %s.Sample(%s, float2(%s, %s)).rgb;\n",
            base,
            resources[0],
            samplers[0],
            base_uv[0],
            base_uv[1]);
    } else {
        char value[3][256];
        for (int lane = 0; lane < 3; ++lane) {
            format_scalar(ctx, &entry->base_value[lane], value[lane]);
        }
        sb_appendf(
            ctx->sb, "float3 %s = float3(%s, %s, %s);\n", base, value[0], value[1], value[2]);
    }
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float3 %s = %s;\n", color, base);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "float4 %s = %s.Sample(%s, %s * %s + %s);\n",
        sampled,
        resources[1],
        samplers[1],
        coordinates,
        scale[0],
        bias[0]);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s *= lerp(1.0f, %s.rgb, %s.a);\n", color, sampled, sampled);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %s.Sample(%s, %s * %s + %s) * float4(%s, %s, %s, %s);\n",
        sampled,
        resources[2],
        samplers[2],
        coordinates,
        scale[1],
        bias[1],
        color_scale[0],
        color_scale[1],
        color_scale[2],
        color_scale[3]);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s += %s.rgb * %s.a;\n", color, sampled, sampled);
    return (!entry->owns_base_sample || emit_output(ctx, &entry->outputs[0], base)) &&
           emit_output(ctx, &entry->outputs[1], color);
}

int hlsl_texture_blend_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLTextureBlendPlan *plan = ctx->texture_blend_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const TextureBlendEntry *entry = &plan->entries[index];
        if (instruction == entry->first) {
            return emit_entry(ctx, entry) ? 1 : -1;
        }
    }
    return 0;
}
