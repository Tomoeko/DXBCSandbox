// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_geometry_affine.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <string.h>

static bool append_output(HLSLEmitterContext *ctx, int field) {
    char name[128];
    if (!hlsl_output_field_name(ctx, &ctx->program->outputs[field], field, name, sizeof(name))) {
        return false;
    }
    sb_appendf(ctx->sb, "output.%s", name);
    return sb_ok(ctx->sb);
}

static bool append_input_to(HLSLEmitterContext *ctx,
    int field,
    int vertex,
    const uint8_t *components,
    unsigned width,
    StringBuilder *output) {
    const DXBCSignatureElement *element = &ctx->program->inputs[field];
    sb_appendf(output, "input[%d].", vertex);
    if (!hlsl_raw_input_field_name(ctx->program, field, output)) {
        return false;
    }
    char swizzle[5] = {0};
    unsigned field_width = 0;
    for (unsigned lane = 0; lane < 4; ++lane) {
        field_width += (element->mask >> lane) & 1u;
    }
    for (unsigned index = 0; index < width; ++index) {
        unsigned local = 0;
        for (unsigned lane = 0; lane < components[index]; ++lane) {
            local += (element->mask >> lane) & 1u;
        }
        swizzle[index] = "xyzw"[local];
    }
    if (width != field_width || strncmp(swizzle, "xyzw", width)) {
        sb_appendf(output, ".%s", swizzle);
    }
    return sb_ok(output);
}

static bool append_input(
    HLSLEmitterContext *ctx, int field, int vertex, const uint8_t *components, unsigned width) {
    return append_input_to(ctx, field, vertex, components, width, ctx->sb);
}

static bool append_mix(
    HLSLEmitterContext *ctx, int field, const uint8_t *components, unsigned width) {
    sb_append(ctx->sb, "dxbc_affine_mix(");
    for (int vertex = 0; vertex < 3; ++vertex) {
        if (!append_input(ctx, field, vertex, components, width)) {
            return false;
        }
        sb_append(ctx->sb, ", ");
    }
    sb_append(ctx->sb, "weights)");
    return sb_ok(ctx->sb);
}

bool hlsl_geometry_affine_owns_cbuffer(const HLSLEmitterContext *ctx, int reg) {
    return ctx && ctx->geometry_affine_plan &&
           ctx->geometry_affine_plan->projection.index.kind != HLSL_AFFINE_INDEX_NONE &&
           ctx->geometry_affine_plan->projection.buffer == (uint32_t)reg;
}

static bool append_projection_index(HLSLEmitterContext *ctx, StringBuilder *output) {
    const HLSLAffineIndex *index = &ctx->geometry_affine_plan->projection.index;
    if (index->kind == HLSL_AFFINE_INDEX_INPUT) {
        return append_input_to(ctx, index->input_field, 0, &index->component, 1, output);
    }
    if (index->kind == HLSL_AFFINE_INDEX_CBUFFER && index->component < 4) {
        sb_appendf(
            output, "asuint(get_cb%u(%u).%c)", index->buffer, index->row, "xyzw"[index->component]);
        return sb_ok(output);
    }
    return false;
}

bool hlsl_geometry_affine_cbuffer_declaration(
    HLSLEmitterContext *ctx, const HLSLCBufferLayout *layout) {
    if (!layout || !hlsl_geometry_affine_owns_cbuffer(ctx, layout->reg)) {
        return false;
    }
    const HLSLAffineProjection *projection = &ctx->geometry_affine_plan->projection;
    const uint32_t first_row = projection->rows[0];
    if (layout->row_count < 4 || first_row > (uint32_t)layout->row_count - 4 ||
        ((uint32_t)layout->row_count - first_row) % 4) {
        return false;
    }
    const uint32_t elements = ((uint32_t)layout->row_count - first_row) / 4;
    sb_appendf(ctx->sb,
        "cbuffer %s : register(b%d) {\n"
        "    row_major float4x4 cb%d_affine_matrices[%u] : packoffset(c%u);\n",
        layout->declaration_name,
        layout->reg,
        layout->reg,
        elements,
        first_row);
    const uint32_t active_size = (uint32_t)layout->row_count * 16u;
    if (layout->reflection_size_bytes > active_size) {
        sb_appendf(ctx->sb,
            "    float4 dxbc_reflection_tail_cb%d[%u] : packoffset(c%d);\n",
            layout->reg,
            (layout->reflection_size_bytes - active_size) / 16u,
            layout->row_count);
    }
    sb_append(ctx->sb, "};\n\n");
    hlsl_source_quality_emission(ctx, HLSL_SOURCE_ARTIFACT_RAW_BUFFER_RECONSTRUCTION, false, -1);
    return sb_ok(ctx->sb);
}

