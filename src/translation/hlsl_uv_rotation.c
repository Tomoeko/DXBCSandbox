// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_uv_rotation.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ROTATION_NODES = 6, ROTATION_LIMIT = 16 };

typedef struct {
    int subtract;
    int scroll;
} CoordinateEntry;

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
    CoordinateEntry coordinates[ROTATION_LIMIT];
    unsigned coordinate_count;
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

static bool coordinate_node(
    HLSLEmitterContext *ctx, int index, USILOpcode opcode, int operands, int mask, int negative) {
    if (index < 0 || index >= ctx->program->instruction_count) {
        return false;
    }
    const USILInstruction *node = ctx->program->instructions + index;
    HLSLScalarValue output[4];
    if (node->opcode != opcode || node->operand_count != operands || node->saturate ||
        node->precise_mask || node->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        ctx->skip_instruction[index] || node->operands[0].destination_mask != mask ||
        !destinations(ctx, index, 0, get_mask_component_count(mask), output)) {
        return false;
    }
    for (int operand = 0; operand < operands; ++operand) {
        const DXBCOperand *value = node->operands + operand;
        if (!hlsl_scalar_modifier(value, operand == negative ? 1u : 0u) ||
            (value->type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
                hlsl_register_is_scrambled(ctx, index, value->register_index))) {
            return false;
        }
    }
    return true;
}

static bool fixed_buffer(const DXBCOperand *operand) {
    return operand->type == OPERAND_TYPE_CONSTANT_BUFFER && hlsl_scalar_modifier(operand, 0) &&
           operand->register_index_dim == 2 && operand->register_index >= 0 &&
           operand->register_index < 16 && operand->rel_offset0 >= 0 &&
           operand->index_has_immediate[0] && operand->index_has_immediate[1] &&
           !operand->index_representations[0] && !operand->index_representations[1] &&
           !operand->index_value_exceeds_int[0] && !operand->index_value_exceeds_int[1] &&
           operand->index_values[0] == (unsigned)operand->register_index &&
           operand->index_values[1] == (unsigned)operand->rel_offset0;
}

static bool coordinate_matches(HLSLEmitterContext *ctx, int index, CoordinateEntry *entry) {
    if (index < 3 || index >= ctx->program->instruction_count - 1) {
        return false;
    }
    const USILInstruction *subtract = ctx->program->instructions + index;
    const int mask = subtract->operands[0].destination_mask;
    HLSLScalarValue difference[2];
    if (get_mask_component_count(mask) != 2 ||
        !coordinate_node(ctx, index, USIL_OP_ADD, 3, mask, 1) ||
        !coordinate_node(ctx, index + 1, USIL_OP_DIV, 3, mask, -1) ||
        !destinations(ctx, index, 0, 2, difference)) {
        return false;
    }
    int lanes[2];
    unsigned count = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (mask & (16 << lane)) {
            lanes[count++] = lane;
        }
    }
    HLSLScalarValue offsets[2];
    for (unsigned lane = 0; lane < 2; ++lane) {
        if (!hlsl_scalar_value(ctx, index, 1, lanes[lane], offsets + lane) ||
            offsets[lane].operand.type != OPERAND_TYPE_TEMP || offsets[lane].variable < 0 ||
            offsets[lane].component != 3 - (int)lane ||
            !source_is(ctx, index + 1, 1, lanes[lane], 0, difference + lane)) {
            return false;
        }
    }
    const int mapping = ctx->ssa.ssa_var_defs[offsets[0].variable];
    if (mapping < 2 || mapping >= index || index - mapping > 32 ||
        ctx->ssa.ssa_var_defs[offsets[1].variable] != mapping ||
        !coordinate_node(ctx, mapping, USIL_OP_ADD, 3, 240, -1) ||
        !coordinate_node(ctx, mapping - 1, USIL_OP_MUL, 3, 192, -1) ||
        !coordinate_node(ctx, mapping - 2, USIL_OP_MOV, 2, 48, -1)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    if (block < 0 || ctx->cfg.instruction_block[index + 1] != block) {
        return false;
    }
    for (int node = mapping - 2; node <= mapping; ++node) {
        if (ctx->cfg.instruction_block[node] != block) {
            return false;
        }
    }
    HLSLScalarValue packet[4];
    HLSLScalarValue zero[2];
    HLSLScalarValue product[2];
    if (!destinations(ctx, mapping, 0, 4, packet) || !destinations(ctx, mapping - 2, 0, 2, zero) ||
        !destinations(ctx, mapping - 1, 0, 2, product)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + mapping - 2;
    if (code[0].operands[0].register_index != packet[0].operand.register_index ||
        code[1].operands[0].register_index != packet[0].operand.register_index) {
        return false;
    }
    const DXBCOperand *literal = &code[0].operands[1];
    if (literal->type != OPERAND_TYPE_IMMEDIATE32 || literal->register_index_dim ||
        literal->imm_value_count != 4 || literal->immediate_word_count != 4) {
        return false;
    }
    for (unsigned word = 0; word < 4; ++word) {
        if (literal->imm_values[word] || literal->immediate_words[word]) {
            return false;
        }
    }
    int buffer_operand = fixed_buffer(&code[2].operands[1]) ? 1 : 2;
    if (!fixed_buffer(&code[2].operands[buffer_operand])) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (usil_operand_source_component(&code[2].operands[buffer_operand], lane) != lane ||
            !source_is(ctx,
                mapping,
                3 - buffer_operand,
                lane,
                0,
                lane < 2 ? zero + lane : product + (lane - 2))) {
            return false;
        }
    }
    if (!fixed_buffer(&code[1].operands[1]) || !fixed_buffer(&code[1].operands[2])) {
        return false;
    }
    const int vector_operand = usil_operand_source_component(&code[1].operands[1], 2) == 0 &&
                                       usil_operand_source_component(&code[1].operands[1], 3) == 1
                                   ? 1
                                   : 2;
    const DXBCOperand *vector = &code[1].operands[vector_operand];
    const DXBCOperand *scale = &code[1].operands[3 - vector_operand];
    if (usil_operand_source_component(vector, 2) != 0 ||
        usil_operand_source_component(vector, 3) != 1 ||
        usil_operand_source_component(scale, 2) != usil_operand_source_component(scale, 3)) {
        return false;
    }
    for (unsigned lane = 0; lane < 2; ++lane) {
        if (!hlsl_scalar_equal(offsets + lane, packet + 3 - lane) ||
            !source_is(ctx, index + 1, 2, lanes[lane], 0, packet + 1 - lane)) {
            return false;
        }
    }
    *entry = (CoordinateEntry){.subtract = index, .scroll = mapping - 2};
    return true;
}

