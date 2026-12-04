// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_polar.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    POLAR_NODES = 23,
    POLAR_REGION_LIMIT = 25,
    POLAR_PLAN_LIMIT = 16,
    POLAR_A = -1,
    POLAR_B = -2,
    POLAR_LITERAL = -3,
    POLAR_NEGATE = 1,
    POLAR_ABSOLUTE = 2
};

typedef struct {
    int value;
    unsigned modifier;
    uint32_t literal;
    int word_count;
} PolarSource;

typedef struct {
    USILOpcode opcode;
    unsigned source_count;
    bool commutative_product;
    PolarSource sources[3];
} PolarNode;

/* Standard SM4/SM5 scalar intrinsic normal form, independently compiled in
 * fixtures. Literal words and source edges constrain a source candidate,
 * never bytecode output or a floating-point equivalence certificate. */
static const PolarNode POLAR_GRAPH[POLAR_NODES] = {
    {.opcode = USIL_OP_MAX,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = POLAR_A, .modifier = POLAR_ABSOLUTE},
            {.value = POLAR_B, .modifier = POLAR_ABSOLUTE}}},
    {.opcode = USIL_OP_DIV,
        .source_count = 2,
        .commutative_product = false,
        .sources = {{.value = POLAR_LITERAL, .literal = UINT32_C(0x3f800000), .word_count = 4},
            {.value = 0}}},
    {.opcode = USIL_OP_MIN,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = POLAR_A, .modifier = POLAR_ABSOLUTE},
            {.value = POLAR_B, .modifier = POLAR_ABSOLUTE}}},
    {.opcode = USIL_OP_MUL,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = 1}, {.value = 2}}},
    {.opcode = USIL_OP_MUL,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = 3}, {.value = 3}}},
    {.opcode = USIL_OP_MAD,
        .source_count = 3,
        .commutative_product = true,
        .sources = {{.value = 4},
            {.value = POLAR_LITERAL, .literal = UINT32_C(0x3caaae5f), .word_count = 1},
            {.value = POLAR_LITERAL, .literal = UINT32_C(0xbdae5a36), .word_count = 1}}},
    {.opcode = USIL_OP_MAD,
        .source_count = 3,
        .commutative_product = true,
        .sources = {{.value = 4},
            {.value = 5},
            {.value = POLAR_LITERAL, .literal = UINT32_C(0x3e3876e2), .word_count = 1}}},
    {.opcode = USIL_OP_MAD,
        .source_count = 3,
        .commutative_product = true,
        .sources = {{.value = 4},
            {.value = 6},
            {.value = POLAR_LITERAL, .literal = UINT32_C(0xbea91d04), .word_count = 1}}},
    {.opcode = USIL_OP_MAD,
        .source_count = 3,
        .commutative_product = true,
        .sources = {{.value = 4},
            {.value = 7},
            {.value = POLAR_LITERAL, .literal = UINT32_C(0x3f7ff738), .word_count = 1}}},
    {.opcode = USIL_OP_MUL,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = 3}, {.value = 8}}},
    {.opcode = USIL_OP_MAD,
        .source_count = 3,
        .commutative_product = true,
        .sources = {{.value = 9},
            {.value = POLAR_LITERAL, .literal = UINT32_C(0xc0000000), .word_count = 1},
            {.value = POLAR_LITERAL, .literal = UINT32_C(0x3fc90fdb), .word_count = 1}}},
    {.opcode = USIL_OP_LT,
        .source_count = 2,
        .commutative_product = false,
        .sources = {{.value = POLAR_A, .modifier = POLAR_ABSOLUTE},
            {.value = POLAR_B, .modifier = POLAR_ABSOLUTE}}},
    {.opcode = USIL_OP_AND,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = 11}, {.value = 10}}},
    {.opcode = USIL_OP_MAD,
        .source_count = 3,
        .commutative_product = true,
        .sources = {{.value = 3}, {.value = 8}, {.value = 12}}},
    {.opcode = USIL_OP_LT,
        .source_count = 2,
        .commutative_product = false,
        .sources = {{.value = POLAR_A}, {.value = POLAR_A, .modifier = POLAR_NEGATE}}},
    {.opcode = USIL_OP_AND,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = 14},
            {.value = POLAR_LITERAL, .literal = UINT32_C(0xc0490fdb), .word_count = 1}}},
    {.opcode = USIL_OP_ADD,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = 13}, {.value = 15}}},
    {.opcode = USIL_OP_MIN,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = POLAR_A}, {.value = POLAR_B}}},
    {.opcode = USIL_OP_LT,
        .source_count = 2,
        .commutative_product = false,
        .sources = {{.value = 17}, {.value = 17, .modifier = POLAR_NEGATE}}},
    {.opcode = USIL_OP_MAX,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = POLAR_A}, {.value = POLAR_B}}},
    {.opcode = USIL_OP_GE,
        .source_count = 2,
        .commutative_product = false,
        .sources = {{.value = 19}, {.value = 19, .modifier = POLAR_NEGATE}}},
    {.opcode = USIL_OP_AND,
        .source_count = 2,
        .commutative_product = true,
        .sources = {{.value = 20}, {.value = 18}}},
    {.opcode = USIL_OP_MOVC,
        .source_count = 3,
        .commutative_product = false,
        .sources = {{.value = 21}, {.value = 16, .modifier = POLAR_NEGATE}, {.value = 16}}},
};

