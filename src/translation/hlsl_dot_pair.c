// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_dot_pair.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>

enum { DOT_PAIR_NODES = 3, DOT_PAIR_LIMIT = 16 };

typedef enum {
    DOT_PAIR_LENGTH,
    DOT_PAIR_CLAMP,
    DOT_PAIR_ZERO_TEST,
    DOT_PAIR_AFFINE_LENGTH
} DotPairKind;

typedef struct {
    int first;
    DotPairKind kind;
    char length_name[96];
    char vector_name[96];
} DotPairEntry;

struct HLSLDotPairPlan {
    DotPairEntry entries[DOT_PAIR_LIMIT];
    unsigned count;
};

static int node_count(DotPairKind kind) {
    return kind == DOT_PAIR_ZERO_TEST || kind == DOT_PAIR_AFFINE_LENGTH ? 4 : DOT_PAIR_NODES;
}

static bool node_supported(HLSLEmitterContext *ctx, int index, int block, int operands, int width) {
    const USILInstruction *instruction = ctx->program->instructions + index;
    const DXBCOperand *destination = &instruction->operands[0];
    return instruction->operand_count == operands && !instruction->saturate &&
           !instruction->precise_mask &&
           instruction->condition_test == DXBC_INSTRUCTION_TEST_NONE && block >= 0 &&
           ctx->cfg.instruction_block[index] == block && !ctx->skip_instruction[index] &&
           hlsl_scalar_modifier(destination, 0) && destination->type == OPERAND_TYPE_TEMP &&
           hlsl_scalar_register(ctx, destination) && !(destination->destination_mask & ~240) &&
           get_mask_component_count(destination->destination_mask) == width;
}

static bool zero_test_matches(HLSLEmitterContext *ctx, int first) {
    if (first > ctx->program->instruction_count - 4) {
        return false;
    }
    static const USILOpcode opcodes[4] = {USIL_OP_DP3, USIL_OP_DP3, USIL_OP_EQ, USIL_OP_AND};
    const USILInstruction *code = ctx->program->instructions + first;
    const int block = ctx->cfg.instruction_block[first];
    for (int node = 0; node < 4; ++node) {
        if (code[node].opcode != opcodes[node] ||
            !node_supported(ctx, first + node, block, 3, node == 2 ? 2 : 1)) {
            return false;
        }
        for (int operand = 1; operand < 3; ++operand) {
            if (!hlsl_scalar_modifier(&code[node].operands[operand], 0)) {
                return false;
            }
        }
    }
    const DXBCOperand *zero = &code[2].operands[2];
    if (zero->type != OPERAND_TYPE_IMMEDIATE32 || zero->register_index_dim ||
        zero->imm_value_count != 4 || zero->immediate_word_count != 4) {
        return false;
    }
    for (unsigned word = 0; word < 4; ++word) {
        if (zero->imm_values[word] || zero->immediate_words[word]) {
            return false;
        }
    }
    for (int node = 0; node < 2; ++node) {
        for (int lane = 0; lane < 3; ++lane) {
            HLSLScalarValue left;
            HLSLScalarValue right;
            if (!hlsl_scalar_value(ctx, first + node, 1, lane, &left) ||
                !hlsl_scalar_value(ctx, first + node, 2, lane, &right) ||
                !hlsl_scalar_equal(&left, &right)) {
                return false;
            }
            if (left.variable >= 0) {
                const int definition = ctx->ssa.ssa_var_defs[left.variable];
                /* Incoming phi values exist before this region; entry values
                 * without a definition cannot establish stable inputs. */
                if (definition >= first ||
                    (definition < 0 && definition != HLSL_DEFINITION_AMBIGUOUS)) {
                    return false;
                }
            }
        }
    }
    const DXBCOperand *output = &code[3].operands[0];
    int lane = 0;
    while (!(output->destination_mask & (16 << lane))) {
        ++lane;
    }
    HLSLScalarValue predicates[2];
    int definitions[2];
    for (int operand = 1; operand <= 2; ++operand) {
        HLSLScalarValue dot;
        HLSLScalarValue *predicate = predicates + operand - 1;
        if (!hlsl_scalar_value(ctx, first + 3, operand, lane, predicate) ||
            predicate->variable < 0 || ctx->ssa.ssa_var_defs[predicate->variable] != first + 2 ||
            !hlsl_scalar_value(ctx, first + 2, 1, predicate->component, &dot) || dot.variable < 0) {
            return false;
        }
        definitions[operand - 1] = ctx->ssa.ssa_var_defs[dot.variable];
    }
    if (hlsl_scalar_equal(predicates, predicates + 1) ||
        !((definitions[0] == first && definitions[1] == first + 1) ||
            (definitions[1] == first && definitions[0] == first + 1))) {
        return false;
    }
    const int variable = hlsl_scalar_variable(ctx, first + 3, 0, lane);
    if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
        ctx->ssa.ssa_var_defs[variable] != first + 3) {
        return false;
    }
    for (int node = 0; node < 3; ++node) {
        const DXBCOperand *destination = &code[node].operands[0];
        unsigned scratch = usil_operand_destination_lane_mask(destination);
        if (destination->register_index == output->register_index) {
            scratch &= ~usil_operand_destination_lane_mask(output);
        }
        if (scratch && !hlsl_compiler_temp_lanes_dead_in_cfg(
                           ctx, first + 4, destination->register_index, scratch)) {
            return false;
        }
    }
    return true;
}

