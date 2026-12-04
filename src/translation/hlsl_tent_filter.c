// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_tent_filter.h"
#include "hlsl_compiler_tent_graph.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TENT_PLAN_LIMIT = 16, TENT_ROOT_COUNT = 3 };

typedef struct {
    int first;
    HLSLScalarValue coordinate[TENT_ROOT_COUNT];
    DXBCOperand dimensions;
    DXBCOperand destination;
    int texture;
    int sampler;
} TentEntry;

struct HLSLTentFilterPlan {
    TentEntry entries[TENT_PLAN_LIMIT];
    unsigned count;
};

typedef struct {
    HLSLScalarValue values[COMPILER_TENT_REGISTER_COUNT][4];
    bool defined[COMPILER_TENT_REGISTER_COUNT][4];
    TentEntry entry;
} TentGraph;

static unsigned lane_count(unsigned mask) {
    unsigned count = 0;
    for (; mask; mask >>= 1u) {
        count += mask & 1u;
    }
    return count;
}

static bool instruction_shape(HLSLEmitterContext *ctx, int first, int node) {
    const int index = first + node;
    const USILInstruction *instruction = &ctx->program->instructions[index];
    const CompilerTentInstruction *expected = &COMPILER_TENT_GRAPH[node];
    const bool sample = expected->opcode == USIL_OP_SAMPLE_C_LZ;
    const DXBCOperand *destination = &instruction->operands[0];
    USILEffectFlags effects;
    return instruction->opcode == expected->opcode &&
           instruction->operand_count == expected->source_count + 1 && !instruction->saturate &&
           !instruction->precise_mask && !ctx->skip_instruction[index] &&
           ctx->cfg.instruction_block[index] == ctx->cfg.instruction_block[first] &&
           usil_instruction_shape_valid(ctx->program, instruction) &&
           instruction->condition_test == DXBC_INSTRUCTION_TEST_NONE &&
           instruction->geometry_effect == USIL_GEOMETRY_EFFECT_NONE &&
           !instruction->has_texel_offset && !instruction->texel_offsets[0] &&
           !instruction->texel_offsets[1] && !instruction->texel_offsets[2] &&
           !instruction->resource_stride && !instruction->resource_info_return_type &&
           !instruction->sample_info_return_type && !instruction->sync_flags &&
           (sample ||
               (!instruction->has_resource_dimension && !instruction->resource_dimension[0] &&
                   !instruction->has_resource_return_types)) &&
           usil_instruction_effects(ctx->program, instruction, &effects) &&
           effects == (sample ? USIL_EFFECT_RESOURCE_READ : USIL_EFFECT_NONE) &&
           destination->type == OPERAND_TYPE_TEMP && hlsl_scalar_register(ctx, destination) &&
           hlsl_scalar_modifier(destination, 0) &&
           (!ctx->inst_reg_is_scrambled ||
               !hlsl_register_is_scrambled(ctx, index, destination->register_index)) &&
           lane_count(usil_operand_destination_lane_mask(destination)) ==
               lane_count((unsigned)expected->mask >> 4u);
}

static bool temporary_source(HLSLEmitterContext *ctx,
    TentGraph *graph,
    int index,
    int operand,
    int lane,
    int role,
    int component) {
    HLSLScalarValue value;
    if (!hlsl_scalar_value(ctx, index, operand, lane, &value) ||
        (value.operand.type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
            hlsl_register_is_scrambled(ctx, index, value.operand.register_index))) {
        return false;
    }
    if (!graph->defined[role][component]) {
        if (role != 0 || component < 1 || component > TENT_ROOT_COUNT ||
            (value.variable >= 0 && ctx->ssa.ssa_var_defs[value.variable] >= graph->entry.first)) {
            return false;
        }
        graph->values[role][component] = value;
        graph->defined[role][component] = true;
        graph->entry.coordinate[component - 1] = value;
    }
    return hlsl_scalar_equal(&graph->values[role][component], &value);
}

