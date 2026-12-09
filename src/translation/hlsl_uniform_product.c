// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_uniform_product.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>

enum { UNIFORM_PRODUCT_LIMIT = 32, UNIFORM_PRODUCT_USE_DISTANCE = 32 };

typedef struct {
    int instruction;
    int cbuffer;
    char name[96];
} UniformProductEntry;

struct HLSLUniformProductPlan {
    UniformProductEntry entries[UNIFORM_PRODUCT_LIMIT];
    unsigned count;
};

static bool scalar_multiply(const HLSLEmitterContext *ctx, int index, int *lane) {
    const USILInstruction *code = &ctx->program->instructions[index];
    USILEffectFlags effects;
    const int mask = code->operands[0].destination_mask;
    if (code->opcode != USIL_OP_MUL || code->operand_count != 3 || code->saturate ||
        code->precise_mask || code->condition_test != DXBC_INSTRUCTION_TEST_NONE || (mask & ~240) ||
        get_mask_component_count(mask) != 1 || ctx->skip_instruction[index] ||
        !usil_instruction_shape_valid(ctx->program, code) ||
        !usil_instruction_effects(ctx->program, code, &effects) || effects != USIL_EFFECT_NONE) {
        return false;
    }
    for (unsigned operand = 0; operand < 3; ++operand) {
        if (!hlsl_scalar_modifier(&code->operands[operand], 0)) {
            return false;
        }
    }
    for (int component = 0; component < 4; ++component) {
        if (mask == (16 << component)) {
            *lane = component;
            return true;
        }
    }
    return false;
}

static bool has_varying_multiply(HLSLEmitterContext *ctx, int first, int lane) {
    const int variable = hlsl_scalar_variable(ctx, first, 0, lane);
    const int block = ctx->cfg.instruction_block[first];
    if (variable < 0 || variable >= ctx->ssa.ssa_var_count || block < 0) {
        return false;
    }
    const int count = ctx->program->instruction_count;
    for (int index = first + 1; index < count && index - first <= UNIFORM_PRODUCT_USE_DISTANCE;
        ++index) {
        if (ctx->cfg.instruction_block[index] != block) {
            break;
        }
        int destination_lane = -1;
        if (!scalar_multiply(ctx, index, &destination_lane)) {
            continue;
        }
        HLSLScalarValue left;
        HLSLScalarValue right;
        if (hlsl_scalar_value(ctx, index, 1, destination_lane, &left) &&
            hlsl_scalar_value(ctx, index, 2, destination_lane, &right) &&
            ((left.variable == variable && right.variable != variable) ||
                (right.variable == variable && left.variable != variable))) {
            return true;
        }
    }
    return false;
}

static bool matches(HLSLEmitterContext *ctx, int index, int *cbuffer) {
    int lane = -1;
    if (!scalar_multiply(ctx, index, &lane)) {
        return false;
    }
    const DXBCOperand *operands = ctx->program->instructions[index].operands;
    const DXBCOperand *uniform = &operands[1];
    const DXBCOperand *literal = &operands[2];
    if (operands[0].type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, &operands[0]) ||
        uniform->type != OPERAND_TYPE_CONSTANT_BUFFER || uniform->register_index < 0 ||
        uniform->register_index_dim != 2 ||
        uniform->index_values[0] != (unsigned)uniform->register_index ||
        uniform->index_values[1] > INT32_MAX ||
        uniform->rel_offset0 != (int)uniform->index_values[1] ||
        literal->type != OPERAND_TYPE_IMMEDIATE32 ||
        (literal->imm_value_count != 1 && literal->imm_value_count != 4) ||
        literal->immediate_word_count != literal->imm_value_count) {
        return false;
    }
    for (unsigned dimension = 0; dimension < 2; ++dimension) {
        if (!uniform->index_has_immediate[dimension] || uniform->index_representations[dimension] ||
            uniform->index_value_exceeds_int[dimension]) {
            return false;
        }
    }
    const int component = usil_operand_source_component(uniform, lane);
    const int literal_component = usil_operand_source_component(literal, lane);
    if (component < 0 || component > 3 || literal_component < 0 || literal_component > 3) {
        return false;
    }
    const int word = literal->imm_value_count == 1 ? 0 : literal_component;
    const uint32_t bits = literal->imm_values[word];
    if (bits != literal->immediate_words[word] || (bits & UINT32_C(0x7f800000)) == 0 ||
        (bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000)) {
        return false;
    }
    const HLSLCBufferLayout *layout = get_cbuffer_emission_layout(ctx, uniform->register_index);
    if (!layout || layout->storage_alias_count || layout->omit_declaration ||
        uniform->index_values[1] >= (unsigned)layout->row_count ||
        !hlsl_cbuffer_natural_packing_supported(ctx, layout, false)) {
        return false;
    }
    const uint32_t offset = (uint32_t)uniform->index_values[1] * 16u + (unsigned)component * 4u;
    const TempVariable *field = hlsl_cbuffer_field_at_byte(layout, offset);
    if (!field || field->type != 0 || field->dim != 1 || field->byte_offset != offset ||
        !has_varying_multiply(ctx, index, lane)) {
        return false;
    }
    *cbuffer = uniform->register_index;
    return true;
}

