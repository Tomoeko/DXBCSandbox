// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_color_power.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>

enum { POWER_WIDTH = 3, POWER_NODES = 3, POWER_PLAN_LIMIT = 16, POWER_SAMPLE_GAP = 16 };

typedef struct {
    int first;
    int input_mask;
    DXBCOperand input;
    DXBCOperand exponent;
    DXBCOperand destination;
    char permutation[POWER_WIDTH + 1];
    char name[96];
} ColorPowerEntry;

struct HLSLColorPowerPlan {
    ColorPowerEntry entries[POWER_PLAN_LIMIT];
    unsigned count;
};

static bool node(HLSLEmitterContext *ctx, int index, USILOpcode opcode, int operands) {
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = instruction->operands;
    if (instruction->opcode != opcode || instruction->operand_count != operands ||
        instruction->saturate || instruction->precise_mask ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE || ctx->skip_instruction[index] ||
        destination->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, destination) ||
        (destination->destination_mask & ~240) ||
        get_mask_component_count(destination->destination_mask) != POWER_WIDTH) {
        return false;
    }
    for (int operand = 0; operand < operands; ++operand) {
        const DXBCOperand *value = instruction->operands + operand;
        if (!hlsl_scalar_modifier(value, opcode == USIL_OP_LOG && operand == 1 ? 2u : 0u) ||
            (value->type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
                hlsl_register_is_scrambled(ctx, index, value->register_index))) {
            return false;
        }
    }
    return true;
}

static bool values(
    HLSLEmitterContext *ctx, int index, int operand, HLSLScalarValue result[POWER_WIDTH]) {
    const int mask = ctx->program->instructions[index].operands[0].destination_mask;
    unsigned next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(mask & (16 << lane))) {
            continue;
        }
        if (next == POWER_WIDTH) {
            return false;
        }
        if (operand) {
            if (!hlsl_scalar_value(ctx, index, operand, lane, result + next)) {
                return false;
            }
        } else {
            const int variable = hlsl_scalar_variable(ctx, index, 0, lane);
            if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
                ctx->ssa.ssa_var_defs[variable] != index) {
                return false;
            }
            result[next] =
                (HLSLScalarValue){.operand = ctx->program->instructions[index].operands[0],
                    .component = lane,
                    .variable = variable};
        }
        ++next;
    }
    return next == POWER_WIDTH;
}