bool hlsl_uv_coordinate_matches(HLSLEmitterContext *ctx, int instruction) {
    CoordinateEntry entry;
    return hlsl_scalar_graph_supported(ctx) && coordinate_matches(ctx, instruction, &entry);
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
    for (int index = 3; index < ctx->program->instruction_count - 1; ++index) {
        CoordinateEntry entry;
        if (ctx->program->instructions[index].opcode != USIL_OP_ADD ||
            !coordinate_matches(ctx, index, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        bool duplicate = false;
        for (unsigned previous = 0; previous < plan->coordinate_count; ++previous) {
            if (plan->coordinates[previous].scroll == entry.scroll) {
                duplicate = true;
            }
        }
        const DXBCOperand *packet = &ctx->program->instructions[entry.scroll].operands[0];
        const DXBCOperand *difference = &ctx->program->instructions[index].operands[0];
        const HLSLBackingStorage packet_storage =
            hlsl_operand_backing_storage(ctx, packet, 240, true);
        const HLSLBackingStorage difference_storage =
            hlsl_operand_backing_storage(ctx, difference, difference->destination_mask, true);
        if (!duplicate && packet_storage != HLSL_BACKING_STORAGE_INVALID &&
            packet_storage != HLSL_BACKING_STORAGE_MIXED &&
            difference_storage != HLSL_BACKING_STORAGE_INVALID &&
            difference_storage != HLSL_BACKING_STORAGE_MIXED &&
            hlsl_compiler_claim_region(ctx, entry.scroll, entry.scroll + 1)) {
            plan->coordinates[plan->coordinate_count++] = entry;
        }
        if (plan->coordinate_count == ROTATION_LIMIT) {
            break;
        }
    }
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
    if (!claimed && !plan->coordinate_count) {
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
    for (unsigned index = 0; index < plan->coordinate_count; ++index) {
        const CoordinateEntry *entry = plan->coordinates + index;
        const USILInstruction *code = ctx->program->instructions + instruction;
        const bool scroll = instruction == entry->scroll;
        if (!scroll && instruction != entry->subtract) {
            continue;
        }
        const int mask = scroll ? 240 : code->operands[0].destination_mask;
        char destination[256];
        format_native_dest_operand_hlsl(
            ctx, &code->operands[0], mask, false, destination, sizeof(destination));
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, &code->operands[0], mask, true);
        if (storage != HLSL_BACKING_STORAGE_UINT && storage != HLSL_BACKING_STORAGE_FLOAT &&
            storage != HLSL_BACKING_STORAGE_SINT) {
            return -1;
        }
        const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                           : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                  : "";
        char first[256];
        char second[256];
        if (scroll) {
            const USILInstruction *multiply = code + 1;
            const int vector = usil_operand_source_component(&multiply->operands[1], 2) == 0 &&
                                       usil_operand_source_component(&multiply->operands[1], 3) == 1
                                   ? 1
                                   : 2;
            format_operand_hlsl(
                ctx, &multiply->operands[vector], false, false, 192, false, first, sizeof(first));
            format_operand_hlsl(ctx,
                &multiply->operands[3 - vector],
                false,
                false,
                64,
                false,
                second,
                sizeof(second));
            /* Mask after the product: the stored zero lanes stay zero even
             * when the frame scalar is infinite or NaN. */
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                "%s = %sfloat4(0.0f, 0.0f, %s) * %s%s;\n",
                destination,
                cast,
                first,
                second,
                cast[0] ? ")" : "");
            sb_append_spaces(ctx->sb, ctx->indent);
            if (storage == HLSL_BACKING_STORAGE_UINT) {
                sb_appendf(ctx->sb,
                    "%s = %s & uint4(0u, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu);\n",
                    destination,
                    destination);
            } else {
                sb_appendf(ctx->sb,
                    "%s = %s(asuint(%s) & uint4(0u, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu));\n",
                    destination,
                    storage == HLSL_BACKING_STORAGE_FLOAT ? "asfloat" : "asint",
                    destination);
            }
        } else {
            DXBCOperand offset = code->operands[1];
            offset.has_neg = false;
            offset.extended_token_count = 0;
            offset.extended_tokens = NULL;
            format_operand_hlsl(ctx, &offset, false, false, mask, false, first, sizeof(first));
            format_operand_hlsl(
                ctx, &code->operands[2], false, false, mask, false, second, sizeof(second));
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                "(%s).yx = %s(%s).yx - (%s).yx%s;\n",
                destination,
                cast,
                second,
                first,
                cast[0] ? ")" : "");
        }
        return sb_ok(ctx->sb) ? 1 : -1;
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

static bool coordinate_join_phi(HLSLEmitterContext *ctx, int block, const HLSLScalarValue *value) {
    if (!ctx->ssa.block_phis || value->variable < 0 ||
        ctx->ssa.ssa_var_defs[value->variable] != HLSL_DEFINITION_AMBIGUOUS) {
        return false;
    }
    const HLSLBlockPhis *phis = ctx->ssa.block_phis + block;
    const int predecessors = ctx->cfg.blocks[block].predecessor_count;
    if (phis->phi_count < 0 || phis->phi_count > 256 || predecessors != 2) {
        return false;
    }
    for (int index = 0; index < phis->phi_count; ++index) {
        const HLSLPhiNode *phi = phis->phis + index;
        if (phi->ssa_var != value->variable) {
            continue;
        }
        if (phi->register_index != value->operand.register_index ||
            phi->component != value->component || !phi->incoming_vars || !phi->incoming_blocks) {
            return false;
        }
        for (int edge = 0; edge < predecessors; ++edge) {
            if (phi->incoming_vars[edge] < 0 ||
                phi->incoming_vars[edge] >= ctx->ssa.ssa_var_count ||
                phi->incoming_blocks[edge] != ctx->cfg.blocks[block].predecessors[edge]) {
                return false;
            }
        }
        return phi->incoming_vars[0] != phi->incoming_vars[1];
    }
    return false;
}

bool hlsl_uv_join_coordinate(HLSLEmitterContext *ctx, int index, DXBCOperand *coordinate) {
    if (!coordinate || !hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || index < 2 ||
        index >= ctx->program->instruction_count || !ctx->cfg.instruction_flow) {
        return false;
    }
    const USILInstruction *sample = ctx->program->instructions + index;
    const USILInstruction *end = sample - 1;
    if (sample->opcode != USIL_OP_SAMPLE_D || sample->operand_count != 6 || sample->precise_mask ||
        sample->saturate || ctx->skip_instruction[index] ||
        sample->condition_test != DXBC_INSTRUCTION_TEST_NONE || end->opcode != USIL_OP_ENDIF ||
        end->operand_count || end->precise_mask || end->saturate ||
        end->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index - 1]) {
        return false;
    }
    for (int operand = 0; operand < sample->operand_count; ++operand) {
        if (!hlsl_scalar_modifier(sample->operands + operand, 0)) {
            return false;
        }
    }
    const USILTexture *texture = hlsl_instruction_texture(ctx->program, sample, 2);
    const DXBCOperand *source = sample->operands + 1;
    if (!texture || memcmp(texture->dimension, "2d", 3) || texture->sample_count ||
        texture->stride || source->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, source) ||
        sample->operands[0].register_index == source->register_index ||
        (ctx->inst_reg_is_scrambled &&
            hlsl_register_is_scrambled(ctx, index, source->register_index))) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[index];
    const int branch = ctx->cfg.instruction_flow[index - 1].jump_scope;
    if (block < 0 || block >= ctx->cfg.block_count || branch < 0 || index - branch > 256 ||
        ctx->program->instructions[branch].opcode != USIL_OP_IF ||
        ctx->program->instructions[branch].operand_count != 1 ||
        ctx->program->instructions[branch].precise_mask ||
        ctx->program->instructions[branch].saturate ||
        (ctx->program->instructions[branch].condition_test != DXBC_INSTRUCTION_TEST_ZERO &&
            ctx->program->instructions[branch].condition_test != DXBC_INSTRUCTION_TEST_NONZERO) ||
        ctx->cfg.instruction_flow[branch].end != index - 1 || ctx->skip_instruction[branch]) {
        return false;
    }
    HLSLScalarValue axes[2];
    if (!hlsl_scalar_value(ctx, index, 1, 0, axes) ||
        !hlsl_scalar_value(ctx, index, 1, 1, axes + 1) || axes[0].component == axes[1].component ||
        !coordinate_join_phi(ctx, block, axes) || !coordinate_join_phi(ctx, block, axes + 1)) {
        return false;
    }
    bool sampled_loop = false;
    for (int node = branch + 1; node < index - 1; ++node) {
        if (ctx->program->instructions[node].opcode != USIL_OP_LOOP ||
            ctx->skip_instruction[node]) {
            continue;
        }
        const int last = ctx->cfg.instruction_flow[node].end;
        if (last <= node || last >= index - 1 || ctx->skip_instruction[last]) {
            return false;
        }
        for (int body = node + 1; body < last; ++body) {
            const USILInstruction *operation = ctx->program->instructions + body;
            sampled_loop |= operation->opcode == USIL_OP_SAMPLE_L &&
                            operation->operand_count == 5 && !ctx->skip_instruction[body];
        }
    }
    if (!sampled_loop) {
        return false;
    }
    *coordinate = *source;
    coordinate->destination_mask = (16 << axes[0].component) | (16 << axes[1].component);
    coordinate->swizzle_mode = 0;
    for (int lane = 0; lane < 4; ++lane) {
        coordinate->swizzle[lane] = (uint8_t)lane;
    }
    return true;
}