bool hlsl_uniform_product_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->uniform_product_plan) {
        return false;
    }
    if (!hlsl_scalar_stage_graph_supported(ctx, DXBC_PROGRAM_TYPE_VERTEX) ||
        !ctx->cbuffer_layouts_built) {
        return true;
    }
    struct HLSLUniformProductPlan *plan = NULL;
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        int cbuffer = -1;
        if ((plan && plan->count == UNIFORM_PRODUCT_LIMIT) || !matches(ctx, index, &cbuffer)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        UniformProductEntry *entry = &plan->entries[plan->count];
        char base[80];
        const int length = snprintf(base, sizeof(base), "dxbc_uniform_product_%d", index);
        if (length < 0 || (size_t)length >= sizeof(base) ||
            !hlsl_allocate_interface_name(ctx, base, entry->name)) {
            free(plan);
            return false;
        }
        entry->instruction = index;
        entry->cbuffer = cbuffer;
        ++plan->count;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const UniformProductEntry entry = plan->entries[index];
        if (hlsl_compiler_reserve_region(ctx, entry.instruction, entry.instruction)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->uniform_product_plan = plan;
    return true;
}

void hlsl_uniform_product_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->uniform_product_plan);
        ctx->uniform_product_plan = NULL;
    }
}

bool hlsl_uniform_product_owns_cbuffer(const HLSLEmitterContext *ctx, int reg) {
    const struct HLSLUniformProductPlan *plan = ctx->uniform_product_plan;
    for (unsigned index = 0; plan && index < plan->count; ++index) {
        if (plan->entries[index].cbuffer == reg) {
            return true;
        }
    }
    return false;
}

int hlsl_uniform_product_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLUniformProductPlan *plan = ctx->uniform_product_plan;
    for (unsigned index = 0; plan && index < plan->count; ++index) {
        const UniformProductEntry *entry = &plan->entries[index];
        if (entry->instruction != instruction) {
            continue;
        }
        const DXBCOperand *operands = ctx->program->instructions[instruction].operands;
        const int mask = operands[0].destination_mask;
        char uniform[256];
        char literal[256];
        char destination[256];
        format_operand_hlsl(ctx, &operands[1], false, false, mask, false, uniform, sizeof(uniform));
        format_operand_hlsl(ctx, &operands[2], false, false, mask, false, literal, sizeof(literal));
        format_native_dest_operand_hlsl(
            ctx, &operands[0], mask, false, destination, sizeof(destination));
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, &operands[0], mask, true);
        if (!sb_ok(ctx->sb) || storage == HLSL_BACKING_STORAGE_MIXED ||
            storage == HLSL_BACKING_STORAGE_INVALID) {
            return -1;
        }
        const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                           : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                  : "";
        sb_append_spaces(ctx->sb, ctx->indent);
        /* SM4 precise locals preserve the varying/uniform schedule. In SM5
         * the qualifier also changes released instruction precision flags. */
        const char *qualifier = ctx->program->shader_model_major == 4 ? "precise" : "static const";
        sb_appendf(ctx->sb, "%s float %s = %s * %s;\n", qualifier, entry->name, uniform, literal);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = %s%s%s;\n", destination, cast, entry->name, cast[0] ? ")" : "");
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    return 0;
}