static bool buffer_source(
    HLSLEmitterContext *ctx, TentGraph *graph, const DXBCOperand *source, int lane, int component) {
    const DXBCOperand *dimensions = &graph->entry.dimensions;
    if (source->type != OPERAND_TYPE_CONSTANT_BUFFER || source->register_index_dim != 2 ||
        !source->index_has_immediate[0] || !source->index_has_immediate[1] ||
        source->index_value_exceeds_int[0] || source->index_value_exceeds_int[1] ||
        source->index_representations[0] || source->index_representations[1] ||
        source->register_index != dimensions->register_index ||
        source->rel_offset0 != dimensions->rel_offset0 || source->rel_offset0 < 0 ||
        source->index_values[0] != (unsigned)source->register_index ||
        source->index_values[1] != (unsigned)source->rel_offset0 ||
        usil_operand_source_component(source, lane) != component) {
        return false;
    }
    int count = 0;
    for (int index = 0; index < ctx->program->cbuffer_count; ++index) {
        const USILConstantBuffer *buffer = &ctx->program->cbuffers[index];
        if (buffer->reg_idx == source->register_index) {
            if (buffer->dynamic_indexed || buffer->size <= source->rel_offset0) {
                return false;
            }
            ++count;
        }
    }
    return count == 1;
}

static bool resource_source(HLSLEmitterContext *ctx,
    TentGraph *graph,
    int index,
    int operand,
    const CompilerGraphSource *expected) {
    const DXBCOperand *source = &ctx->program->instructions[index].operands[operand];
    const bool sampler = expected->kind == COMPILER_GRAPH_SAMPLER;
    if (source->type != (sampler ? OPERAND_TYPE_SAMPLER : OPERAND_TYPE_RESOURCE) ||
        source->register_index_dim != 1 || !source->index_has_immediate[0] ||
        source->index_value_exceeds_int[0] || source->index_representations[0] ||
        source->index_values[0] != (unsigned)source->register_index || source->register_index < 0 ||
        source->register_index >=
            (sampler ? HLSL_SM5_SAMPLER_REGISTER_COUNT : HLSL_SM5_RESOURCE_REGISTER_COUNT)) {
        return false;
    }
    int *reg = sampler ? &graph->entry.sampler : &graph->entry.texture;
    if (*reg >= 0 && *reg != source->register_index) {
        return false;
    }
    *reg = source->register_index;
    if (sampler) {
        int count = 0;
        for (int item = 0; item < ctx->program->sampler_count; ++item) {
            if (ctx->program->samplers[item].reg_idx == *reg) {
                if (ctx->program->samplers[item].mode != 1u) {
                    return false;
                }
                ++count;
            }
        }
        return count == 1;
    }
    const USILTexture *texture =
        hlsl_instruction_texture(ctx->program, &ctx->program->instructions[index], operand);
    if (!texture || strcmp(texture->dimension, "2d") || texture->sample_count || texture->stride) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (texture->return_types[lane] != 5u ||
            usil_operand_source_component(source, lane) != expected->components[lane]) {
            return false;
        }
    }
    return true;
}

static bool source_lane(HLSLEmitterContext *ctx,
    TentGraph *graph,
    int index,
    int operand,
    int actual_lane,
    int expected_lane,
    const CompilerGraphSource *expected) {
    const DXBCOperand *source = &ctx->program->instructions[index].operands[operand];
    if (expected->kind == COMPILER_GRAPH_TEMP) {
        return temporary_source(ctx,
            graph,
            index,
            operand,
            actual_lane,
            expected->role,
            expected->components[expected_lane]);
    }
    if (expected->kind == COMPILER_GRAPH_BUFFER_A) {
        return buffer_source(ctx, graph, source, actual_lane, expected->components[expected_lane]);
    }
    if (expected->kind != COMPILER_GRAPH_LITERAL || source->type != OPERAND_TYPE_IMMEDIATE32 ||
        source->register_index_dim != 0 || source->imm_value_count != expected->word_count ||
        source->immediate_word_count != expected->word_count) {
        return false;
    }
    const int actual_word = expected->word_count == 1 ? 0 : actual_lane;
    const int expected_word = expected->word_count == 1 ? 0 : expected_lane;
    return source->imm_values[actual_word] == expected->words[expected_word] &&
           source->immediate_words[actual_word] == expected->words[expected_word];
}