static bool scalar_buffer(HLSLEmitterContext *ctx, const DXBCOperand *value) {
    if (value->type != OPERAND_TYPE_CONSTANT_BUFFER || !hlsl_scalar_modifier(value, 0) ||
        value->register_index < 0 || value->rel_offset0 < 0 || value->register_index_dim != 2 ||
        !value->index_has_immediate[0] || !value->index_has_immediate[1] ||
        value->index_representations[0] || value->index_representations[1] ||
        value->index_value_exceeds_int[0] || value->index_value_exceeds_int[1] ||
        value->index_values[0] != (unsigned)value->register_index ||
        value->index_values[1] != (unsigned)value->rel_offset0 || !is_replicate_swizzle(value)) {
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

static bool sampled_rgb(
    HLSLEmitterContext *ctx, int first, int block, const HLSLScalarValue inputs[POWER_WIDTH]) {
    if (inputs[0].operand.type != OPERAND_TYPE_TEMP || inputs[0].variable < 0) {
        return false;
    }
    const int definition = ctx->ssa.ssa_var_defs[inputs[0].variable];
    if (definition < 0 || definition >= first || first - definition > POWER_SAMPLE_GAP ||
        ctx->cfg.instruction_block[definition] != block || ctx->skip_instruction[definition]) {
        return false;
    }
    const USILInstruction *sample = ctx->program->instructions + definition;
    if (!((sample->opcode == USIL_OP_SAMPLE && sample->operand_count == 4) ||
            (sample->opcode == USIL_OP_SAMPLE_D && sample->operand_count == 6)) ||
        sample->precise_mask || sample->saturate ||
        sample->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !hlsl_scalar_modifier(sample->operands, 0)) {
        return false;
    }
    const USILTexture *texture = hlsl_instruction_texture(ctx->program, sample, 2);
    if (!texture || !hlsl_scalar_modifier(sample->operands + 2, 0)) {
        return false;
    }
    unsigned channels = 0;
    for (unsigned index = 0; index < POWER_WIDTH; ++index) {
        const HLSLScalarValue *value = inputs + index;
        if (value->operand.type != OPERAND_TYPE_TEMP || value->variable < 0 ||
            ctx->ssa.ssa_var_defs[value->variable] != definition ||
            value->operand.register_index != sample->operands[0].register_index) {
            return false;
        }
        const int channel = usil_operand_source_component(sample->operands + 2, value->component);
        if (channel < 0 || channel >= POWER_WIDTH || texture->return_types[channel] != 5u ||
            (channels & (1u << (unsigned)channel))) {
            return false;
        }
        channels |= 1u << (unsigned)channel;
    }
    return channels == 7u;
}

static bool matches(HLSLEmitterContext *ctx, int first, ColorPowerEntry *entry) {
    if (first < 0 || first > ctx->program->instruction_count - POWER_NODES ||
        !ctx->use_def.definition_use_counts || !node(ctx, first, USIL_OP_LOG, 2) ||
        !node(ctx, first + 1, USIL_OP_MUL, 3) || !node(ctx, first + 2, USIL_OP_EXP, 2)) {
        return false;
    }
    const USILInstruction *code = ctx->program->instructions + first;
    const int block = ctx->cfg.instruction_block[first];
    if (block < 0 || ctx->cfg.instruction_block[first + 1] != block ||
        ctx->cfg.instruction_block[first + 2] != block ||
        code[0].operands[0].register_index != code[1].operands[0].register_index ||
        code[0].operands[0].destination_mask != code[1].operands[0].destination_mask) {
        return false;
    }
    const int factor = code[1].operands[1].type == OPERAND_TYPE_CONSTANT_BUFFER ? 1 : 2;
    if (!scalar_buffer(ctx, code[1].operands + factor)) {
        return false;
    }
    HLSLScalarValue inputs[POWER_WIDTH];
    HLSLScalarValue logarithms[POWER_WIDTH];
    HLSLScalarValue multiplied[POWER_WIDTH];
    HLSLScalarValue product_inputs[POWER_WIDTH];
    HLSLScalarValue exponential_inputs[POWER_WIDTH];
    if (!values(ctx, first, 1, inputs) || !sampled_rgb(ctx, first, block, inputs) ||
        !values(ctx, first, 0, logarithms) || !values(ctx, first + 1, 3 - factor, product_inputs) ||
        !values(ctx, first + 1, 0, multiplied) || !values(ctx, first + 2, 1, exponential_inputs)) {
        return false;
    }
    unsigned selected = 0;
    for (unsigned index = 0; index < POWER_WIDTH; ++index) {
        if (!hlsl_scalar_equal(logarithms + index, product_inputs + index) ||
            hlsl_definition_use_count(ctx, first, logarithms[index].component) != 1u ||
            hlsl_definition_use_count(ctx, first + 1, multiplied[index].component) != 1u) {
            return false;
        }
        unsigned input = 0;
        while (input < POWER_WIDTH &&
               !hlsl_scalar_equal(exponential_inputs + index, multiplied + input)) {
            ++input;
        }
        if (input == POWER_WIDTH || (selected & (1u << input))) {
            return false;
        }
        selected |= 1u << input;
        entry->permutation[index] = "xyz"[input];
    }
    unsigned remaining = usil_operand_destination_lane_mask(code[1].operands);
    if (code[1].operands[0].register_index == code[2].operands[0].register_index) {
        remaining &= ~usil_operand_destination_lane_mask(code[2].operands);
    }
    /* This also rejects hidden relative-index reads that direct use counts
     * cannot account for. LOG's lanes are all overwritten by the retained MUL. */
    if (remaining && !hlsl_compiler_temp_lanes_dead_in_cfg(
                         ctx, first + POWER_NODES, code[1].operands[0].register_index, remaining)) {
        return false;
    }
    entry->first = first;
    entry->input = code[0].operands[1];
    entry->input_mask = code[0].operands[0].destination_mask;
    entry->exponent = code[1].operands[factor];
    entry->destination = code[2].operands[0];
    entry->permutation[POWER_WIDTH] = '\0';
    return selected == 7u;
}

bool hlsl_color_power_matches(HLSLEmitterContext *ctx, int first) {
    ColorPowerEntry entry = {0};
    return hlsl_scalar_graph_supported(ctx) && matches(ctx, first, &entry);
}

static bool storage_supported(HLSLEmitterContext *ctx, const ColorPowerEntry *entry) {
    if (!ctx->has_int_temp || !ctx->has_ftoi_temp || !ctx->has_deferred_float ||
        !ctx->has_write_redirect) {
        return false;
    }
    const HLSLBackingStorage input =
        hlsl_operand_backing_storage(ctx, &entry->input, entry->input_mask, false);
    const HLSLBackingStorage output = hlsl_operand_backing_storage(
        ctx, &entry->destination, entry->destination.destination_mask, true);
    return input != HLSL_BACKING_STORAGE_INVALID && input != HLSL_BACKING_STORAGE_MIXED &&
           output != HLSL_BACKING_STORAGE_INVALID && output != HLSL_BACKING_STORAGE_MIXED;
}

bool hlsl_color_power_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->color_power_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx)) {
        return true;
    }
    struct HLSLColorPowerPlan *plan = NULL;
    for (int first = 0; first <= ctx->program->instruction_count - POWER_NODES; ++first) {
        if (plan && plan->count == POWER_PLAN_LIMIT) {
            break;
        }
        ColorPowerEntry entry = {0};
        if (!matches(ctx, first, &entry) || !storage_supported(ctx, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        char candidate[80];
        const int length = snprintf(candidate, sizeof(candidate), "dxbc_rgb_power_%d", first);
        if (length < 0 || (size_t)length >= sizeof(candidate) ||
            !hlsl_allocate_interface_name(ctx, candidate, entry.name)) {
            free(plan);
            return false;
        }
        plan->entries[plan->count++] = entry;
        first += POWER_NODES - 1;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        ColorPowerEntry entry = plan->entries[index];
        if (hlsl_compiler_claim_region(ctx, entry.first, entry.first + POWER_NODES - 1)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->color_power_plan = plan;
    return true;
}

void hlsl_color_power_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->color_power_plan);
        ctx->color_power_plan = NULL;
    }
}