static bool buffer_vector(HLSLEmitterContext *ctx, const DXBCOperand *operand) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_CONSTANT_BUFFER ||
        operand->register_index < 0 || operand->rel_offset0 < 0 ||
        operand->register_index_dim != 2 || !operand->index_has_immediate[0] ||
        !operand->index_has_immediate[1] || operand->index_representations[0] ||
        operand->index_representations[1] || operand->index_value_exceeds_int[0] ||
        operand->index_value_exceeds_int[1] ||
        operand->index_values[0] != (unsigned)operand->register_index ||
        operand->index_values[1] != (unsigned)operand->rel_offset0) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (usil_operand_source_component(operand, lane) != lane) {
            return false;
        }
    }
    int declarations = 0;
    for (int index = 0; index < ctx->program->cbuffer_count; ++index) {
        const USILConstantBuffer *buffer = &ctx->program->cbuffers[index];
        if (buffer->reg_idx == operand->register_index) {
            if (buffer->dynamic_indexed || buffer->size <= operand->rel_offset0) {
                return false;
            }
            ++declarations;
        }
    }
    return declarations == 1;
}

static bool affine_lengths_match(HLSLEmitterContext *ctx, int first) {
    if (first > ctx->program->instruction_count - 4) {
        return false;
    }
    static const USILOpcode opcodes[4] = {USIL_OP_DP3, USIL_OP_MAD, USIL_OP_DP3, USIL_OP_SQRT};
    static const int operands[4] = {3, 4, 3, 2};
    static const int widths[4] = {1, 3, 1, 2};
    const USILInstruction *code = ctx->program->instructions + first;
    const int block = ctx->cfg.instruction_block[first];
    for (int node = 0; node < 4; ++node) {
        if (code[node].opcode != opcodes[node] ||
            !node_supported(ctx, first + node, block, operands[node], widths[node])) {
            return false;
        }
        for (int operand = 1; operand < operands[node]; ++operand) {
            if (!hlsl_scalar_modifier(
                    code[node].operands + operand, node == 1 && operand == 3 ? 1u : 0u)) {
                return false;
            }
        }
    }
    const DXBCOperand *scale = code[1].operands + 2;
    if (code[1].operands[0].destination_mask != 112 || scale->type != OPERAND_TYPE_IMMEDIATE32 ||
        scale->register_index_dim || (scale->imm_value_count != 1 && scale->imm_value_count != 4) ||
        scale->imm_value_count != scale->immediate_word_count) {
        return false;
    }
    for (int word = 0; word < scale->imm_value_count; ++word) {
        if (scale->imm_values[word] != scale->immediate_words[word]) {
            return false;
        }
    }
    DXBCOperand center = code[1].operands[3];
    center.has_neg = false;
    center.extended_token_count = 0;
    center.extended_tokens = NULL;
    /* The fourth source component is inactive in the three-lane MAD. */
    center.swizzle[3] = 3;
    if (!buffer_vector(ctx, &center)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        HLSLScalarValue left;
        HLSLScalarValue right;
        HLSLScalarValue affine;
        if (!hlsl_scalar_value(ctx, first, 1, lane, &left) ||
            !hlsl_scalar_value(ctx, first, 2, lane, &right) || !hlsl_scalar_equal(&left, &right) ||
            !hlsl_scalar_value(ctx, first + 1, 1, lane, &affine)) {
            return false;
        }
        const HLSLScalarValue *incoming[] = {&left, &affine};
        for (unsigned source = 0; source < 2; ++source) {
            const HLSLScalarValue *value = incoming[source];
            if (value->operand.type == OPERAND_TYPE_TEMP &&
                (value->variable < 0 || ctx->ssa.ssa_var_defs[value->variable] < 0 ||
                    ctx->ssa.ssa_var_defs[value->variable] >= first)) {
                return false;
            }
        }
        if (!hlsl_scalar_value(ctx, first + 2, 1, lane, &left) ||
            !hlsl_scalar_value(ctx, first + 2, 2, lane, &right) ||
            !hlsl_scalar_equal(&left, &right) || left.operand.type != OPERAND_TYPE_TEMP ||
            left.component != lane || left.variable < 0 ||
            ctx->ssa.ssa_var_defs[left.variable] != first + 1) {
            return false;
        }
    }
    const DXBCOperand *output = code[3].operands;
    unsigned roots = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(output->destination_mask & (16 << lane))) {
            continue;
        }
        HLSLScalarValue root;
        if (!hlsl_scalar_value(ctx, first + 3, 1, lane, &root) || root.variable < 0) {
            return false;
        }
        const int definition = ctx->ssa.ssa_var_defs[root.variable];
        const unsigned bit = definition == first ? 1u : definition == first + 2 ? 2u : 0u;
        if (!bit || (roots & bit)) {
            return false;
        }
        roots |= bit;
    }
    for (int node = 0; node < 3; ++node) {
        const DXBCOperand *destination = code[node].operands;
        unsigned scratch = usil_operand_destination_lane_mask(destination);
        if (destination->register_index == output->register_index) {
            scratch &= ~usil_operand_destination_lane_mask(output);
        }
        if (scratch && !hlsl_compiler_temp_lanes_dead_in_cfg(
                           ctx, first + 4, destination->register_index, scratch)) {
            return false;
        }
    }
    return roots == 3;
}