static bool append_matrix_row(
    HLSLEmitterContext *ctx, StringBuilder *output, unsigned row, const char *index_name) {
    const HLSLAffineProjection *projection = &ctx->geometry_affine_plan->projection;
    const HLSLCBufferLayout *layout = get_cbuffer_emission_layout(ctx, (int)projection->buffer);
    const TempVariable *variable = NULL;
    if (projection->matrix_variable >= 0) {
        if (!layout || projection->matrix_variable >= layout->variable_count) {
            return false;
        }
        variable = &layout->variables[projection->matrix_variable];
        if (!variable->row_major) {
            sb_append(output, "transpose(");
        }
        sb_appendf(output, "%s[", variable->name);
    } else {
        sb_appendf(output, "cb%u_affine_matrices[", projection->buffer);
    }
    if (index_name) {
        sb_append(output, index_name);
    } else if (!append_projection_index(ctx, output)) {
        return false;
    }
    sb_append(output, "]");
    if (variable && !variable->row_major) {
        sb_append(output, ")");
    }
    sb_appendf(output, "[%u]", row);
    return sb_ok(output);
}

bool hlsl_geometry_affine_cbuffer_row(
    HLSLEmitterContext *ctx, const DXBCOperand *operand, StringBuilder *output) {
    if (!operand || !output || !hlsl_geometry_affine_owns_cbuffer(ctx, operand->register_index)) {
        return false;
    }
    const HLSLAffineProjection *projection = &ctx->geometry_affine_plan->projection;
    if (operand->type != OPERAND_TYPE_CONSTANT_BUFFER || !operand->rel_op1 ||
        operand->index_values[1] < projection->rows[0] ||
        operand->index_values[1] - projection->rows[0] >= 4) {
        return false;
    }
    return append_matrix_row(
        ctx, output, (unsigned)operand->index_values[1] - projection->rows[0], NULL);
}

static bool append_projection_helper(HLSLEmitterContext *ctx) {
    const HLSLAffineProjection *projection = &ctx->geometry_affine_plan->projection;
    StringBuilder rows[4];
    for (unsigned row = 0; row < 4; ++row) {
        sb_init(&rows[row]);
    }
    bool success = true;
    for (unsigned row = 0; row < 4 && success; ++row) {
        if (projection->index.kind != HLSL_AFFINE_INDEX_NONE) {
            success = append_matrix_row(ctx, &rows[row], row, "matrix_index");
        } else {
            sb_appendf(&rows[row], "get_cb%u(%u)", projection->buffer, projection->rows[row]);
            success = sb_ok(&rows[row]);
        }
    }
    if (success) {
        sb_appendf(ctx->sb,
            "float4 dxbc_affine_project(float3 p%s) {\n"
            "    float4 clip = %s * p.y;\n"
            "    clip = %s * p.x + clip;\n"
            "    clip = %s * p.z + clip;\n"
            "    return %s + clip;\n}\n\n",
            projection->index.kind != HLSL_AFFINE_INDEX_NONE ? ", uint matrix_index" : "",
            rows[1].buf,
            rows[0].buf,
            rows[2].buf,
            rows[3].buf);
    }
    for (unsigned row = 0; row < 4; ++row) {
        sb_free(&rows[row]);
    }
    return success && sb_ok(ctx->sb);
}