static bool emit_entry(HLSLEmitterContext *ctx, const ColorPowerEntry *entry) {
    if (!sb_ok(ctx->sb)) {
        return false;
    }
    const int previous_instruction = ctx->current_instruction_index;
    bool emitted = false;
    StringBuilder input;
    StringBuilder exponent;
    StringBuilder destination;
    sb_init(&input);
    sb_init(&exponent);
    sb_init(&destination);
    if (!format_operand_hlsl_sb(
            ctx, &entry->input, false, false, entry->input_mask, false, &input) ||
        !format_operand_hlsl_sb(
            ctx, &entry->exponent, false, false, entry->input_mask, false, &exponent)) {
        goto cleanup;
    }
    ctx->current_instruction_index = entry->first + POWER_NODES - 1;
    if (!format_native_dest_operand_hlsl_sb(
            ctx, &entry->destination, entry->destination.destination_mask, false, &destination)) {
        goto cleanup;
    }
    const HLSLBackingStorage storage = hlsl_operand_backing_storage(
        ctx, &entry->destination, entry->destination.destination_mask, true);
    ctx->current_instruction_index = previous_instruction;
    if (!sb_ok(ctx->sb) || storage == HLSL_BACKING_STORAGE_INVALID ||
        storage == HLSL_BACKING_STORAGE_MIXED) {
        goto cleanup;
    }
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float3 %s = pow(%s, %s);\n", entry->name, input.buf, exponent.buf);
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %s%s.%s%s;\n",
        destination.buf,
        cast,
        entry->name,
        entry->permutation,
        cast[0] ? ")" : "");
    emitted = sb_ok(ctx->sb);
cleanup:
    ctx->current_instruction_index = previous_instruction;
    sb_free(&destination);
    sb_free(&exponent);
    sb_free(&input);
    return emitted;
}

int hlsl_color_power_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLColorPowerPlan *plan = ctx ? ctx->color_power_plan : NULL;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        if (plan->entries[index].first == instruction) {
            return emit_entry(ctx, plan->entries + index) ? 1 : -1;
        }
    }
    return 0;
}