static bool clamped_vectors(HLSLEmitterContext *ctx, int first) {
    HLSLScalarValue shared[3];
    for (int node = 0; node < 2; ++node) {
        for (int operand = 1; operand <= 2; ++operand) {
            const DXBCOperand *source = &ctx->program->instructions[first + node].operands[operand];
            if (!hlsl_scalar_modifier(source, 0)) {
                return false;
            }
            for (int lane = 0; lane < 3; ++lane) {
                HLSLScalarValue value;
                if (!hlsl_scalar_value(ctx, first + node, operand, lane, &value) ||
                    (value.operand.type == OPERAND_TYPE_TEMP &&
                        (value.variable < 0 || ctx->ssa.ssa_var_defs[value.variable] < 0 ||
                            ctx->ssa.ssa_var_defs[value.variable] >= first))) {
                    return false;
                }
                if (operand == 2) {
                    if (node == 0) {
                        shared[lane] = value;
                    } else if (!hlsl_scalar_equal(shared + lane, &value)) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static bool clamp_limits(const DXBCOperand *operand, unsigned mask) {
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        operand->register_index_dim || operand->imm_value_count != 4 ||
        operand->immediate_word_count != 4) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t bits = operand->imm_values[lane];
        if (bits != operand->immediate_words[lane] ||
            usil_operand_source_component(operand, lane) != lane ||
            (mask & (1u << lane) ? bits >= UINT32_C(0x7f800000) : bits != 0)) {
            return false;
        }
    }
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int first, DotPairKind *kind) {
    const USILProgram *program = ctx->program;
    if (first < 0 || first > program->instruction_count - DOT_PAIR_NODES) {
        return false;
    }
    const USILInstruction *code = program->instructions + first;
    if (code[1].opcode == USIL_OP_MAD && affine_lengths_match(ctx, first)) {
        *kind = DOT_PAIR_AFFINE_LENGTH;
        return true;
    }
    if (code[2].opcode == USIL_OP_EQ) {
        if (!zero_test_matches(ctx, first)) {
            return false;
        }
        *kind = DOT_PAIR_ZERO_TEST;
        return true;
    }
    const bool length = code[2].opcode == USIL_OP_SQRT;
    const USILOpcode dot = length ? USIL_OP_DP4 : USIL_OP_DP3;
    if (code[0].opcode != dot || code[1].opcode != dot ||
        (!length && code[2].opcode != USIL_OP_MAX)) {
        return false;
    }
    const int block = ctx->cfg.instruction_block[first];
    for (int node = 0; node < DOT_PAIR_NODES; ++node) {
        if (!node_supported(
                ctx, first + node, block, node == 2 && length ? 2 : 3, node == 2 ? 2 : 1)) {
            return false;
        }
    }
    const DXBCOperand *output = &code[2].operands[0];
    const DXBCOperand *roots = &code[2].operands[1];
    if (!hlsl_scalar_modifier(roots, 0)) {
        return false;
    }
    if (!length &&
        (!clamped_vectors(ctx, first) ||
            !clamp_limits(&code[2].operands[2], usil_operand_destination_lane_mask(output)))) {
        return false;
    }
    int next_lane = 0;
    for (int node = 0; node < 2; ++node) {
        const DXBCOperand *left = &code[node].operands[1];
        const DXBCOperand *right = &code[node].operands[2];
        const DXBCOperand *destination = &code[node].operands[0];
        if (length && (!buffer_vector(ctx, left) || !buffer_vector(ctx, right) ||
                          left->register_index != right->register_index ||
                          left->rel_offset0 != right->rel_offset0)) {
            return false;
        }
        while (!(output->destination_mask & (16 << next_lane))) {
            ++next_lane;
        }
        HLSLScalarValue root;
        if (!hlsl_scalar_value(ctx, first + 2, 1, next_lane, &root) || root.variable < 0 ||
            ctx->ssa.ssa_var_defs[root.variable] != first + node) {
            return false;
        }
        ++next_lane;
        unsigned scratch = usil_operand_destination_lane_mask(destination);
        if (destination->register_index == output->register_index) {
            scratch &= ~usil_operand_destination_lane_mask(output);
        }
        if (scratch && !hlsl_compiler_temp_lanes_dead_in_cfg(
                           ctx, first + DOT_PAIR_NODES, destination->register_index, scratch)) {
            return false;
        }
    }
    *kind = length ? DOT_PAIR_LENGTH : DOT_PAIR_CLAMP;
    return true;
}

bool hlsl_dot_pair_matches(HLSLEmitterContext *ctx, int first) {
    DotPairKind kind;
    return hlsl_scalar_graph_supported(ctx) && matches(ctx, first, &kind);
}

bool hlsl_dot_pair_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->dot_pair_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx)) {
        return true;
    }
    struct HLSLDotPairPlan *plan = NULL;
    for (int first = 0; first <= ctx->program->instruction_count - DOT_PAIR_NODES; ++first) {
        if (plan && plan->count == DOT_PAIR_LIMIT) {
            break;
        }
        DotPairKind kind;
        if (!matches(ctx, first, &kind)) {
            continue;
        }
        const int nodes = node_count(kind);
        const DXBCOperand *output = &ctx->program->instructions[first + nodes - 1].operands[0];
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
        DotPairEntry entry = {.first = first, .kind = kind};
        if (kind == DOT_PAIR_AFFINE_LENGTH) {
            char name[80];
            char *names[2] = {entry.length_name, entry.vector_name};
            static const char *const labels[2] = {"length", "length_vector"};
            for (unsigned index = 0; index < 2; ++index) {
                const int length = snprintf(name, sizeof(name), "dxbc_%s_%d", labels[index], first);
                if (length < 0 || (size_t)length >= sizeof(name) ||
                    !hlsl_allocate_interface_name(ctx, name, names[index])) {
                    free(plan);
                    return false;
                }
            }
        }
        plan->entries[plan->count++] = entry;
        first += nodes - 1;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const DotPairEntry entry = plan->entries[index];
        const int first = entry.first;
        if (hlsl_compiler_claim_region(ctx, first, first + node_count(entry.kind) - 1)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->dot_pair_plan = plan;
    return true;
}

void hlsl_dot_pair_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->dot_pair_plan);
        ctx->dot_pair_plan = NULL;
    }
}