typedef struct {
    int first;
    int last;
    int instructions[POLAR_NODES];
    HLSLScalarValue inputs[2];
    DXBCOperand destination;
    char coordinates_name[96];
} PolarEntry;

struct HLSLPolarPlan {
    PolarEntry entries[POLAR_PLAN_LIMIT];
    unsigned count;
};

static int destination_lane(HLSLEmitterContext *ctx, int instruction) {
    const DXBCOperand *operand = &ctx->program->instructions[instruction].operands[0];
    if (!hlsl_scalar_modifier(operand, 0) || operand->type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, operand)) {
        return -1;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (operand->destination_mask == (16 << lane)) {
            const int variable = hlsl_scalar_variable(ctx, instruction, 0, lane);
            return variable >= 0 && variable < ctx->ssa.ssa_var_count &&
                           ctx->ssa.ssa_var_defs[variable] == instruction
                       ? lane
                       : -1;
        }
    }
    return -1;
}

static bool source_matches(HLSLEmitterContext *ctx,
    int instruction,
    int operand,
    int lane,
    const PolarSource *expected,
    const PolarEntry *entry,
    const int variables[POLAR_NODES]) {
    const DXBCOperand *source = &ctx->program->instructions[instruction].operands[operand];
    if (!hlsl_scalar_modifier(source, expected->modifier)) {
        return false;
    }
    if (expected->value == POLAR_LITERAL) {
        if (source->type != OPERAND_TYPE_IMMEDIATE32 || source->register_index_dim ||
            source->imm_value_count != expected->word_count ||
            source->immediate_word_count != expected->word_count) {
            return false;
        }
        for (int word = 0; word < expected->word_count; ++word) {
            if (source->imm_values[word] != expected->literal ||
                source->immediate_words[word] != expected->literal) {
                return false;
            }
        }
        return true;
    }
    HLSLScalarValue key;
    if (!hlsl_scalar_value(ctx, instruction, operand, lane, &key)) {
        return false;
    }
    if (expected->value == POLAR_A || expected->value == POLAR_B) {
        return hlsl_scalar_equal(&key, &entry->inputs[expected->value == POLAR_A ? 0 : 1]);
    }
    return expected->value >= 0 && expected->value < POLAR_NODES &&
           key.operand.type == OPERAND_TYPE_TEMP && key.variable == variables[expected->value];
}

static bool radius_gap(HLSLEmitterContext *ctx, int first, const PolarEntry *entry) {
    if (first + 1 >= ctx->program->instruction_count ||
        ctx->cfg.instruction_block[first] != ctx->cfg.instruction_block[entry->first] ||
        ctx->cfg.instruction_block[first + 1] != ctx->cfg.instruction_block[entry->first] ||
        ctx->skip_instruction[first] || ctx->skip_instruction[first + 1]) {
        return false;
    }
    const USILInstruction *code = &ctx->program->instructions[first];
    const int square_lane = destination_lane(ctx, first);
    const int radius_lane = destination_lane(ctx, first + 1);
    if (code[0].opcode != USIL_OP_DP2 || code[0].operand_count != 3 ||
        code[1].opcode != USIL_OP_SQRT || code[1].operand_count != 2 || code[0].saturate ||
        code[1].saturate || code[0].precise_mask || code[1].precise_mask || square_lane < 0 ||
        radius_lane < 0) {
        return false;
    }
    for (int operand = 1; operand <= 2; ++operand) {
        if (!hlsl_scalar_modifier(&code[0].operands[operand], 0)) {
            return false;
        }
        for (int lane = 0; lane < 2; ++lane) {
            HLSLScalarValue key;
            if (!hlsl_scalar_value(ctx, first, operand, lane, &key) ||
                !hlsl_scalar_equal(&key, &entry->inputs[lane])) {
                return false;
            }
        }
    }
    HLSLScalarValue square;
    return hlsl_scalar_modifier(&code[1].operands[1], 0) &&
           hlsl_scalar_value(ctx, first + 1, 1, radius_lane, &square) &&
           square.operand.type == OPERAND_TYPE_TEMP &&
           square.variable == hlsl_scalar_variable(ctx, first, 0, square_lane);
}