bool hlsl_geometry_affine_helpers(
    HLSLEmitterContext *ctx, const char *input_type, const char *output_type) {
    const HLSLGeometryAffinePlan *plan = ctx->geometry_affine_plan;
    if (!plan) {
        return true;
    }
    StringBuilder *sb = ctx->sb;
    for (int width = 1; width <= 3; ++width) {
        const char *type = width == 1 ? "float" : width == 2 ? "float2" : "float3";
        sb_appendf(sb,
            "%s dxbc_affine_mix(%s a, %s b, %s c, float3 w) {\n"
            "    return a * w.x + b * w.y + c * w.z;\n}\n\n",
            type,
            type,
            type,
            type);
    }
    const HLSLAffineProjection *projection = &plan->projection;
    if (!append_projection_helper(ctx)) {
        return false;
    }
    sb_appendf(sb,
        "void dxbc_affine_append_pair(inout TriangleStream<%s> stream, inout %s output,\n"
        "    %s input[3], float3 offsets[3], float3 weights) {\n",
        output_type,
        output_type,
        input_type);
    /* FXC's scheduling depends on this declaration order: vector attributes
     * precede scalar attributes; signature order is retained within each. */
    for (int scalar = 0; scalar < 2; ++scalar) {
        for (size_t index = 0; index < plan->attribute_count; ++index) {
            const HLSLAffineAttribute *attribute = &plan->attributes[index];
            if (attribute->vertex_zero || (attribute->width == 1) != (scalar != 0)) {
                continue;
            }
            sb_append(sb, "    ");
            if (!append_output(ctx, attribute->output_field)) {
                return false;
            }
            sb_append(sb, " = ");
            if (!append_mix(ctx, attribute->input_field, attribute->components, attribute->width)) {
                return false;
            }
            sb_append(sb, ";\n");
        }
    }
    const uint8_t xyz[3] = {0, 1, 2};
    sb_append(sb, "    float3 position = ");
    if (!append_mix(ctx, plan->position_input, xyz, 3)) {
        return false;
    }
    sb_append(sb, ";\n");
    for (int side = 0; side < 2; ++side) {
        if (side) {
            sb_append(sb,
                "    position += dxbc_affine_mix(offsets[0], offsets[1], offsets[2], weights);\n");
        }
        sb_append(sb, "    ");
        if (!append_output(ctx, plan->position_output)) {
            return false;
        }
        sb_append(sb, " = position;\n    ");
        if (!append_output(ctx, plan->clip_output)) {
            return false;
        }
        sb_append(sb, " = dxbc_affine_project(position");
        if (projection->index.kind != HLSL_AFFINE_INDEX_NONE) {
            sb_append(sb, ", ");
            if (!append_projection_index(ctx, sb)) {
                return false;
            }
        }
        sb_append(sb, ");\n");
        if (plan->biases[side] & UINT32_C(0x7fffffff)) {
            char literal[64];
            if (!format_float_bits_hlsl(
                    plan->biases[side] & UINT32_C(0x7fffffff), literal, sizeof(literal))) {
                return false;
            }
            sb_append(sb, "    ");
            if (!append_output(ctx, plan->clip_output)) {
                return false;
            }
            sb_appendf(sb, ".z %s= %s;\n", plan->biases[side] >> 31 ? "-" : "+", literal);
        }
        sb_append(sb, "    ");
        if (!append_output(ctx, plan->side_output)) {
            return false;
        }
        sb_appendf(sb, " = %d;\n", side);
        if (!side) {
            for (size_t index = 0; index < plan->attribute_count; ++index) {
                const HLSLAffineAttribute *attribute = &plan->attributes[index];
                if (!attribute->vertex_zero) {
                    continue;
                }
                sb_append(sb, "    ");
                if (!append_output(ctx, attribute->output_field)) {
                    return false;
                }
                sb_append(sb, " = ");
                if (!append_input(
                        ctx, attribute->input_field, 0, attribute->components, attribute->width)) {
                    return false;
                }
                sb_append(sb, ";\n");
            }
        }
        sb_append(sb, "    stream.Append(output);\n");
    }
    sb_append(sb, "}\n\n");
    return sb_ok(sb);
}

