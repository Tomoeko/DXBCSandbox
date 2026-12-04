// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_uv_rotation.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>

enum { ROTATION_NODES = 6, ROTATION_LIMIT = 16 };

typedef struct {
    int first;
    DXBCOperand coordinates;
    HLSLScalarValue angle;
    char point_name[96];
    char sine_name[96];
    char cosine_name[96];
} RotationEntry;

struct HLSLUVRotationPlan {
    RotationEntry entries[ROTATION_LIMIT];
    unsigned count;
};

static bool destinations(
    HLSLEmitterContext *ctx, int index, int operand, int width, HLSLScalarValue *values) {
    const DXBCOperand *destination = &ctx->program->instructions[index].operands[operand];
    if (!hlsl_scalar_modifier(destination, 0) || destination->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, destination) || (destination->destination_mask & ~240) ||
        get_mask_component_count(destination->destination_mask) != width) {
        return false;
    }
    unsigned next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination->destination_mask & (16 << lane))) {
            continue;
        }
        const int variable = hlsl_scalar_variable(ctx, index, operand, lane);
        if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
            ctx->ssa.ssa_var_defs[variable] != index) {
            return false;
        }
        values[next++] =
            (HLSLScalarValue){.operand = *destination, .component = lane, .variable = variable};
    }
    return true;
}

static bool source_is(HLSLEmitterContext *ctx,
    int index,
    int operand,
    int lane,
    unsigned modifier,
    const HLSLScalarValue *expected) {
    HLSLScalarValue value;
    return hlsl_scalar_modifier(&ctx->program->instructions[index].operands[operand], modifier) &&
           hlsl_scalar_value(ctx, index, operand, lane, &value) &&
           hlsl_scalar_equal(&value, expected);
}

static bool half_literal(const DXBCOperand *operand, int mask, bool negative) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        operand->register_index_dim || operand->imm_value_count != 4 ||
        operand->immediate_word_count != 4) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t bits =
            mask & (16 << lane) ? (negative ? UINT32_C(0xbf000000) : UINT32_C(0x3f000000)) : 0;
        if (operand->imm_values[lane] != bits || operand->immediate_words[lane] != bits ||
            usil_operand_source_component(operand, lane) != lane) {
            return false;
        }
    }
    return true;
}