static int emit_zero_test(HLSLEmitterContext *ctx, const USILInstruction *code) {
    char vectors[2][256];
    for (int node = 0; node < 2; ++node) {
        format_operand_hlsl(ctx,
            &code[node].operands[1],
            false,
            false,
            112,
            false,
            vectors[node],
            sizeof(vectors[node]));
    }
    const DXBCOperand *output = &code[3].operands[0];
    char destination[256];
    format_native_dest_operand_hlsl(
        ctx, output, output->destination_mask, false, destination, sizeof(destination));
    const HLSLBackingStorage storage =
        hlsl_operand_backing_storage(ctx, output, output->destination_mask, true);
    if (storage == HLSL_BACKING_STORAGE_MIXED || storage == HLSL_BACKING_STORAGE_INVALID) {
        return -1;
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_FLOAT  ? "asfloat("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %s((dot(%s, %s) == 0.0f) && (dot(%s, %s) == 0.0f) ? 0xFFFFFFFFu : 0u)%s;\n",
        destination,
        cast,
        vectors[0],
        vectors[0],
        vectors[1],
        vectors[1],
        cast[0] ? ")" : "");
    return sb_ok(ctx->sb) ? 1 : -1;
}

static int emit_affine_lengths(HLSLEmitterContext *ctx, const DotPairEntry *entry) {
    const int first = entry->first;
    const USILInstruction *code = ctx->program->instructions + first;
    const DXBCOperand *output = code[3].operands;
    char original[256];
    char arguments[3][256];
    char destination[256];
    format_operand_hlsl(
        ctx, code[0].operands + 1, false, false, 112, false, original, sizeof(original));
    for (int operand = 1; operand <= 3; ++operand) {
        format_operand_hlsl(ctx,
            code[1].operands + operand,
            false,
            false,
            112,
            false,
            arguments[operand - 1],
            sizeof(arguments[operand - 1]));
    }
    format_native_dest_operand_hlsl(
        ctx, output, output->destination_mask, false, destination, sizeof(destination));
    if (!sb_ok(ctx->sb)) {
        return -1;
    }
    char values[2][160];
    unsigned next = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(output->destination_mask & (16 << lane))) {
            continue;
        }
        HLSLScalarValue root;
        if (next >= 2 || !hlsl_scalar_value(ctx, first + 3, 1, lane, &root) || root.variable < 0) {
            return -1;
        }
        const int definition = ctx->ssa.ssa_var_defs[root.variable];
        if (definition != first && definition != first + 2) {
            return -1;
        }
        const bool original_root = definition == first;
        if (!hlsl_format_checked(ctx,
                values[next++],
                sizeof(values[0]),
                original_root ? "%s" : "length(%s)",
                original_root ? entry->length_name : entry->vector_name)) {
            return -1;
        }
    }
    const HLSLBackingStorage storage =
        hlsl_operand_backing_storage(ctx, output, output->destination_mask, true);
    if (next != 2 || storage == HLSL_BACKING_STORAGE_MIXED ||
        storage == HLSL_BACKING_STORAGE_INVALID) {
        return -1;
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float %s = length(%s);\n", entry->length_name, original);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "float3 %s = mad(%s, %s, %s);\n",
        entry->vector_name,
        arguments[0],
        arguments[1],
        arguments[2]);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %sfloat2(%s, %s)%s;\n",
        destination,
        cast,
        values[0],
        values[1],
        cast[0] ? ")" : "");
    return sb_ok(ctx->sb) ? 1 : -1;
}

