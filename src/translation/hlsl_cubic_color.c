// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_cubic_color.h"
#include "hlsl_scalar_value.h"
#include "translation/hlsl_literal.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CUBIC_REGION_LIMIT = 64, CUBIC_PLAN_LIMIT = 16, CUBIC_NAME_COUNT = 8 };

typedef struct {
    int instruction;
    int lane;
} CubicNode;

typedef struct {
    int first;
    int last;
    HLSLScalarValue inputs[3];
    HLSLScalarValue cubes[3];
    uint32_t root_coefficients[3][2];
    uint32_t matrix[3][3];
    DXBCOperand destination;
    char names[CUBIC_NAME_COUNT][96];
} CubicEntry;

typedef struct {
    HLSLEmitterContext *ctx;
    CubicEntry entry;
    unsigned owned[CUBIC_REGION_LIMIT];
} CubicSearch;

struct HLSLCubicColorPlan {
    CubicEntry entries[CUBIC_PLAN_LIMIT];
    unsigned count;
};

static bool supported_context(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program) {
        return false;
    }
    const USILProgram *program = ctx->program;
    return program->instructions && program->instruction_count > 0 &&
           program->instruction_count <= 4096 &&
           program->instruction_alloc >= program->instruction_count &&
           program->program_type == DXBC_PROGRAM_TYPE_PIXEL && program->has_stage_contract &&
           program->has_parsed_signature_authority && !program->shader_model_minor &&
           ((program->shader_model_major == 4 && !strcmp(program->shader_type_model, "ps_4_0")) ||
               (program->shader_model_major == 5 &&
                   !strcmp(program->shader_type_model, "ps_5_0"))) &&
           (ctx->emit_mode == HLSL_EMIT_MODE_RECOMPILE ||
               (ctx->emit_mode == HLSL_EMIT_MODE_READABLE && ctx->has_decomposition &&
                   ctx->decompositions)) &&
           ctx->cfg.instruction_count == program->instruction_count &&
           ctx->ssa.instruction_count == program->instruction_count &&
           ctx->use_def.instruction_count == program->instruction_count &&
           ctx->temp_state_count >= program->temp_count && ctx->temp_state_count <= 4096 &&
           ctx->ssa.ssa_var_count > 0 && ctx->ssa.ssa_var_count <= 65536 &&
           ctx->cfg.instruction_block && ctx->cfg.blocks && ctx->cfg.block_count > 0 &&
           ctx->ssa.operand_ssa_vars && ctx->ssa.ssa_var_defs && ctx->skip_instruction &&
           !ctx->expression_source_map && !ctx->matrix_use_capture && !ctx->stage_coverage &&
           !ctx->source_quality_forward_observer;
}

static bool destination(HLSLEmitterContext *ctx, const DXBCOperand *operand) {
    return hlsl_scalar_modifier(operand, 0) &&
           (operand->type == OPERAND_TYPE_TEMP || operand->type == OPERAND_TYPE_OUTPUT) &&
           operand->register_index >= 0 &&
           operand->register_index <
               (operand->type == OPERAND_TYPE_TEMP ? ctx->temp_state_count : 32) &&
           operand->register_index_dim == 1 && operand->index_has_immediate[0] &&
           !operand->index_representations[0] && !operand->index_value_exceeds_int[0] &&
           operand->index_values[0] == (unsigned)operand->register_index &&
           operand->destination_mask > 0 && !(operand->destination_mask & ~240) &&
           (operand->type != OPERAND_TYPE_TEMP ||
               !is_register_decomposed(ctx, operand->register_index));
}