static bool capture_offset(HLSLEmitterContext *ctx, int index, int vertex) {
    const USILInstruction *instruction = &ctx->program->instructions[index];
    const int mask = instruction->operands[0].destination_mask;
    StringBuilder a;
    StringBuilder b;
    StringBuilder destination;
    sb_init(&a);
    sb_init(&b);
    sb_init(&destination);
    bool success =
        format_operand_hlsl_sb(ctx, &instruction->operands[1], false, false, mask, false, &a) &&
        format_operand_hlsl_sb(ctx, &instruction->operands[2], false, false, mask, false, &b) &&
        format_dest_operand_hlsl_sb(
            ctx, &instruction->operands[0], false, ctx->use_uint_temps, mask, false, &destination);
    if (success) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "float3 dxbc_affine_offset%d = %s * %s;\n", vertex, a.buf, b.buf);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
            "%s = %sdxbc_affine_offset%d%s;\n",
            destination.buf,
            ctx->use_uint_temps ? "asuint(" : "",
            vertex,
            ctx->use_uint_temps ? ")" : "");
        if (index == ctx->geometry_affine_plan->prefix_end) {
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_append(ctx->sb,
                "float3 dxbc_affine_offsets[3] = {dxbc_affine_offset0, dxbc_affine_offset1, dxbc_affine_offset2};\n");
        }
    }
    sb_free(&destination);
    sb_free(&b);
    sb_free(&a);
    return success && sb_ok(ctx->sb);
}

static bool canonical_product(HLSLEmitterContext *ctx, int index) {
    const USILInstruction *instruction = &ctx->program->instructions[index];
    if (instruction->opcode != USIL_OP_IMUL || instruction->operand_count != 4 ||
        instruction->saturate || instruction->precise_mask ||
        instruction->operands[0].type != OPERAND_TYPE_NULL ||
        instruction->operands[1].type != OPERAND_TYPE_TEMP ||
        get_mask_component_count(instruction->operands[1].destination_mask) != 1) {
        return false;
    }
    const DXBCOperand *a = &instruction->operands[2];
    const DXBCOperand *b = &instruction->operands[3];
    if (a->type != OPERAND_TYPE_INPUT || b->type != OPERAND_TYPE_INPUT || a->has_neg ||
        a->has_abs || b->has_neg || b->has_abs || a->register_index_dim != 2 ||
        b->register_index_dim != 2 || a->index_values[1] != b->index_values[1] ||
        a->index_values[0] <= b->index_values[0]) {
        return false;
    }
    int lane = 0;
    while (!(usil_operand_destination_lane_mask(&instruction->operands[1]) & (1u << lane))) {
        ++lane;
    }
    const int component = usil_operand_source_component(a, lane);
    if (component < 0 || component != usil_operand_source_component(b, lane)) {
        return false;
    }
    int matches = 0;
    for (int field = 0; field < ctx->program->input_count; ++field) {
        const DXBCSignatureElement *element = &ctx->program->inputs[field];
        if (element->register_id == a->index_values[1] && (element->mask & (1u << component)) &&
            (element->component_type == 1 || element->component_type == 2) &&
            !element->min_precision) {
            ++matches;
        }
    }
    return matches == 1;
}

int hlsl_geometry_affine_instruction(HLSLEmitterContext *ctx, int index) {
    const HLSLGeometryAffinePlan *plan = ctx->geometry_affine_plan;
    if (!plan) {
        return 0;
    }
    for (size_t pair = 0; pair < plan->pair_count; ++pair) {
        if (index != plan->pairs[pair].first_append) {
            continue;
        }
        char weights[3][64];
        for (int vertex = 0; vertex < 3; ++vertex) {
            if (!format_float_bits_hlsl(
                    plan->pairs[pair].weights[vertex], weights[vertex], sizeof(weights[vertex]))) {
                return -1;
            }
        }
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
            "dxbc_affine_append_pair(dxbc_stream, output, input, dxbc_affine_offsets, float3(%s, %s, %s));\n",
            weights[0],
            weights[1],
            weights[2]);
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    if (plan->owned_lanes[index] || plan->owned_effects[index]) {
        return 1;
    }
    for (int vertex = 0; vertex < 3; ++vertex) {
        if (index == plan->producers[vertex]) {
            return capture_offset(ctx, index, vertex) ? 1 : -1;
        }
    }
    if (canonical_product(ctx, index)) {
        USILInstruction canonical = ctx->program->instructions[index];
        const DXBCOperand first = canonical.operands[2];
        canonical.operands[2] = canonical.operands[3];
        canonical.operands[3] = first;
        hlsl_emit_instruction(ctx, &canonical);
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    return 0;
}