/* Only values still held by an owned write can escape beyond this same-block
 * interval. Retained radius writes kill earlier scratch values in that lane. */
static bool closed_scratch(HLSLEmitterContext *ctx, const PolarEntry *entry) {
    for (unsigned node = 0; node + 1 < POLAR_NODES; ++node) {
        const int index = entry->instructions[node];
        const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
        unsigned mask = usil_operand_destination_lane_mask(destination);
        for (int later = index + 1; later <= entry->last; ++later) {
            const DXBCOperand *write = &ctx->program->instructions[later].operands[0];
            if (write->type == OPERAND_TYPE_TEMP &&
                write->register_index == destination->register_index) {
                mask &= ~(unsigned)usil_operand_destination_lane_mask(write);
            }
        }
        if (mask && !hlsl_compiler_temp_lanes_dead_in_cfg(
                        ctx, entry->last + 1, destination->register_index, mask)) {
            return false;
        }
    }
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int first, PolarEntry *candidate) {
    const USILProgram *program = ctx->program;
    if (first < 0 || first > program->instruction_count - POLAR_NODES) {
        return false;
    }
    const int first_lane = destination_lane(ctx, first);
    if (first_lane < 0 || program->instructions[first].opcode != USIL_OP_MAX ||
        program->instructions[first].operand_count != 3) {
        return false;
    }
    for (unsigned orientation = 0; orientation < 2; ++orientation) {
        PolarEntry entry = {.first = first};
        int variables[POLAR_NODES];
        for (unsigned node = 0; node < POLAR_NODES; ++node) {
            variables[node] = -1;
        }
        if (!hlsl_scalar_value(ctx, first, orientation ? 2 : 1, first_lane, &entry.inputs[0]) ||
            !hlsl_scalar_value(ctx, first, orientation ? 1 : 2, first_lane, &entry.inputs[1]) ||
            hlsl_scalar_equal(&entry.inputs[0], &entry.inputs[1])) {
            continue;
        }
        unsigned gap = 0;
        bool valid = true;
        for (unsigned node = 0; valid && node < POLAR_NODES; ++node) {
            int index = first + (int)node + (int)gap;
            if (node == 20 && index < program->instruction_count &&
                program->instructions[index].opcode == USIL_OP_DP2) {
                if (!radius_gap(ctx, index, &entry)) {
                    valid = false;
                    break;
                }
                gap = 2;
                index += 2;
            }
            if (index >= program->instruction_count) {
                valid = false;
                break;
            }
            const USILInstruction *instruction = &program->instructions[index];
            const PolarNode *expected = &POLAR_GRAPH[node];
            const int lane = destination_lane(ctx, index);
            if (instruction->opcode != expected->opcode ||
                instruction->operand_count != (int)expected->source_count + 1 ||
                instruction->precise_mask || instruction->saturate || lane < 0 ||
                ctx->cfg.instruction_block[index] != ctx->cfg.instruction_block[first] ||
                ctx->cfg.instruction_block[index] < 0 || ctx->skip_instruction[index]) {
                valid = false;
                break;
            }
            valid = false;
            for (unsigned swap = 0; !valid && swap <= (unsigned)expected->commutative_product;
                ++swap) {
                bool sources = true;
                for (unsigned operand = 0; sources && operand < expected->source_count; ++operand) {
                    const unsigned selected = swap && operand < 2 ? 1u - operand : operand;
                    sources = source_matches(ctx,
                        index,
                        (int)operand + 1,
                        lane,
                        &expected->sources[selected],
                        &entry,
                        variables);
                }
                valid = sources;
            }
            entry.instructions[node] = index;
            variables[node] = hlsl_scalar_variable(ctx, index, 0, lane);
        }
        if (!valid || entry.instructions[POLAR_NODES - 1] < first) {
            continue;
        }
        entry.last = entry.instructions[POLAR_NODES - 1];
        for (int index = first; valid && index <= entry.last; ++index) {
            const USILInstruction *instruction = &program->instructions[index];
            for (int operand = 0; valid && operand < instruction->operand_count; ++operand) {
                const DXBCOperand *value = &instruction->operands[operand];
                if (value->type == OPERAND_TYPE_TEMP &&
                    (value->register_index < 0 || value->register_index >= ctx->temp_state_count)) {
                    valid = false;
                    break;
                }
                if (value->type == OPERAND_TYPE_TEMP && ctx->inst_reg_is_scrambled &&
                    hlsl_register_is_scrambled(ctx, index, value->register_index)) {
                    valid = false;
                }
            }
        }
        if (!valid) {
            continue;
        }
        entry.destination = program->instructions[entry.last].operands[0];
        if (entry.last - first >= POLAR_REGION_LIMIT || !closed_scratch(ctx, &entry)) {
            continue;
        }
        *candidate = entry;
        return true;
    }
    return false;
}