static bool scratch_is_closed(HLSLEmitterContext *ctx, int first) {
    const DXBCOperand *output = &ctx->program->instructions[first + 5].operands[0];
    const unsigned output_mask = usil_operand_destination_lane_mask(output);
    for (int node = 0; node < ROTATION_NODES; ++node) {
        for (int operand = 0; operand < (node == 0 ? 2 : 1); ++operand) {
            const DXBCOperand *destination =
                &ctx->program->instructions[first + node].operands[operand];
            unsigned mask = usil_operand_destination_lane_mask(destination);
            if (destination->register_index == output->register_index) {
                mask &= ~output_mask;
            }
            if (mask && !hlsl_compiler_temp_lanes_dead_in_cfg(
                            ctx, first + ROTATION_NODES, destination->register_index, mask)) {
                return false;
            }
        }
    }
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int first, RotationEntry *entry) {
    if (first < 0 || first > ctx->program->instruction_count - ROTATION_NODES) {
        return false;
    }
    static const USILOpcode opcodes[ROTATION_NODES] = {
        USIL_OP_SINCOS, USIL_OP_ADD, USIL_OP_MUL, USIL_OP_MAD, USIL_OP_MAD, USIL_OP_ADD};
    const USILInstruction *code = ctx->program->instructions + first;
    const int block = ctx->cfg.instruction_block[first];
    for (int node = 0; node < ROTATION_NODES; ++node) {
        if (code[node].opcode != opcodes[node] ||
            code[node].operand_count != (node == 3 || node == 4 ? 4 : 3) || code[node].saturate ||
            code[node].precise_mask || code[node].condition_test != DXBC_INSTRUCTION_TEST_NONE ||
            ctx->skip_instruction[first + node] || block < 0 ||
            ctx->cfg.instruction_block[first + node] != block) {
            return false;
        }
        for (int operand = 0; operand < code[node].operand_count; ++operand) {
            const DXBCOperand *value = &code[node].operands[operand];
            if (value->type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
                hlsl_register_is_scrambled(ctx, first + node, value->register_index)) {
                return false;
            }
        }
    }
    HLSLScalarValue sine;
    HLSLScalarValue cosine;
    HLSLScalarValue centered[2];
    HLSLScalarValue products[2];
    HLSLScalarValue rotated[2];
    HLSLScalarValue output[2];
    if (!destinations(ctx, first, 0, 1, &sine) || !destinations(ctx, first, 1, 1, &cosine) ||
        (sine.operand.register_index == cosine.operand.register_index &&
            sine.component == cosine.component) ||
        !destinations(ctx, first + 1, 0, 2, centered) ||
        !destinations(ctx, first + 2, 0, 2, products) ||
        !destinations(ctx, first + 3, 0, 1, rotated) ||
        !destinations(ctx, first + 4, 0, 1, rotated + 1) ||
        !destinations(ctx, first + 5, 0, 2, output) ||
        !hlsl_scalar_modifier(&code[0].operands[2], 0) ||
        !hlsl_scalar_value(ctx, first, 2, sine.component, &entry->angle) ||
        (entry->angle.variable >= 0 && ctx->ssa.ssa_var_defs[entry->angle.variable] < 0) ||
        !source_is(ctx, first, 2, cosine.component, 0, &entry->angle) ||
        !half_literal(&code[1].operands[2], code[1].operands[0].destination_mask, true) ||
        !half_literal(&code[5].operands[2], code[5].operands[0].destination_mask, false) ||
        !source_is(ctx, first + 5, 1, output[0].component, 0, rotated) ||
        !source_is(ctx, first + 5, 1, output[1].component, 0, rotated + 1) ||
        !scratch_is_closed(ctx, first)) {
        return false;
    }
    for (unsigned orientation = 0; orientation < 2; ++orientation) {
        const HLSLScalarValue *x = centered + orientation;
        const HLSLScalarValue *y = centered + (1u - orientation);
        HLSLScalarValue roots[2];
        if (!hlsl_scalar_modifier(&code[1].operands[1], 0) ||
            !hlsl_scalar_value(ctx, first + 1, 1, x->component, roots) ||
            !hlsl_scalar_value(ctx, first + 1, 1, y->component, roots + 1) ||
            !source_is(ctx, first + 3, 1, rotated[0].component, 0, x) ||
            !source_is(ctx, first + 3, 2, rotated[0].component, 0, &cosine) ||
            !source_is(ctx, first + 4, 1, rotated[1].component, 0, y) ||
            !source_is(ctx, first + 4, 2, rotated[1].component, 0, &cosine)) {
            continue;
        }
        bool stable = true;
        for (unsigned root = 0; root < 2; ++root) {
            if (roots[root].variable >= 0 &&
                (ctx->ssa.ssa_var_defs[roots[root].variable] < 0 ||
                    ctx->ssa.ssa_var_defs[roots[root].variable] >= first)) {
                stable = false;
            }
        }
        if (!stable) {
            continue;
        }
        for (unsigned product = 0; product < 2; ++product) {
            const HLSLScalarValue *x_product = products + product;
            const HLSLScalarValue *y_product = products + (1u - product);
            if (!source_is(ctx, first + 2, 1, x_product->component, 0, &sine) ||
                !source_is(ctx, first + 2, 2, x_product->component, 0, x) ||
                !source_is(ctx, first + 2, 1, y_product->component, 0, &sine) ||
                !source_is(ctx, first + 2, 2, y_product->component, 0, y) ||
                !source_is(ctx, first + 3, 3, rotated[0].component, 1, y_product) ||
                !source_is(ctx, first + 4, 3, rotated[1].component, 0, x_product)) {
                continue;
            }
            entry->first = first;
            entry->coordinates = roots[0].operand;
            entry->coordinates.swizzle_mode = 1;
            entry->coordinates.swizzle[0] = (uint8_t)roots[0].component;
            entry->coordinates.swizzle[1] = (uint8_t)roots[1].component;
            return true;
        }
    }
    return false;
}