static bool own_node(CubicSearch *search, CubicNode node, USILOpcode opcode, int operands) {
    const int offset = search->entry.last - node.instruction;
    if (offset < 0 || offset >= CUBIC_REGION_LIMIT || node.lane < 0 || node.lane > 3) {
        return false;
    }
    HLSLEmitterContext *ctx = search->ctx;
    const USILInstruction *instruction = &ctx->program->instructions[node.instruction];
    const DXBCOperand *write = &instruction->operands[0];
    if (instruction->opcode != opcode || instruction->operand_count != operands ||
        instruction->precise_mask || instruction->saturate || !destination(ctx, write) ||
        !(write->destination_mask & (16 << node.lane)) ||
        ctx->cfg.instruction_block[node.instruction] < 0 ||
        ctx->cfg.instruction_block[node.instruction] !=
            ctx->cfg.instruction_block[search->entry.last] ||
        ctx->skip_instruction[node.instruction] ||
        (write->type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
            hlsl_register_is_scrambled(ctx, node.instruction, write->register_index))) {
        return false;
    }
    if (write->type == OPERAND_TYPE_TEMP) {
        const int variable = hlsl_scalar_variable(ctx, node.instruction, 0, node.lane);
        if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
            ctx->ssa.ssa_var_defs[variable] != node.instruction) {
            return false;
        }
    }
    search->owned[offset] |= 1u << node.lane;
    if (node.instruction < search->entry.first) {
        search->entry.first = node.instruction;
    }
    return true;
}

static bool source_value(CubicSearch *search,
    CubicNode node,
    int operand,
    HLSLScalarValue *value,
    bool allow_negate,
    bool *negate) {
    HLSLEmitterContext *ctx = search->ctx;
    const DXBCOperand *source = &ctx->program->instructions[node.instruction].operands[operand];
    if (!hlsl_scalar_modifier(source, 0) && !(allow_negate && hlsl_scalar_modifier(source, 1))) {
        return false;
    }
    if (source->type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
        source->register_index >= 0 && source->register_index < ctx->temp_state_count &&
        hlsl_register_is_scrambled(ctx, node.instruction, source->register_index)) {
        return false;
    }
    if (!hlsl_scalar_value(ctx, node.instruction, operand, node.lane, value)) {
        return false;
    }
    if (negate) {
        *negate = source->has_neg;
    }
    return true;
}

/* A finite nonzero coefficient is copied from the decoded literal, including
 * its sign. Negation is source construction, never normalization of DXBC. */
static bool coefficient(const DXBCOperand *operand, int lane, uint32_t *bits) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        operand->register_index_dim ||
        (operand->imm_value_count != 1 && operand->imm_value_count != 4) ||
        operand->immediate_word_count != operand->imm_value_count) {
        return false;
    }
    const int component = usil_operand_source_component(operand, lane);
    if (component < 0 || component > 3) {
        return false;
    }
    const int word = operand->imm_value_count == 1 ? 0 : component;
    const uint32_t value = operand->imm_values[word];
    if (value != operand->immediate_words[word] || !(value & UINT32_C(0x7fffffff)) ||
        (value & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000)) {
        return false;
    }
    *bits = value;
    return true;
}

static bool product(CubicSearch *search, CubicNode node, HLSLScalarValue *value, uint32_t *bits) {
    const USILInstruction *instruction = &search->ctx->program->instructions[node.instruction];
    for (int literal = 1; literal <= 2; ++literal) {
        bool negate = false;
        if (coefficient(&instruction->operands[literal], node.lane, bits) &&
            source_value(search, node, 3 - literal, value, true, &negate)) {
            *bits ^= negate ? UINT32_C(0x80000000) : 0;
            return true;
        }
    }
    return false;
}

static bool definition(CubicSearch *search, const HLSLScalarValue *value, CubicNode *node) {
    if (value->operand.type != OPERAND_TYPE_TEMP || value->variable < 0 ||
        value->variable >= search->ctx->ssa.ssa_var_count) {
        return false;
    }
    const int index = search->ctx->ssa.ssa_var_defs[value->variable];
    if (index < 0 || index > search->entry.last ||
        search->entry.last - index >= CUBIC_REGION_LIMIT) {
        return false;
    }
    *node = (CubicNode){.instruction = index, .lane = value->component};
    return true;
}