static bool supported_context(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program) {
        return false;
    }
    const USILProgram *program = ctx->program;
    if (!program->instructions || program->instruction_alloc < program->instruction_count ||
        ctx->cfg.instruction_count != program->instruction_count ||
        ctx->ssa.instruction_count != program->instruction_count ||
        ctx->use_def.instruction_count != program->instruction_count ||
        ctx->temp_state_count < program->temp_count || ctx->temp_state_count > 4096 ||
        ctx->ssa.ssa_var_count <= 0 || ctx->ssa.ssa_var_count > 65536 ||
        (ctx->emit_mode == HLSL_EMIT_MODE_READABLE &&
            (!ctx->has_decomposition || !ctx->decompositions)) ||
        (ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE && ctx->emit_mode != HLSL_EMIT_MODE_READABLE) ||
        program->program_type != DXBC_PROGRAM_TYPE_PIXEL || !program->has_stage_contract ||
        !program->has_parsed_signature_authority || program->shader_model_minor ||
        ((program->shader_model_major != 4 || strcmp(program->shader_type_model, "ps_4_0")) &&
            (program->shader_model_major != 5 || strcmp(program->shader_type_model, "ps_5_0"))) ||
        program->instruction_count <= 0 || program->instruction_count > 4096 ||
        !ctx->ssa.operand_ssa_vars || !ctx->ssa.ssa_var_defs || !ctx->cfg.instruction_block ||
        !ctx->cfg.blocks || ctx->cfg.block_count <= 0 || !ctx->skip_instruction ||
        ctx->expression_source_map || ctx->matrix_use_capture || ctx->stage_coverage ||
        ctx->source_quality_forward_observer) {
        return false;
    }
    return true;
}

bool hlsl_polar_matches(HLSLEmitterContext *ctx, int first) {
    PolarEntry entry;
    return supported_context(ctx) && matches(ctx, first, &entry);
}

bool hlsl_polar_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->polar_plan) {
        return false;
    }
    if (!supported_context(ctx)) {
        return true;
    }
    const USILProgram *program = ctx->program;
    struct HLSLPolarPlan *plan = NULL;
    for (int first = 0; first <= program->instruction_count - POLAR_NODES; ++first) {
        if (program->instructions[first].opcode != USIL_OP_MAX ||
            (plan && plan->count == POLAR_PLAN_LIMIT)) {
            continue;
        }
        PolarEntry entry;
        if (!matches(ctx, first, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        char name[80];
        const int length = snprintf(name, sizeof(name), "dxbc_polar_coordinates_%d", first);
        if (length < 0 || (size_t)length >= sizeof(name) ||
            !hlsl_allocate_interface_name(ctx, name, entry.coordinates_name)) {
            free(plan);
            return false;
        }
        plan->entries[plan->count++] = entry;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const PolarEntry entry = plan->entries[index];
        if (hlsl_compiler_reserve_region(ctx, entry.first, entry.last)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->polar_plan = plan;
    return true;
}

void hlsl_polar_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->polar_plan);
        ctx->polar_plan = NULL;
    }
}

int hlsl_polar_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLPolarPlan *plan = ctx->polar_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const PolarEntry *entry = &plan->entries[index];
        if (instruction == entry->first) {
            char inputs[2][256];
            for (unsigned axis = 0; axis < 2; ++axis) {
                format_operand_hlsl(ctx,
                    &entry->inputs[axis].operand,
                    false,
                    false,
                    16,
                    false,
                    inputs[axis],
                    sizeof(inputs[axis]));
            }
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                "float2 %s = float2(%s, %s);\n",
                entry->coordinates_name,
                inputs[0],
                inputs[1]);
            return sb_ok(ctx->sb) ? 1 : -1;
        }
        if (instruction == entry->last) {
            char destination[256];
            const DXBCOperand *result = &entry->destination;
            format_native_dest_operand_hlsl(
                ctx, result, result->destination_mask, false, destination, sizeof(destination));
            const HLSLBackingStorage storage =
                hlsl_operand_backing_storage(ctx, result, result->destination_mask, true);
            if (!sb_ok(ctx->sb) || storage == HLSL_BACKING_STORAGE_INVALID ||
                storage == HLSL_BACKING_STORAGE_MIXED) {
                return -1;
            }
            const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                               : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                      : "";
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                "%s = %satan2(%s.y, %s.x)%s;\n",
                destination,
                cast,
                entry->coordinates_name,
                entry->coordinates_name,
                cast[0] ? ")" : "");
            return sb_ok(ctx->sb) ? 1 : -1;
        }
        for (unsigned node = 1; node + 1 < POLAR_NODES; ++node) {
            if (instruction == entry->instructions[node]) {
                return 1;
            }
        }
    }
    return 0;
}
