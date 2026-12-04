// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_geometry_affine.h"
#include "translation/usil_validation.h"

#include <string.h>

static bool append_output(HLSLEmitterContext *ctx, int field) {
    char name[128];
    if (!hlsl_output_field_name(ctx, &ctx->program->outputs[field], field, name, sizeof(name))) {
        return false;
    }
    sb_appendf(ctx->sb, "output.%s", name);
    return sb_ok(ctx->sb);
}

static bool append_input(
    HLSLEmitterContext *ctx, int field, int vertex, const uint8_t *components, unsigned width) {
    const DXBCSignatureElement *element = &ctx->program->inputs[field];
    sb_appendf(ctx->sb, "input[%d].", vertex);
    if (!hlsl_raw_input_field_name(ctx->program, field, ctx->sb)) {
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
        sb_appendf(ctx->sb, ".%s", swizzle);
    }
    return sb_ok(ctx->sb);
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
    sb_appendf(sb,
        "float4 dxbc_affine_project(float3 p) {\n"
        "    float4 clip = get_cb%u(%u) * p.y;\n"
        "    clip = get_cb%u(%u) * p.x + clip;\n"
        "    clip = get_cb%u(%u) * p.z + clip;\n"
        "    return get_cb%u(%u) + clip;\n}\n\n",
        plan->buffer,
        plan->rows[1],
        plan->buffer,
        plan->rows[0],
        plan->buffer,
        plan->rows[2],
        plan->buffer,
        plan->rows[3]);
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
        sb_append(sb, " = dxbc_affine_project(position);\n");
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