static bool cube(CubicSearch *search,
    const HLSLScalarValue *value,
    HLSLScalarValue inputs[3],
    uint32_t coefficients[2]) {
    CubicNode node;
    if (!definition(search, value, &node) || !own_node(search, node, USIL_OP_MUL, 3)) {
        return false;
    }
    /* Only a pair of MULs is admitted, with no exponent or reassociation claim. */
    for (int square_operand = 1; square_operand <= 2; ++square_operand) {
        CubicSearch candidate = *search;
        uint32_t root_coefficients[2];
        HLSLScalarValue root;
        HLSLScalarValue squared;
        CubicNode square;
        HLSLScalarValue factors[2];
        if (!source_value(&candidate, node, square_operand, &squared, false, NULL) ||
            !source_value(&candidate, node, 3 - square_operand, &root, false, NULL) ||
            !definition(&candidate, &squared, &square) ||
            !own_node(&candidate, square, USIL_OP_MUL, 3) ||
            !source_value(&candidate, square, 1, &factors[0], false, NULL) ||
            !source_value(&candidate, square, 2, &factors[1], false, NULL) ||
            !hlsl_scalar_equal(&root, &factors[0]) || !hlsl_scalar_equal(&root, &factors[1])) {
            continue;
        }
        CubicNode full;
        CubicNode half;
        HLSLScalarValue partial;
        if (!definition(&candidate, &root, &full) || !own_node(&candidate, full, USIL_OP_MAD, 4) ||
            !product(&candidate, full, &inputs[2], &root_coefficients[1]) ||
            !source_value(&candidate, full, 3, &partial, false, NULL) ||
            !definition(&candidate, &partial, &half) ||
            !own_node(&candidate, half, USIL_OP_MAD, 4) ||
            !product(&candidate, half, &inputs[1], &root_coefficients[0]) ||
            !source_value(&candidate, half, 3, &inputs[0], false, NULL)) {
            continue;
        }
        *search = candidate;
        coefficients[0] = root_coefficients[0];
        coefficients[1] = root_coefficients[1];
        return true;
    }
    return false;
}

static bool row(CubicSearch *search, CubicNode output, unsigned axis, HLSLScalarValue values[3]) {
    CubicNode partial_node;
    CubicNode scaled_node;
    HLSLScalarValue partial;
    HLSLScalarValue scaled;
    bool subtract = false;
    uint32_t *matrix = search->entry.matrix[axis];
    if (!(own_node(search, output, USIL_OP_MAD, 4) &&
            product(search, output, &values[2], &matrix[2]) &&
            source_value(search, output, 3, &partial, false, NULL) &&
            definition(search, &partial, &partial_node) &&
            own_node(search, partial_node, USIL_OP_MAD, 4) &&
            product(search, partial_node, &values[0], &matrix[0]) &&
            source_value(search, partial_node, 3, &scaled, true, &subtract) &&
            definition(search, &scaled, &scaled_node) &&
            own_node(search, scaled_node, USIL_OP_MUL, 3) &&
            product(search, scaled_node, &values[1], &matrix[1]))) {
        return false;
    }
    matrix[1] ^= subtract ? UINT32_C(0x80000000) : 0;
    return true;
}

static bool output_nodes(HLSLEmitterContext *ctx, int last, CubicNode nodes[3]) {
    const DXBCOperand *output = &ctx->program->instructions[last].operands[0];
    if (!destination(ctx, output) || (output->destination_mask & 128)) {
        return false;
    }
    unsigned found = 0;
    for (int index = last; index >= 0 && last - index < CUBIC_REGION_LIMIT; --index) {
        const DXBCOperand *write = &ctx->program->instructions[index].operands[0];
        if (write->type != output->type || write->register_index != output->register_index) {
            continue;
        }
        const unsigned mask = usil_operand_destination_lane_mask(write);
        for (int lane = 0; lane < 3; ++lane) {
            if ((mask & (1u << lane)) && !(found & (1u << lane))) {
                nodes[lane] = (CubicNode){.instruction = index, .lane = lane};
                found |= 1u << lane;
            }
        }
        if (found == 7) {
            return true;
        }
    }
    return false;
}