static bool source_matches(HLSLEmitterContext *ctx, TentGraph *graph, int node, int operand) {
    const int index = graph->entry.first + node;
    const CompilerTentInstruction *instruction = &COMPILER_TENT_GRAPH[node];
    const CompilerGraphSource *expected = &instruction->sources[operand - 1];
    const DXBCOperand *source = &ctx->program->instructions[index].operands[operand];
    if (!hlsl_scalar_modifier(source, expected->negate ? 1u : 0u)) {
        return false;
    }
    if (expected->kind == COMPILER_GRAPH_TEXTURE || expected->kind == COMPILER_GRAPH_SAMPLER) {
        return resource_source(ctx, graph, index, operand, expected);
    }
    const bool sample = instruction->opcode == USIL_OP_SAMPLE_C_LZ;
    const unsigned actual_mask =
        sample ? (operand == 1 ? 3u : 1u)
               : usil_operand_destination_lane_mask(&ctx->program->instructions[index].operands[0]);
    const unsigned expected_mask = sample ? actual_mask : (unsigned)instruction->mask >> 4u;
    int expected_lane = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(actual_mask & (1u << lane))) {
            if (expected->kind == COMPILER_GRAPH_LITERAL && expected->word_count == 4 &&
                (source->imm_values[lane] || source->immediate_words[lane])) {
                return false;
            }
            continue;
        }
        while (!(expected_mask & (1u << expected_lane))) {
            ++expected_lane;
        }
        if (!source_lane(ctx, graph, index, operand, lane, expected_lane, expected)) {
            return false;
        }
        ++expected_lane;
    }
    return true;
}

static bool publish_definitions(HLSLEmitterContext *ctx, TentGraph *graph, int node) {
    const int index = graph->entry.first + node;
    const CompilerTentInstruction *expected = &COMPILER_TENT_GRAPH[node];
    const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
    const unsigned mask = usil_operand_destination_lane_mask(destination);
    int expected_lane = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(mask & (1u << lane))) {
            continue;
        }
        while (!(expected->mask & (16 << expected_lane))) {
            ++expected_lane;
        }
        const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
        if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
            ctx->ssa.ssa_var_defs[variable] != index) {
            return false;
        }
        graph->values[expected->destination][expected_lane] =
            (HLSLScalarValue){.operand = *destination, .component = lane, .variable = variable};
        graph->defined[expected->destination][expected_lane] = true;
        ++expected_lane;
    }
    return true;
}

static bool scratch_is_closed(HLSLEmitterContext *ctx, const TentEntry *entry) {
    const int end = entry->first + COMPILER_TENT_INSTRUCTION_COUNT;
    const unsigned output = usil_operand_destination_lane_mask(&entry->destination);
    for (int index = entry->first; index < end; ++index) {
        const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
        unsigned written = usil_operand_destination_lane_mask(destination);
        if (destination->register_index == entry->destination.register_index) {
            written &= ~output;
        }
        if (written &&
            !hlsl_compiler_temp_lanes_dead_in_cfg(ctx, end, destination->register_index, written)) {
            return false;
        }
    }
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int first, TentEntry *entry) {
    const USILProgram *program = ctx->program;
    if (first < 0 || first > program->instruction_count - COMPILER_TENT_INSTRUCTION_COUNT ||
        program->shader_model_major != 5 || !program->has_global_flags ||
        program->global_flags != 1u || ctx->cfg.instruction_block[first] < 0 ||
        !program->cbuffers || program->cbuffer_count < 1 ||
        program->cbuffer_count > program->cbuffer_alloc || !program->textures ||
        program->texture_count < 1 || program->texture_count > program->texture_alloc ||
        !program->samplers || program->sampler_count < 1 ||
        program->sampler_count > program->sampler_alloc) {
        return false;
    }
    /* Reject ordinary arithmetic before initializing the lane-identity table. */
    if (!instruction_shape(ctx, first, 0) ||
        program->instructions[first].operands[2].type != OPERAND_TYPE_CONSTANT_BUFFER ||
        program->instructions[first].operands[3].type != OPERAND_TYPE_IMMEDIATE32) {
        return false;
    }
    TentGraph graph = {.entry = {.first = first, .texture = -1, .sampler = -1}};
    graph.entry.dimensions = program->instructions[first].operands[2];
    for (int node = 0; node < COMPILER_TENT_INSTRUCTION_COUNT; ++node) {
        if (!instruction_shape(ctx, first, node)) {
            return false;
        }
        const USILInstruction *instruction = &program->instructions[first + node];
        for (int operand = 1; operand < instruction->operand_count; ++operand) {
            if (!source_matches(ctx, &graph, node, operand)) {
                return false;
            }
        }
        if (!publish_definitions(ctx, &graph, node)) {
            return false;
        }
    }
    graph.entry.destination =
        program->instructions[first + COMPILER_TENT_INSTRUCTION_COUNT - 1].operands[0];
    if (!scratch_is_closed(ctx, &graph.entry)) {
        return false;
    }
    *entry = graph.entry;
    return true;
}