int hlsl_dot_pair_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLDotPairPlan *plan = ctx->dot_pair_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const DotPairEntry *entry = plan->entries + index;
        const int first = entry->first;
        if (instruction != first) {
            continue;
        }
        const USILInstruction *code = ctx->program->instructions + first;
        if (entry->kind == DOT_PAIR_ZERO_TEST) {
            return emit_zero_test(ctx, code);
        }
        if (entry->kind == DOT_PAIR_AFFINE_LENGTH) {
            return emit_affine_lengths(ctx, entry);
        }
        const DXBCOperand *output = &code[2].operands[0];
        char values[2][800];
        char destination[256];
        int lane = 0;
        for (int node = 0; node < 2; ++node) {
            char left[256];
            format_operand_hlsl(ctx,
                &code[node].operands[1],
                false,
                false,
                entry->kind == DOT_PAIR_LENGTH ? 240 : 112,
                false,
                left,
                sizeof(left));
            if (entry->kind == DOT_PAIR_LENGTH) {
                hlsl_format_checked(ctx, values[node], sizeof(values[node]), "length(%s)", left);
            } else {
                char right[256];
                char limit[256];
                while (!(output->destination_mask & (16 << lane))) {
                    ++lane;
                }
                format_operand_hlsl(
                    ctx, &code[node].operands[2], false, false, 112, false, right, sizeof(right));
                format_operand_hlsl(ctx,
                    &code[2].operands[2],
                    false,
                    false,
                    16 << lane,
                    false,
                    limit,
                    sizeof(limit));
                hlsl_format_checked(ctx,
                    values[node],
                    sizeof(values[node]),
                    "max(dot(%s, %s), %s)",
                    left,
                    right,
                    limit);
                ++lane;
            }
        }
        format_native_dest_operand_hlsl(
            ctx, output, output->destination_mask, false, destination, sizeof(destination));
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, output, output->destination_mask, true);
        const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                           : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                  : "";
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
            "%s = %sfloat2(%s, %s)%s;\n",
            destination,
            cast,
            values[0],
            values[1],
            cast[0] ? ")" : "");
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    return 0;
}