static bool closed_region(CubicSearch *search) {
    HLSLEmitterContext *ctx = search->ctx;
    CubicEntry *entry = &search->entry;
    for (unsigned input = 0; input < 3; ++input) {
        const HLSLScalarValue *value = &entry->inputs[input];
        if (value->operand.type == OPERAND_TYPE_TEMP &&
            ctx->ssa.ssa_var_defs[value->variable] >= entry->first) {
            return false;
        }
    }
    for (int index = entry->first; index <= entry->last; ++index) {
        const DXBCOperand *write = &ctx->program->instructions[index].operands[0];
        unsigned mask = usil_operand_destination_lane_mask(write);
        if (mask != search->owned[entry->last - index]) {
            return false;
        }
        if (write->type != OPERAND_TYPE_TEMP) {
            continue;
        }
        for (int later = index + 1; later <= entry->last; ++later) {
            const DXBCOperand *next = &ctx->program->instructions[later].operands[0];
            if (next->type == write->type && next->register_index == write->register_index) {
                mask &= ~(unsigned)usil_operand_destination_lane_mask(next);
            }
        }
        if (entry->destination.type == write->type &&
            entry->destination.register_index == write->register_index) {
            mask &= ~7u;
        }
        if (mask && !hlsl_compiler_temp_lanes_dead_in_cfg(
                        ctx, entry->last + 1, write->register_index, mask)) {
            return false;
        }
    }
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int last, CubicEntry *entry) {
    if (last < 0 || last >= ctx->program->instruction_count ||
        ctx->program->instructions[last].opcode != USIL_OP_MAD) {
        return false;
    }
    CubicNode outputs[3];
    if (!output_nodes(ctx, last, outputs)) {
        return false;
    }
    CubicSearch search = {.ctx = ctx, .entry = {.first = last, .last = last}};
    search.entry.destination = ctx->program->instructions[last].operands[0];
    search.entry.destination.destination_mask = 112;
    for (unsigned axis = 0; axis < 3; ++axis) {
        HLSLScalarValue values[3];
        if (!row(&search, outputs[axis], axis, values)) {
            return false;
        }
        for (unsigned root = 0; root < 3; ++root) {
            if (axis == 0) {
                search.entry.cubes[root] = values[root];
            } else if (!hlsl_scalar_equal(&search.entry.cubes[root], &values[root])) {
                return false;
            }
        }
    }
    for (unsigned root = 0; root < 3; ++root) {
        HLSLScalarValue inputs[3];
        if (!cube(
                &search, &search.entry.cubes[root], inputs, search.entry.root_coefficients[root])) {
            return false;
        }
        for (unsigned input = 0; input < 3; ++input) {
            if (root == 0) {
                search.entry.inputs[input] = inputs[input];
            } else if (!hlsl_scalar_equal(&search.entry.inputs[input], &inputs[input])) {
                return false;
            }
        }
    }
    if (!closed_region(&search)) {
        return false;
    }
    *entry = search.entry;
    return true;
}

bool hlsl_cubic_color_matches(HLSLEmitterContext *ctx, int last) {
    CubicEntry entry;
    return supported_context(ctx) && matches(ctx, last, &entry);
}