bool hlsl_tent_filter_matches(HLSLEmitterContext *ctx, int first) {
    TentEntry entry;
    return hlsl_scalar_graph_supported(ctx) && matches(ctx, first, &entry);
}

bool hlsl_tent_filter_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->tent_filter_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->loop_info ||
        hlsl_local_identifier_conflicts(ctx, "dxbc_tent_weights") ||
        hlsl_local_identifier_conflicts(ctx, "dxbc_tent_filter")) {
        return true;
    }
    struct HLSLTentFilterPlan *plan = NULL;
    for (int first = 0; first <= ctx->program->instruction_count - COMPILER_TENT_INSTRUCTION_COUNT;
        ++first) {
        if (plan && plan->count == TENT_PLAN_LIMIT) {
            break;
        }
        TentEntry entry;
        if (!matches(ctx, first, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        plan->entries[plan->count++] = entry;
        first += COMPILER_TENT_INSTRUCTION_COUNT - 1;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const TentEntry entry = plan->entries[index];
        if (hlsl_compiler_claim_region(
                ctx, entry.first, entry.first + COMPILER_TENT_INSTRUCTION_COUNT - 1)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->tent_filter_plan = plan;
    return true;
}

void hlsl_tent_filter_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->tent_filter_plan);
        ctx->tent_filter_plan = NULL;
    }
}

int hlsl_tent_filter_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLTentFilterPlan *plan = ctx->tent_filter_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const TentEntry *entry = &plan->entries[index];
        if (instruction != entry->first) {
            continue;
        }
        char coordinate[TENT_ROOT_COUNT][256];
        for (unsigned lane = 0; lane < TENT_ROOT_COUNT; ++lane) {
            format_operand_hlsl(ctx,
                &entry->coordinate[lane].operand,
                false,
                false,
                16,
                true,
                coordinate[lane],
                sizeof(coordinate[lane]));
        }
        DXBCOperand dimensions = entry->dimensions;
        dimensions.swizzle_mode = 1;
        for (unsigned lane = 0; lane < 4; ++lane) {
            dimensions.swizzle[lane] = (uint8_t)lane;
        }
        char dimensions_text[256];
        char output[256];
        char texture_fallback[32];
        snprintf(texture_fallback, sizeof(texture_fallback), "t%d", entry->texture);
        const char *texture = NULL;
        if (!resolve_srv_name_ctx(ctx, entry->texture, SERIALIZED_RESOURCE_TEXTURE, &texture)) {
            return -1;
        }
        if (!texture) {
            texture = texture_fallback;
        }
        const char *sampler = ctx->sampler_names[entry->sampler];
        if (!sampler) {
            return -1;
        }
        const int mask = entry->destination.destination_mask;
        format_operand_hlsl(
            ctx, &dimensions, false, false, 240, true, dimensions_text, sizeof(dimensions_text));
        format_native_dest_operand_hlsl(
            ctx, &entry->destination, mask, false, output, sizeof(output));
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, &entry->destination, mask, true);
        if (storage == HLSL_BACKING_STORAGE_INVALID || storage == HLSL_BACKING_STORAGE_MIXED) {
            return -1;
        }
        const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                           : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                  : "";
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
            "%s = %sdxbc_tent_filter(float3(%s, %s, %s), %s, %s, %s)%s;\n",
            output,
            cast,
            coordinate[0],
            coordinate[1],
            coordinate[2],
            dimensions_text,
            texture,
            sampler,
            cast[0] ? ")" : "");
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    return 0;
}