bool hlsl_uv_join_packet(HLSLEmitterContext *ctx, int index, DXBCOperand *packet) {
    DXBCOperand coordinate;
    if (!packet || !hlsl_uv_join_coordinate(ctx, index, &coordinate) ||
        coordinate.destination_mask != 192 || !ctx->has_int_temp || !ctx->has_ftoi_temp ||
        !ctx->has_deferred_float || !ctx->has_write_redirect ||
        is_register_decomposed(ctx, coordinate.register_index)) {
        return false;
    }
    const int reg = coordinate.register_index;
    for (int lane = 0; lane < 4; ++lane) {
        if (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
            ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane]) {
            return false;
        }
    }
    const int block = ctx->cfg.instruction_block[index];
    const HLSLBlockPhis *phis = ctx->ssa.block_phis + block;
    for (int lane = 0; lane < 2; ++lane) {
        bool joined = false;
        for (int item = 0; item < phis->phi_count; ++item) {
            const HLSLPhiNode *phi = phis->phis + item;
            if (phi->register_index != reg || phi->component != lane) {
                continue;
            }
            if (joined || phi->ssa_var < 0 || phi->ssa_var >= ctx->ssa.ssa_var_count) {
                return false;
            }
            HLSLScalarValue value = {
                .operand = coordinate, .component = lane, .variable = phi->ssa_var};
            if (!coordinate_join_phi(ctx, block, &value)) {
                return false;
            }
            joined = true;
        }
        if (!joined) {
            return false;
        }
    }
    coordinate.destination_mask = 240;
    *packet = coordinate;
    return true;
}