bool hlsl_cubic_color_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->cubic_color_plan) {
        return false;
    }
    if (!supported_context(ctx)) {
        return true;
    }
    struct HLSLCubicColorPlan *plan = NULL;
    for (int last = 0; last < ctx->program->instruction_count; ++last) {
        if (plan && plan->count == CUBIC_PLAN_LIMIT) {
            break;
        }
        CubicEntry entry;
        if (!matches(ctx, last, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        static const char *const roles[CUBIC_NAME_COUNT] = {
            "inputs", "root0", "root1", "root2", "cube0", "cube1", "cube2", "output"};
        for (unsigned name = 0; name < CUBIC_NAME_COUNT; ++name) {
            char candidate[80];
            const int length = snprintf(
                candidate, sizeof(candidate), "dxbc_cubic_%s_%d", roles[name], entry.first);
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
        CubicEntry entry = plan->entries[index];
        if (hlsl_compiler_claim_region(ctx, entry.first, entry.last)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->cubic_color_plan = plan;
    return true;
}

void hlsl_cubic_color_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->cubic_color_plan);
        ctx->cubic_color_plan = NULL;
    }
}

static bool append_term(StringBuilder *source, uint32_t coefficient, const char *value) {
    char literal[96];
    if (!format_float_bits_hlsl(coefficient & UINT32_C(0x7fffffff), literal, sizeof(literal))) {
        return false;
    }
    sb_appendf(source, " %c %s * %s", coefficient >> 31 ? '-' : '+', value, literal);
    return sb_ok(source);
}

static bool emit_entry(HLSLEmitterContext *ctx, const CubicEntry *entry) {
    char inputs[3][256];
    for (unsigned input = 0; input < 3; ++input) {
        format_operand_hlsl(ctx,
            &entry->inputs[input].operand,
            false,
            false,
            16,
            false,
            inputs[input],
            sizeof(inputs[input]));
    }
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "float3 %s = float3(%s, %s, %s);\n",
        entry->names[0],
        inputs[0],
        inputs[1],
        inputs[2]);
    for (unsigned root = 0; root < 3; ++root) {
        char operand[128];
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "float %s = %s.x", entry->names[1 + root], entry->names[0]);
        const int length = snprintf(operand, sizeof(operand), "%s.y", entry->names[0]);
        if (length < 0 || (size_t)length >= sizeof(operand)) {
            return false;
        }
        if (!append_term(ctx->sb, entry->root_coefficients[root][0], operand)) {
            return false;
        }
        sb_append(ctx->sb, ";\n");
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s", entry->names[1 + root]);
        sb_append(ctx->sb, entry->root_coefficients[root][1] >> 31 ? " -= " : " += ");
        char literal[96];
        if (!format_float_bits_hlsl(entry->root_coefficients[root][1] & UINT32_C(0x7fffffff),
                literal,
                sizeof(literal))) {
            return false;
        }
        sb_appendf(ctx->sb, "%s.z * %s;\n", entry->names[0], literal);
    }
    for (unsigned root = 0; root < 3; ++root) {
        const char *value = entry->names[1 + root];
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(
            ctx->sb, "float %s = %s * %s * %s;\n", entry->names[4 + root], value, value, value);
    }
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float3 %s;\n", entry->names[7]);
    for (unsigned axis = 0; axis < 3; ++axis) {
        char literal[96];
        if (!format_float_bits_hlsl(entry->matrix[axis][0], literal, sizeof(literal))) {
            return false;
        }
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(
            ctx->sb, "%s.%c = %s * %s", entry->names[7], "xyz"[axis], entry->names[4], literal);
        for (unsigned term = 1; term < 3; ++term) {
            if (!append_term(ctx->sb, entry->matrix[axis][term], entry->names[4 + term])) {
                return false;
            }
        }
        sb_append(ctx->sb, ";\n");
    }
    const DXBCOperand *result = &entry->destination;
    char output[256];
    format_native_dest_operand_hlsl(
        ctx, result, result->destination_mask, false, output, sizeof(output));
    const HLSLBackingStorage storage =
        hlsl_operand_backing_storage(ctx, result, result->destination_mask, true);
    if (storage == HLSL_BACKING_STORAGE_INVALID || storage == HLSL_BACKING_STORAGE_MIXED) {
        return false;
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s = %s%s%s;\n", output, cast, entry->names[7], cast[0] ? ")" : "");
    return sb_ok(ctx->sb);
}

int hlsl_cubic_color_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLCubicColorPlan *plan = ctx->cubic_color_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        if (instruction == plan->entries[index].first) {
            return emit_entry(ctx, &plan->entries[index]) ? 1 : -1;
        }
    }
    return 0;
}