bool hlsl_uv_rotation_matches(HLSLEmitterContext *ctx, int first) {
    RotationEntry entry = {0};
    return hlsl_scalar_graph_supported(ctx) && matches(ctx, first, &entry);
}

bool hlsl_uv_rotation_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->uv_rotation_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx)) {
        return true;
    }
    struct HLSLUVRotationPlan *plan = NULL;
    for (int first = 0; first <= ctx->program->instruction_count - ROTATION_NODES; ++first) {
        if (plan && plan->count == ROTATION_LIMIT) {
            break;
        }
        if (ctx->program->instructions[first].opcode != USIL_OP_SINCOS) {
            continue;
        }
        RotationEntry entry = {0};
        if (!matches(ctx, first, &entry)) {
            continue;
        }
        const DXBCOperand *output = &ctx->program->instructions[first + 5].operands[0];
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, output, output->destination_mask, true);
        if (storage == HLSL_BACKING_STORAGE_MIXED || storage == HLSL_BACKING_STORAGE_INVALID) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        char name[80];
        char *names[3] = {entry.point_name, entry.sine_name, entry.cosine_name};
        static const char *const labels[3] = {"point", "sine", "cosine"};
        for (unsigned index = 0; index < 3; ++index) {
            const int length = snprintf(name, sizeof(name), "dxbc_uv_%s_%d", labels[index], first);
            if (length < 0 || (size_t)length >= sizeof(name) ||
                !hlsl_allocate_interface_name(ctx, name, names[index])) {
                free(plan);
                return false;
            }
        }
        plan->entries[plan->count++] = entry;
        first += ROTATION_NODES - 1;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const RotationEntry entry = plan->entries[index];
        if (hlsl_compiler_claim_region(ctx, entry.first, entry.first + ROTATION_NODES - 1)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->uv_rotation_plan = plan;
    return true;
}

void hlsl_uv_rotation_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->uv_rotation_plan);
        ctx->uv_rotation_plan = NULL;
    }
}

int hlsl_uv_rotation_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLUVRotationPlan *plan = ctx->uv_rotation_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const RotationEntry *entry = plan->entries + index;
        if (instruction != entry->first) {
            continue;
        }
        const DXBCOperand *output = &ctx->program->instructions[entry->first + 5].operands[0];
        char angle[256];
        char coordinates[256];
        char destination[256];
        format_operand_hlsl(
            ctx, &entry->angle.operand, false, false, 16, false, angle, sizeof(angle));
        format_operand_hlsl(
            ctx, &entry->coordinates, false, false, 48, false, coordinates, sizeof(coordinates));
        format_native_dest_operand_hlsl(
            ctx, output, output->destination_mask, false, destination, sizeof(destination));
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, output, output->destination_mask, true);
        if (!sb_ok(ctx->sb) || storage == HLSL_BACKING_STORAGE_MIXED ||
            storage == HLSL_BACKING_STORAGE_INVALID) {
            return -1;
        }
        const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                           : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                  : "";
        const char *point = entry->point_name;
        const char *sine = entry->sine_name;
        const char *cosine = entry->cosine_name;
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "float %s, %s;\n", sine, cosine);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "sincos(%s, %s, %s);\n", angle, sine, cosine);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "float2 %s = %s - 0.5f;\n", point, coordinates);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = float2(\n", point);
        sb_append_spaces(ctx->sb, ctx->indent + 4);
        sb_appendf(ctx->sb, "%s.x * %s - %s.y * %s,\n", point, cosine, point, sine);
        sb_append_spaces(ctx->sb, ctx->indent + 4);
        sb_appendf(ctx->sb, "%s.x * %s + %s.y * %s);\n", point, sine, point, cosine);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = %s%s + 0.5f%s;\n", destination, cast, point, cast[0] ? ")" : "");
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    return 0;
}
