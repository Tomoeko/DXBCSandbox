// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_geometry_affine.h"
#include "hlsl_affine_expression.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    AFFINE_MAX_INSTRUCTIONS = 2048,
    AFFINE_MAX_VARIABLES = 8192,
    AFFINE_MAX_SNAPSHOTS = HLSL_AFFINE_MAX_PAIRS * 2,
    AFFINE_LANES = 32 * 4
};

typedef struct {
    int instruction;
    int operand;
    int lane;
} AffineReference;

typedef struct {
    int append;
    bool complete;
    bool fully_written;
    AffineReference sources[AFFINE_LANES];
    HLSLAffineExpression values[AFFINE_LANES];
} AffineSnapshot;

typedef struct {
    HLSLEmitterContext *ctx;
    HLSLAffineExpression *variables;
    AffineReference *owners;
    uint8_t *depths;
    AffineSnapshot *snapshots;
    size_t snapshot_count;
    HLSLAffineDyadic weights[HLSL_AFFINE_MAX_PAIRS][3];
    HLSLAffineExpression deltas[HLSL_AFFINE_MAX_PAIRS][3];
    size_t first_snapshots[HLSL_AFFINE_MAX_PAIRS];
    size_t second_snapshots[HLSL_AFFINE_MAX_PAIRS];
    int position_register;
    int position_input_register;
    int clip_register;
    int side_lane;
} AffineAnalysis;

typedef struct {
    uint32_t buffer;
    uint32_t row;
    HLSLAffineIndex index;
} AffineProjectionRow;

static int unique_field(const DXBCSignatureElement *fields,
    int count,
    int reg,
    uint8_t mask,
    bool contained,
    uint32_t component_type);

static int variable_at(const HLSLEmitterContext *ctx, int instruction, int operand, int lane) {
    return ctx->ssa
        .operand_ssa_vars[((size_t)instruction * DXBC_MAX_OPERANDS + (unsigned)operand) * 4 +
                          (unsigned)lane];
}

static int relative_variable_at(
    const HLSLEmitterContext *ctx, int instruction, int operand, int dimension) {
    return ctx->ssa.relative_operand_ssa_vars
               ? ctx->ssa.relative_operand_ssa_vars[((size_t)instruction * DXBC_MAX_OPERANDS +
                                                        (unsigned)operand) *
                                                        4 +
                                                    (unsigned)dimension]
               : -1;
}

bool hlsl_geometry_affine_candidate(const USILProgram *program) {
    if (!program || program->program_type != DXBC_PROGRAM_TYPE_GEOMETRY ||
        strcmp(program->shader_type_model, "gs_4_0") || !program->has_stage_contract ||
        !program->geometry.valid ||
        program->geometry.input_primitive != DXBC_INPUT_PRIMITIVE_TRIANGLE ||
        program->geometry.input_vertex_count != 3 || program->shader_model_major != 4 ||
        program->shader_model_minor != 0 || program->geometry.has_instance_count ||
        program->uav_count || program->icb_value_count || program->indexable_temp_count ||
        program->index_range_count ||
        program->geometry.output_topology != DXBC_OUTPUT_TOPOLOGY_TRIANGLE_STRIP ||
        program->geometry.declared_stream_mask || program->geometry.referenced_stream_mask != 1 ||
        !program->geometry.output_tuple_state_persists || program->instruction_count <= 0 ||
        program->instruction_count > AFFINE_MAX_INSTRUCTIONS || program->input_count <= 0 ||
        program->input_count > 32 || program->output_count <= 0 || program->output_count > 32) {
        return false;
    }
    bool sampled = false;
    for (int index = 0; index < program->instruction_count; ++index) {
        switch (program->instructions[index].opcode) {
            case USIL_OP_SAMPLE_L:
                sampled = true;
                break;
            case USIL_OP_MOV:
            case USIL_OP_ADD:
            case USIL_OP_MUL:
            case USIL_OP_MAD:
            case USIL_OP_DIV:
            case USIL_OP_DP3:
            case USIL_OP_RSQ:
            case USIL_OP_MOVC:
            case USIL_OP_IADD:
            case USIL_OP_IEQ:
            case USIL_OP_IGE:
            case USIL_OP_IMAD:
            case USIL_OP_IMUL:
            case USIL_OP_ISHL:
            case USIL_OP_UGE:
            case USIL_OP_UMIN:
            case USIL_OP_UTOF:
            case USIL_OP_AND:
            case USIL_OP_IF:
            case USIL_OP_ELSE:
            case USIL_OP_ENDIF:
            case USIL_OP_LOOP:
            case USIL_OP_ENDLOOP:
            case USIL_OP_BREAKC:
            case USIL_OP_RET:
            case USIL_OP_GEOMETRY_APPEND:
            case USIL_OP_GEOMETRY_RESTART_STRIP:
                break;
            default:
                return false;
        }
    }
    /* Sampling separates this new surface from the established geometry
     * inverses. Their existing admission and 64-instruction proof stay intact. */
    return sampled;
}

static bool source_expression(
    AffineAnalysis *analysis, AffineReference reference, HLSLAffineExpression *result) {
    const USILInstruction *instruction =
        &analysis->ctx->program->instructions[reference.instruction];
    const DXBCOperand *operand = &instruction->operands[reference.operand];
    const int component = usil_operand_source_component(operand, reference.lane);
    if (component < 0 || operand->has_abs || operand->rel_op0 || operand->rel_op1 ||
        operand->rel_op2) {
        return false;
    }
    bool success = false;
    if (operand->type == OPERAND_TYPE_TEMP) {
        const int variable =
            variable_at(analysis->ctx, reference.instruction, reference.operand, reference.lane);
        if (variable < 0 || variable >= analysis->ctx->ssa.ssa_var_count) {
            return false;
        }
        success = hlsl_affine_expression_copy(&analysis->variables[variable], result);
    } else if ((operand->type == OPERAND_TYPE_INPUT ||
                   operand->type == OPERAND_TYPE_CONSTANT_BUFFER) &&
               operand->register_index_dim == 2 && operand->index_has_immediate[0] &&
               operand->index_has_immediate[1] && operand->index_representations[0] == 0 &&
               operand->index_representations[1] == 0 && operand->index_values[0] <= UINT32_MAX &&
               operand->index_values[1] <= UINT32_MAX) {
        const HLSLAffineAtom atom = {
            operand->type == OPERAND_TYPE_INPUT ? HLSL_AFFINE_INPUT : HLSL_AFFINE_CBUFFER,
            (uint32_t)operand->index_values[0],
            (uint32_t)operand->index_values[1],
            (uint32_t)component};
        success = hlsl_affine_expression_atom(atom, result);
    } else if (operand->type == OPERAND_TYPE_IMMEDIATE32 &&
               (operand->imm_value_count == 1 || operand->imm_value_count == 4)) {
        HLSLAffineDyadic value;
        success = hlsl_affine_dyadic_from_bits(
                      operand->imm_values[operand->imm_value_count == 1 ? 0 : component], &value) &&
                  hlsl_affine_expression_constant(value, result);
    }
    if (success && operand->has_neg) {
        success = hlsl_affine_expression_scale(result, (HLSLAffineDyadic){-1, 0}, result);
    }
    return success;
}

static bool arithmetic_definition(
    AffineAnalysis *analysis, int index, int lane, HLSLAffineExpression *result) {
    const USILInstruction *instruction = &analysis->ctx->program->instructions[index];
    if (instruction->saturate || instruction->precise_mask ||
        (instruction->opcode != USIL_OP_MOV && instruction->opcode != USIL_OP_ADD &&
            instruction->opcode != USIL_OP_MUL && instruction->opcode != USIL_OP_MAD)) {
        return false;
    }
    HLSLAffineExpression a = {0};
    HLSLAffineExpression b = {0};
    HLSLAffineExpression c = {0};
    bool success = source_expression(analysis, (AffineReference){index, 1, lane}, &a);
    if (success && instruction->opcode != USIL_OP_MOV) {
        success = source_expression(analysis, (AffineReference){index, 2, lane}, &b);
        if (success) {
            success = instruction->opcode == USIL_OP_ADD
                          ? hlsl_affine_expression_add(&a, &b, &a)
                          : hlsl_affine_expression_multiply(&a, &b, &a);
        }
    }
    if (success && instruction->opcode == USIL_OP_MAD) {
        success = source_expression(analysis, (AffineReference){index, 3, lane}, &c) &&
                  hlsl_affine_expression_add(&a, &c, &a);
    }
    if (success) {
        success = hlsl_affine_expression_copy(&a, result);
    }
    hlsl_affine_expression_dispose(&c);
    hlsl_affine_expression_dispose(&b);
    hlsl_affine_expression_dispose(&a);
    return success;
}

static bool build_expressions(AffineAnalysis *analysis) {
    const HLSLEmitterContext *ctx = analysis->ctx;
    const size_t count = (size_t)ctx->ssa.ssa_var_count;
    analysis->variables = calloc(count, sizeof(*analysis->variables));
    analysis->owners = malloc(count * sizeof(*analysis->owners));
    analysis->depths = calloc(count, sizeof(*analysis->depths));
    if (!analysis->variables || !analysis->owners || !analysis->depths) {
        return false;
    }
    for (size_t variable = 0; variable < count; ++variable) {
        analysis->owners[variable] = (AffineReference){-1, -1, -1};
        if (!hlsl_affine_expression_atom(
                (HLSLAffineAtom){HLSL_AFFINE_VARIABLE, (uint32_t)variable, 0, 0},
                &analysis->variables[variable])) {
            return false;
        }
    }
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        const USILInstruction *instruction = &ctx->program->instructions[index];
        unsigned depth = 1;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            USILOperandUseInfo use;
            if (!usil_instruction_operand_use(ctx->program, instruction, operand, &use)) {
                return false;
            }
            if (instruction->operands[operand].type != OPERAND_TYPE_TEMP ||
                use.use != USIL_OPERAND_USE_SOURCE) {
                continue;
            }
            for (int lane = 0; lane < 4; ++lane) {
                if (!(use.source_lane_mask & (1u << lane))) {
                    continue;
                }
                const int variable = variable_at(ctx, index, operand, lane);
                if (variable >= 0 && (unsigned)analysis->depths[variable] + 1 > depth) {
                    depth = (unsigned)analysis->depths[variable] + 1;
                }
            }
        }
        /* Read every source before publishing any simultaneous destination. */
        HLSLAffineExpression values[4] = {0};
        bool exact_lanes[4] = {false};
        if (depth <= 64 && instruction->operand_count > 0 &&
            instruction->operands[0].type == OPERAND_TYPE_TEMP) {
            for (int lane = 0; lane < 4; ++lane) {
                if (usil_operand_destination_lane_mask(&instruction->operands[0]) & (1u << lane)) {
                    exact_lanes[lane] = arithmetic_definition(analysis, index, lane, &values[lane]);
                }
            }
        }
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            USILOperandUseInfo use;
            if (!usil_instruction_operand_use(ctx->program, instruction, operand, &use)) {
                return false;
            }
            if (use.use != USIL_OPERAND_USE_DESTINATION ||
                instruction->operands[operand].type != OPERAND_TYPE_TEMP) {
                continue;
            }
            for (int lane = 0; lane < 4; ++lane) {
                if (!(usil_operand_destination_lane_mask(&instruction->operands[operand]) &
                        (1u << lane))) {
                    continue;
                }
                const int variable = variable_at(ctx, index, operand, lane);
                if (variable < 0 || variable >= ctx->ssa.ssa_var_count) {
                    return false;
                }
                analysis->owners[variable] = (AffineReference){index, operand, lane};
                analysis->depths[variable] = (uint8_t)(depth <= 64 ? depth : 0);
                if (operand == 0 && exact_lanes[lane]) {
                    hlsl_affine_expression_dispose(&analysis->variables[variable]);
                    analysis->variables[variable] = values[lane];
                    values[lane] = (HLSLAffineExpression){0};
                }
            }
        }
        for (int lane = 0; lane < 4; ++lane) {
            hlsl_affine_expression_dispose(&values[lane]);
        }
    }
    return true;
}

static bool build_snapshots(AffineAnalysis *analysis) {
    const HLSLEmitterContext *ctx = analysis->ctx;
    bool required[AFFINE_LANES] = {false};
    int required_count = 0;
    for (int field = 0; field < ctx->program->output_count; ++field) {
        const DXBCSignatureElement *element = &ctx->program->outputs[field];
        for (int lane = 0; lane < 4; ++lane) {
            if (element->mask & (1u << lane)) {
                required[element->register_id * 4 + (unsigned)lane] = true;
                ++required_count;
            }
        }
    }
    analysis->snapshots = calloc(AFFINE_MAX_SNAPSHOTS, sizeof(*analysis->snapshots));
    if (!analysis->snapshots) {
        return false;
    }
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        if (ctx->program->instructions[index].geometry_effect != USIL_GEOMETRY_EFFECT_APPEND) {
            continue;
        }
        if (analysis->snapshot_count == AFFINE_MAX_SNAPSHOTS) {
            return false;
        }
        AffineSnapshot *snapshot = &analysis->snapshots[analysis->snapshot_count++];
        snapshot->append = index;
        for (int lane = 0; lane < AFFINE_LANES; ++lane) {
            snapshot->sources[lane].instruction = -1;
        }
        int block_index = ctx->cfg.instruction_block[index];
        int last = index - 1;
        int found = 0;
        for (int step = 0; step < ctx->cfg.block_count && found != required_count; ++step) {
            const HLSLBasicBlock *block = &ctx->cfg.blocks[block_index];
            bool barrier = false;
            for (int before = last; before >= block->first_instruction; --before) {
                const USILInstruction *owner = &ctx->program->instructions[before];
                if (owner->geometry_effect) {
                    barrier = true;
                    break;
                }
                if (!owner->operand_count || owner->operands[0].type != OPERAND_TYPE_OUTPUT) {
                    continue;
                }
                if (owner->opcode != USIL_OP_MOV || owner->saturate || owner->precise_mask) {
                    return false;
                }
                const DXBCOperand *destination = &owner->operands[0];
                for (int lane = 0; lane < 4; ++lane) {
                    const int key = destination->register_index * 4 + lane;
                    if (key < 0 || key >= AFFINE_LANES) {
                        return false;
                    }
                    if (!required[key] ||
                        !(usil_operand_destination_lane_mask(destination) & (1u << lane)) ||
                        snapshot->sources[key].instruction >= 0) {
                        continue;
                    }
                    snapshot->sources[key] = (AffineReference){before, 1, lane};
                    ++found;
                }
            }
            if (barrier || block->predecessor_count != 1) {
                break;
            }
            block_index = block->predecessors[0];
            last = ctx->cfg.blocks[block_index].last_instruction;
        }
        snapshot->complete = found == required_count;
        snapshot->fully_written = snapshot->complete;
        if (!snapshot->complete) {
            continue;
        }
        for (int lane = 0; lane < AFFINE_LANES; ++lane) {
            if (required[lane] &&
                !source_expression(analysis, snapshot->sources[lane], &snapshot->values[lane])) {
                snapshot->complete = false;
                break;
            }
        }
    }
    return true;
}

static bool constant_is(const HLSLAffineExpression *expression, int value) {
    return value == 0 ? expression->count == 0
                      : expression->count == 1 && expression->terms[0].factor_count == 0 &&
                            hlsl_affine_dyadic_equal(
                                expression->terms[0].coefficient, (HLSLAffineDyadic){value, 0});
}

static bool interpolation(
    const HLSLAffineExpression *expressions, int *input_register, HLSLAffineDyadic weights[3]) {
    int selected = -1;
    HLSLAffineDyadic previous[3] = {0};
    for (int lane = 0; lane < 3; ++lane) {
        HLSLAffineDyadic current[3] = {0};
        for (size_t term = 0; term < expressions[lane].count; ++term) {
            const HLSLAffineTerm *item = &expressions[lane].terms[term];
            const HLSLAffineAtom atom = item->factors[0];
            if (item->factor_count != 1 || atom.kind != HLSL_AFFINE_INPUT || atom.index >= 3 ||
                atom.component != (unsigned)lane ||
                (selected >= 0 && atom.row != (unsigned)selected)) {
                return false;
            }
            selected = (int)atom.row;
            current[atom.index] = item->coefficient;
        }
        if (lane) {
            for (int vertex = 0; vertex < 3; ++vertex) {
                if (!hlsl_affine_dyadic_equal(current[vertex], previous[vertex])) {
                    return false;
                }
            }
        }
        memcpy(previous, current, sizeof(previous));
    }
    if (selected < 0) {
        return false;
    }
    *input_register = selected;
    memcpy(weights, previous, sizeof(previous));
    return true;
}

static bool difference(
    const HLSLAffineExpression *a, const HLSLAffineExpression *b, HLSLAffineExpression *result) {
    HLSLAffineExpression negative = {0};
    const bool success = hlsl_affine_expression_scale(b, (HLSLAffineDyadic){-1, 0}, &negative) &&
                         hlsl_affine_expression_add(a, &negative, result);
    hlsl_affine_expression_dispose(&negative);
    return success;
}

static bool discover_pair(
    AffineAnalysis *analysis, size_t first, size_t second, HLSLGeometryAffinePlan *plan) {
    const USILProgram *program = analysis->ctx->program;
    const AffineSnapshot *a = &analysis->snapshots[first];
    const AffineSnapshot *b = &analysis->snapshots[second];
    if (!a->complete || !b->complete ||
        analysis->ctx->cfg.instruction_flow[a->append].parent !=
            analysis->ctx->cfg.instruction_flow[b->append].parent) {
        return false;
    }
    for (int index = a->append + 1; index < b->append; ++index) {
        const USILInstruction *instruction = &program->instructions[index];
        if (instruction->geometry_effect || instruction->opcode == USIL_OP_IF ||
            instruction->opcode == USIL_OP_ELSE || instruction->opcode == USIL_OP_ENDIF ||
            instruction->opcode == USIL_OP_LOOP || instruction->opcode == USIL_OP_ENDLOOP ||
            instruction->opcode == USIL_OP_RET || instruction->opcode == USIL_OP_BREAKC) {
            return false;
        }
    }
    int side = -1;
    int clip = -1;
    int position = -1;
    int input = -1;
    HLSLAffineDyadic weights[3] = {0};
    for (int field = 0; field < program->output_count; ++field) {
        const DXBCSignatureElement *element = &program->outputs[field];
        const int key = (int)element->register_id * 4;
        if (element->system_value == 1) {
            if (clip >= 0 || element->mask != 15) {
                return false;
            }
            clip = (int)element->register_id;
        }
        if (element->mask && !(element->mask & (element->mask - 1))) {
            for (int lane = 0; lane < 4; ++lane) {
                if ((element->mask & (1u << lane)) && constant_is(&a->values[key + lane], 0) &&
                    constant_is(&b->values[key + lane], 1)) {
                    if (side >= 0) {
                        return false;
                    }
                    side = key + lane;
                }
            }
        }
        int candidate;
        HLSLAffineDyadic candidate_weights[3];
        if (element->mask == 7 && !element->system_value &&
            interpolation(&a->values[key], &candidate, candidate_weights)) {
            bool changed = false;
            for (int lane = 0; lane < 3; ++lane) {
                changed |=
                    !hlsl_affine_expression_equal(&a->values[key + lane], &b->values[key + lane]);
            }
            if (changed) {
                if (position >= 0) {
                    return false;
                }
                position = (int)element->register_id;
                input = candidate;
                memcpy(weights, candidate_weights, sizeof(weights));
            }
        }
    }
    if (side < 0 || clip < 0 || position < 0) {
        return false;
    }
    for (int field = 0; field < program->output_count; ++field) {
        const DXBCSignatureElement *element = &program->outputs[field];
        for (int lane = 0; lane < 4; ++lane) {
            const int key = (int)element->register_id * 4 + lane;
            if ((element->register_id == (unsigned)clip && lane < 4) ||
                (element->register_id == (unsigned)position && lane < 3)) {
                continue;
            }
            if ((element->mask & (1u << lane)) && key != side &&
                !hlsl_affine_expression_equal(&a->values[key], &b->values[key])) {
                return false;
            }
        }
    }
    if (plan->pair_count && (analysis->side_lane != side || analysis->clip_register != clip ||
                                analysis->position_register != position ||
                                analysis->position_input_register != input)) {
        return false;
    }
    if (plan->pair_count == HLSL_AFFINE_MAX_PAIRS) {
        return false;
    }
    const size_t pair = plan->pair_count;
    for (int lane = 0; lane < 3; ++lane) {
        if (!difference(&b->values[position * 4 + lane],
                &a->values[position * 4 + lane],
                &analysis->deltas[pair][lane]) ||
            !hlsl_affine_dyadic_to_bits(weights[lane], &plan->pairs[pair].weights[lane])) {
            return false;
        }
    }
    analysis->side_lane = side;
    analysis->clip_register = clip;
    analysis->position_register = position;
    analysis->position_input_register = input;
    analysis->first_snapshots[pair] = first;
    analysis->second_snapshots[pair] = second;
    memcpy(analysis->weights[pair], weights, sizeof(weights));
    plan->pairs[pair].first_append = a->append;
    plan->pairs[pair].second_append = b->append;
    ++plan->pair_count;
    return true;
}

static bool resolved_owner(
    AffineAnalysis *analysis, AffineReference reference, AffineReference *owner) {
    for (int step = 0; step < 64; ++step) {
        const DXBCOperand *operand = &analysis->ctx->program->instructions[reference.instruction]
                                          .operands[reference.operand];
        if (operand->type != OPERAND_TYPE_TEMP || operand->has_neg || operand->has_abs) {
            return false;
        }
        const int variable =
            variable_at(analysis->ctx, reference.instruction, reference.operand, reference.lane);
        if (variable < 0 || variable >= analysis->ctx->ssa.ssa_var_count) {
            return false;
        }
        const AffineReference definition = analysis->owners[variable];
        if (definition.instruction < 0) {
            return false;
        }
        const USILInstruction *instruction =
            &analysis->ctx->program->instructions[definition.instruction];
        if (instruction->saturate || instruction->precise_mask) {
            return false;
        }
        if (instruction->opcode != USIL_OP_MOV) {
            *owner = definition;
            return true;
        }
        reference = (AffineReference){definition.instruction, 1, definition.lane};
    }
    return false;
}

/* Resolve only exact MOV provenance. Arithmetic is deliberately not folded
 * when its result is used as a raw integer payload or an address. */
static bool move_source(
    AffineAnalysis *analysis, AffineReference reference, AffineReference *result) {
    const HLSLEmitterContext *ctx = analysis->ctx;
    for (int step = 0; step < 64; ++step) {
        const DXBCOperand *operand =
            &ctx->program->instructions[reference.instruction].operands[reference.operand];
        if (operand->has_neg || operand->has_abs || operand->min_precision) {
            return false;
        }
        if (operand->type != OPERAND_TYPE_TEMP) {
            *result = reference;
            return true;
        }
        if (operand->rel_op0 || operand->rel_op1 || operand->rel_op2) {
            return false;
        }
        const int variable =
            variable_at(ctx, reference.instruction, reference.operand, reference.lane);
        if (variable < 0 || variable >= ctx->ssa.ssa_var_count) {
            return false;
        }
        const AffineReference owner = analysis->owners[variable];
        if (owner.instruction < 0 || owner.instruction >= reference.instruction ||
            owner.operand != 0) {
            return false;
        }
        const USILInstruction *instruction = &ctx->program->instructions[owner.instruction];
        if (instruction->opcode != USIL_OP_MOV || instruction->operand_count != 2 ||
            instruction->saturate || instruction->precise_mask) {
            return false;
        }
        reference = (AffineReference){owner.instruction, 1, owner.lane};
    }
    return false;
}

static bool projection_index(AffineAnalysis *analysis,
    AffineReference reference,
    const DXBCOperand *relative,
    HLSLAffineIndex *result) {
    const HLSLEmitterContext *ctx = analysis->ctx;
    if (!relative || relative->type != OPERAND_TYPE_TEMP || relative->swizzle_mode != 2 ||
        relative->swizzle[0] > 3 || relative->has_neg || relative->has_abs ||
        relative->min_precision || relative->rel_op0 || relative->rel_op1 || relative->rel_op2) {
        return false;
    }
    int definition =
        hlsl_relative_operand_definition(ctx, reference.instruction, reference.operand, 1);
    if (definition < 0 || definition >= reference.instruction) {
        return false;
    }
    int lane = relative->swizzle[0];
    const USILInstruction *instruction = &ctx->program->instructions[definition];
    if (instruction->opcode == USIL_OP_MOV) {
        AffineReference owner;
        if (instruction->saturate || instruction->precise_mask ||
            !resolved_owner(analysis, (AffineReference){definition, 1, lane}, &owner)) {
            return false;
        }
        definition = owner.instruction;
        lane = owner.lane;
        instruction = &ctx->program->instructions[definition];
    }
    if (instruction->opcode != USIL_OP_ISHL || instruction->operand_count != 3 ||
        instruction->saturate || instruction->precise_mask ||
        instruction->operands[2].type != OPERAND_TYPE_IMMEDIATE32 ||
        instruction->operands[2].imm_value_count != 1 ||
        instruction->operands[2].imm_values[0] != 2) {
        return false;
    }
    AffineReference origin;
    if (!move_source(analysis, (AffineReference){definition, 1, lane}, &origin)) {
        return false;
    }
    const DXBCOperand *operand =
        &ctx->program->instructions[origin.instruction].operands[origin.operand];
    const int selected_component = usil_operand_source_component(operand, origin.lane);
    if (operand->register_index_dim != 2 || operand->rel_op0 || operand->rel_op1 ||
        operand->rel_op2 || !operand->index_has_immediate[0] || !operand->index_has_immediate[1] ||
        operand->index_representations[0] != 0 || operand->index_representations[1] != 0 ||
        selected_component < 0 || selected_component > 3) {
        return false;
    }
    if (operand->type == OPERAND_TYPE_INPUT && operand->index_values[0] == 0 &&
        operand->index_values[1] < 32) {
        const int field = unique_field(ctx->program->inputs,
            ctx->program->input_count,
            (int)operand->index_values[1],
            (uint8_t)(1u << selected_component),
            true,
            1);
        if (field < 0) {
            return false;
        }
        *result = (HLSLAffineIndex){.kind = HLSL_AFFINE_INDEX_INPUT,
            .input_field = field,
            .component = (uint8_t)selected_component};
        return true;
    }
    if (operand->type == OPERAND_TYPE_CONSTANT_BUFFER && operand->index_values[0] < 15 &&
        operand->index_values[1] < 4096) {
        for (int buffer = 0; buffer < ctx->program->cbuffer_count; ++buffer) {
            const USILConstantBuffer *declaration = &ctx->program->cbuffers[buffer];
            if (declaration->reg_idx == (int)operand->index_values[0] && declaration->size > 0 &&
                operand->index_values[1] < (uint32_t)declaration->size) {
                *result = (HLSLAffineIndex){.kind = HLSL_AFFINE_INDEX_CBUFFER,
                    .buffer = (uint32_t)operand->index_values[0],
                    .row = (uint32_t)operand->index_values[1],
                    .component = (uint8_t)selected_component};
                return true;
            }
        }
    }
    return false;
}

static bool projection_index_equal(const HLSLAffineIndex *a, const HLSLAffineIndex *b) {
    if (a->kind != b->kind) {
        return false;
    }
    switch (a->kind) {
        case HLSL_AFFINE_INDEX_NONE:
            return true;
        case HLSL_AFFINE_INDEX_INPUT:
            return a->input_field == b->input_field && a->component == b->component;
        case HLSL_AFFINE_INDEX_CBUFFER:
            return a->buffer == b->buffer && a->row == b->row && a->component == b->component;
        default:
            return false;
    }
}

static bool projection_address(
    AffineAnalysis *analysis, AffineReference reference, AffineProjectionRow *result) {
    AffineReference origin;
    if (!move_source(analysis, reference, &origin)) {
        return false;
    }
    const DXBCOperand *operand =
        &analysis->ctx->program->instructions[origin.instruction].operands[origin.operand];
    if (operand->type != OPERAND_TYPE_CONSTANT_BUFFER || operand->register_index_dim != 2 ||
        operand->rel_op0 || operand->rel_op2 || !operand->index_has_immediate[0] ||
        !operand->index_has_immediate[1] || operand->index_representations[0] != 0 ||
        operand->index_values[0] > UINT32_MAX || operand->index_values[1] > UINT32_MAX) {
        return false;
    }
    *result = (AffineProjectionRow){
        .buffer = (uint32_t)operand->index_values[0], .row = (uint32_t)operand->index_values[1]};
    if (!operand->rel_op1) {
        return operand->index_representations[1] == 0;
    }
    return operand->index_representations[1] == 3 &&
           projection_index(analysis, origin, operand->rel_op1, &result->index);
}

static bool projection_row(AffineAnalysis *analysis,
    AffineReference reference,
    unsigned lane,
    AffineProjectionRow *result) {
    AffineReference origin;
    if (!move_source(analysis, reference, &origin)) {
        return false;
    }
    const DXBCOperand *operand =
        &analysis->ctx->program->instructions[origin.instruction].operands[origin.operand];
    return usil_operand_source_component(operand, origin.lane) == (int)lane &&
           projection_address(analysis, origin, result);
}

static bool projection_lane(AffineAnalysis *analysis,
    const AffineSnapshot *snapshot,
    int lane,
    HLSLAffineProjection *projection,
    uint32_t *bias) {
    AffineReference reference = snapshot->sources[analysis->clip_register * 4 + lane];
    AffineReference owner;
    *bias = 0;
    if (!resolved_owner(analysis, reference, &owner)) {
        return false;
    }
    const USILInstruction *instruction = &analysis->ctx->program->instructions[owner.instruction];
    HLSLAffineExpression arguments[2] = {0};
    bool success = false;
    if (lane == 2 && instruction->opcode == USIL_OP_ADD) {
        for (int argument = 1; argument <= 2; ++argument) {
            const DXBCOperand *operand = &instruction->operands[argument];
            if (operand->type == OPERAND_TYPE_CONSTANT_BUFFER && operand->rel_op1) {
                continue;
            }
            if (!source_expression(analysis,
                    (AffineReference){owner.instruction, argument, owner.lane},
                    &arguments[argument - 1])) {
                goto cleanup;
            }
        }
        for (int argument = 0; argument < 2; ++argument) {
            if (arguments[argument].count == 1 && arguments[argument].terms[0].factor_count == 0) {
                if (!hlsl_affine_dyadic_to_bits(arguments[argument].terms[0].coefficient, bias)) {
                    goto cleanup;
                }
                reference = (AffineReference){owner.instruction, 2 - argument, owner.lane};
                break;
            }
        }
    }
    if (!resolved_owner(analysis, reference, &owner) ||
        analysis->ctx->program->instructions[owner.instruction].opcode != USIL_OP_ADD) {
        goto cleanup;
    }
    int translation = -1;
    for (int argument = 1; argument <= 2; ++argument) {
        AffineProjectionRow row;
        if (projection_row(analysis,
                (AffineReference){owner.instruction, argument, owner.lane},
                (unsigned)lane,
                &row)) {
            if (translation >= 0) {
                goto cleanup;
            }
            projection->buffer = row.buffer;
            projection->rows[3] = row.row;
            projection->index = row.index;
            projection->matrix_variable = -1;
            translation = argument;
        }
    }
    if (translation < 0) {
        goto cleanup;
    }
    reference = (AffineReference){owner.instruction, 3 - translation, owner.lane};
    const int axes[3] = {2, 0, 1};
    for (int step = 0; step < 3; ++step) {
        const int axis = axes[step];
        if (!resolved_owner(analysis, reference, &owner)) {
            goto cleanup;
        }
        instruction = &analysis->ctx->program->instructions[owner.instruction];
        if (instruction->opcode != (axis == 1 ? USIL_OP_MUL : USIL_OP_MAD)) {
            goto cleanup;
        }
        int selected = -1;
        for (int argument = 1; argument <= 2; ++argument) {
            AffineProjectionRow row;
            if (projection_row(analysis,
                    (AffineReference){owner.instruction, argument, owner.lane},
                    (unsigned)lane,
                    &row) &&
                row.buffer == projection->buffer &&
                projection_index_equal(&row.index, &projection->index) &&
                source_expression(analysis,
                    (AffineReference){owner.instruction, 3 - argument, owner.lane},
                    &arguments[0]) &&
                hlsl_affine_expression_equal(
                    &arguments[0], &snapshot->values[analysis->position_register * 4 + axis])) {
                if (selected >= 0) {
                    goto cleanup;
                }
                projection->rows[axis] = row.row;
                selected = argument;
            }
        }
        if (selected < 0) {
            goto cleanup;
        }
        if (axis != 1) {
            reference = (AffineReference){owner.instruction, 3, owner.lane};
        }
    }
    for (int a = 0; a < 4; ++a) {
        for (int b = a + 1; b < 4; ++b) {
            if (projection->rows[a] == projection->rows[b]) {
                goto cleanup;
            }
        }
    }
    success = true;
cleanup:
    hlsl_affine_expression_dispose(&arguments[1]);
    hlsl_affine_expression_dispose(&arguments[0]);
    return success;
}

static bool validate_projections(AffineAnalysis *analysis, HLSLGeometryAffinePlan *plan) {
    for (size_t pair = 0; pair < plan->pair_count; ++pair) {
        for (int side = 0; side < 2; ++side) {
            const AffineSnapshot *snapshot =
                &analysis->snapshots[side ? analysis->second_snapshots[pair]
                                          : analysis->first_snapshots[pair]];
            for (int lane = 0; lane < 4; ++lane) {
                HLSLAffineProjection projection;
                uint32_t bias;
                if (!projection_lane(analysis, snapshot, lane, &projection, &bias)) {
                    return false;
                }
                if (pair == 0 && side == 0 && lane == 0) {
                    plan->projection = projection;
                }
                if (plan->projection.buffer != projection.buffer ||
                    !projection_index_equal(&plan->projection.index, &projection.index)) {
                    return false;
                }
                for (int row = 0; row < 4; ++row) {
                    if (plan->projection.rows[row] != projection.rows[row]) {
                        return false;
                    }
                }
                if (lane == 2) {
                    if (pair == 0) {
                        plan->biases[side] = bias;
                    } else if (plan->biases[side] != bias) {
                        return false;
                    }
                } else if (bias) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool validate_indexed_projection_buffer(
    AffineAnalysis *analysis, HLSLGeometryAffinePlan *plan) {
    HLSLAffineProjection *projection = &plan->projection;
    if (projection->index.kind == HLSL_AFFINE_INDEX_NONE) {
        return true;
    }
    if (projection->index.kind == HLSL_AFFINE_INDEX_CBUFFER &&
        projection->index.buffer == projection->buffer) {
        return false;
    }
    const HLSLEmitterContext *ctx = analysis->ctx;
    const HLSLCBufferLayout *layout = get_cbuffer_emission_layout(ctx, (int)projection->buffer);
    const uint32_t first_row = projection->rows[0];
    if (!layout || layout->row_struct_storage || layout->is_globals || layout->omit_declaration ||
        layout->row_count < 4 || first_row > (uint32_t)layout->row_count - 4 ||
        ((uint32_t)layout->row_count - first_row) % 4) {
        return false;
    }
    for (unsigned row = 1; row < 4; ++row) {
        if (projection->rows[row] != first_row + row) {
            return false;
        }
    }
    if (!layout->raw_storage) {
        if (!layout->has_serialized_authority) {
            return false;
        }
        const uint32_t elements = ((uint32_t)layout->row_count - first_row) / 4;
        for (int index = 0; index < layout->variable_count; ++index) {
            const TempVariable *variable = &layout->variables[index];
            if (variable->reg_offset != first_row || !variable->is_matrix || variable->type != 0 ||
                variable->rows != 4 || variable->dim != 4 ||
                variable->matrix_array_size != elements ||
                variable->byte_offset != first_row * 16 || variable->byte_size != elements * 64) {
                continue;
            }
            if (projection->matrix_variable >= 0) {
                return false;
            }
            projection->matrix_variable = index;
        }
        if (projection->matrix_variable < 0) {
            return false;
        }
    }
    char array_name[64];
    const int length =
        snprintf(array_name, sizeof(array_name), "cb%u_affine_matrices", projection->buffer);
    if (length < 0 || (size_t)length >= sizeof(array_name)) {
        return false;
    }
    const char *identifiers[] = {array_name, "matrix_index"};
    for (unsigned index = 0; index < 2; ++index) {
        if (!hlsl_high_level_name_available(ctx, identifiers[index]) ||
            (ctx->preferred_input_struct_name &&
                !strcmp(ctx->preferred_input_struct_name, identifiers[index])) ||
            (ctx->preferred_output_struct_name &&
                !strcmp(ctx->preferred_output_struct_name, identifiers[index]))) {
            return false;
        }
    }
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        const USILInstruction *instruction = &ctx->program->instructions[index];
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            const DXBCOperand *source = &instruction->operands[operand];
            if (source->type != OPERAND_TYPE_CONSTANT_BUFFER ||
                source->register_index != (int)projection->buffer) {
                continue;
            }
            AffineProjectionRow row;
            if (!projection_address(analysis, (AffineReference){index, operand, 0}, &row) ||
                row.buffer != projection->buffer ||
                !projection_index_equal(&row.index, &projection->index) || row.row < first_row ||
                row.row - first_row >= 4) {
                return false;
            }
        }
    }
    return true;
}

static bool validate_offsets(AffineAnalysis *analysis, HLSLGeometryAffinePlan *plan) {
    int basis[3] = {-1, -1, -1};
    for (size_t pair = 0; pair < plan->pair_count; ++pair) {
        for (int vertex = 0; vertex < 3; ++vertex) {
            bool selected = true;
            for (int lane = 0; lane < 3; ++lane) {
                selected &= hlsl_affine_dyadic_equal(
                    analysis->weights[pair][lane], (HLSLAffineDyadic){lane == vertex, 0});
            }
            if (!selected) {
                continue;
            }
            if (basis[vertex] >= 0) {
                for (int lane = 0; lane < 3; ++lane) {
                    if (!hlsl_affine_expression_equal(&analysis->deltas[pair][lane],
                            &analysis->deltas[basis[vertex]][lane])) {
                        return false;
                    }
                }
            }
            basis[vertex] = (int)pair;
        }
    }
    if (basis[0] < 0 || basis[1] < 0 || basis[2] < 0) {
        return false;
    }
    HLSLAffineExpression expected = {0};
    HLSLAffineExpression scaled = {0};
    bool success = false;
    for (size_t pair = 0; pair < plan->pair_count; ++pair) {
        for (int lane = 0; lane < 3; ++lane) {
            hlsl_affine_expression_dispose(&expected);
            for (int vertex = 0; vertex < 3; ++vertex) {
                if (!hlsl_affine_expression_scale(&analysis->deltas[basis[vertex]][lane],
                        analysis->weights[pair][vertex],
                        &scaled) ||
                    !hlsl_affine_expression_add(&expected, &scaled, &expected)) {
                    goto cleanup;
                }
            }
            if (!hlsl_affine_expression_equal(&expected, &analysis->deltas[pair][lane])) {
                goto cleanup;
            }
        }
    }
    for (int vertex = 0; vertex < 3; ++vertex) {
        plan->producers[vertex] = -1;
        for (int index = 0; index < plan->pairs[0].first_append; ++index) {
            const USILInstruction *instruction = &analysis->ctx->program->instructions[index];
            if (instruction->opcode != USIL_OP_MUL || instruction->operand_count != 3 ||
                instruction->saturate || instruction->precise_mask ||
                instruction->operands[0].type != OPERAND_TYPE_TEMP ||
                get_mask_component_count(instruction->operands[0].destination_mask) != 3) {
                continue;
            }
            bool matches = true;
            int component = 0;
            for (int lane = 0; lane < 4; ++lane) {
                if (!(usil_operand_destination_lane_mask(&instruction->operands[0]) &
                        (1u << lane))) {
                    continue;
                }
                const int variable = variable_at(analysis->ctx, index, 0, lane);
                matches &=
                    variable >= 0 && hlsl_affine_expression_equal(&analysis->variables[variable],
                                         &analysis->deltas[basis[vertex]][component++]);
            }
            for (size_t pair = 0; pair < plan->pair_count && matches; ++pair) {
                matches &= hlsl_cfg_dominates(&analysis->ctx->cfg,
                    analysis->ctx->cfg.instruction_block[index],
                    analysis->ctx->cfg.instruction_block[plan->pairs[pair].first_append]);
            }
            if (matches) {
                plan->producers[vertex] = index;
            }
        }
        if (plan->producers[vertex] < 0) {
            goto cleanup;
        }
    }
    plan->prefix_end = plan->producers[0];
    for (int vertex = 1; vertex < 3; ++vertex) {
        if (analysis->ctx->cfg.instruction_flow[plan->producers[vertex]].parent !=
            analysis->ctx->cfg.instruction_flow[plan->producers[0]].parent) {
            goto cleanup;
        }
        if (plan->producers[vertex] > plan->prefix_end) {
            plan->prefix_end = plan->producers[vertex];
        }
    }
    const int scope = analysis->ctx->cfg.instruction_flow[plan->producers[0]].parent;
    if (scope >= 0) {
        for (size_t pair = 0; pair < plan->pair_count; ++pair) {
            int parent = analysis->ctx->cfg.instruction_flow[plan->pairs[pair].first_append].parent;
            for (int step = 0; parent >= 0 && parent != scope && step < 64; ++step) {
                parent = analysis->ctx->cfg.instruction_flow[parent].parent;
            }
            if (parent != scope) {
                goto cleanup;
            }
        }
    }
    success = true;
cleanup:
    hlsl_affine_expression_dispose(&scaled);
    hlsl_affine_expression_dispose(&expected);
    return success;
}

static int unique_field(const DXBCSignatureElement *fields,
    int count,
    int reg,
    uint8_t mask,
    bool contained,
    uint32_t component_type) {
    int selected = -1;
    for (int field = 0; field < count; ++field) {
        if (fields[field].register_id != (unsigned)reg ||
            fields[field].component_type != component_type ||
            (contained ? (fields[field].mask & mask) != mask : fields[field].mask != mask)) {
            continue;
        }
        if (selected >= 0) {
            return -1;
        }
        selected = field;
    }
    return selected;
}

/* Integer payloads need bit-preserving provenance; polynomial equality can
 * erase floating-point operations that would change the integer bit pattern. */
static bool source_copies_input(AffineAnalysis *analysis,
    AffineReference reference,
    uint32_t input_register,
    unsigned component) {
    AffineReference origin;
    if (!move_source(analysis, reference, &origin)) {
        return false;
    }
    const DXBCOperand *operand =
        &analysis->ctx->program->instructions[origin.instruction].operands[origin.operand];
    return operand->type == OPERAND_TYPE_INPUT && !operand->rel_op0 && !operand->rel_op1 &&
           !operand->rel_op2 && operand->register_index_dim == 2 &&
           operand->index_has_immediate[0] && operand->index_has_immediate[1] &&
           operand->index_representations[0] == 0 && operand->index_representations[1] == 0 &&
           operand->index_values[0] == 0 && operand->index_values[1] == input_register &&
           usil_operand_source_component(operand, origin.lane) == (int)component;
}

static bool integer_attribute_matches(AffineAnalysis *analysis,
    const HLSLGeometryAffinePlan *plan,
    const HLSLAffineAttribute *attribute,
    uint32_t input_register) {
    const DXBCSignatureElement *output = &analysis->ctx->program->outputs[attribute->output_field];
    for (size_t pair = 0; pair < plan->pair_count; ++pair) {
        const size_t snapshots[2] = {
            analysis->first_snapshots[pair], analysis->second_snapshots[pair]};
        for (unsigned side = 0; side < 2; ++side) {
            unsigned component = 0;
            for (unsigned lane = 0; lane < 4; ++lane) {
                if (!(output->mask & (1u << lane))) {
                    continue;
                }
                const AffineReference reference =
                    analysis->snapshots[snapshots[side]].sources[output->register_id * 4 + lane];
                if (!source_copies_input(
                        analysis, reference, input_register, attribute->components[component++])) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool attribute_matches(AffineAnalysis *analysis,
    const HLSLGeometryAffinePlan *plan,
    const HLSLAffineAttribute *attribute,
    int input_register,
    bool vertex_zero) {
    HLSLAffineExpression expected = {0};
    HLSLAffineExpression term = {0};
    bool success = false;
    const DXBCSignatureElement *output = &analysis->ctx->program->outputs[attribute->output_field];
    for (size_t pair = 0; pair < plan->pair_count; ++pair) {
        int component = 0;
        for (int lane = 0; lane < 4; ++lane) {
            if (!(output->mask & (1u << lane))) {
                continue;
            }
            hlsl_affine_expression_dispose(&expected);
            for (int vertex = 0; vertex < 3; ++vertex) {
                const HLSLAffineAtom atom = {HLSL_AFFINE_INPUT,
                    (uint32_t)vertex,
                    (uint32_t)input_register,
                    attribute->components[component]};
                const HLSLAffineDyadic weight = vertex_zero ? (HLSLAffineDyadic){vertex == 0, 0}
                                                            : analysis->weights[pair][vertex];
                if (!hlsl_affine_expression_atom(atom, &term) ||
                    !hlsl_affine_expression_scale(&term, weight, &term) ||
                    !hlsl_affine_expression_add(&expected, &term, &expected)) {
                    goto cleanup;
                }
            }
            const AffineSnapshot *snapshot = &analysis->snapshots[analysis->first_snapshots[pair]];
            if (!hlsl_affine_expression_equal(
                    &expected, &snapshot->values[output->register_id * 4 + (unsigned)lane])) {
                goto cleanup;
            }
            ++component;
        }
    }
    success = true;
cleanup:
    hlsl_affine_expression_dispose(&term);
    hlsl_affine_expression_dispose(&expected);
    return success;
}

static bool identify_attributes(AffineAnalysis *analysis, HLSLGeometryAffinePlan *plan) {
    const USILProgram *program = analysis->ctx->program;
    plan->position_input = unique_field(
        program->inputs, program->input_count, analysis->position_input_register, 7, false, 3);
    plan->position_output = unique_field(
        program->outputs, program->output_count, analysis->position_register, 7, false, 3);
    plan->clip_output = unique_field(
        program->outputs, program->output_count, analysis->clip_register, 15, false, 3);
    plan->side_output = unique_field(program->outputs,
        program->output_count,
        analysis->side_lane / 4,
        (uint8_t)(1u << (analysis->side_lane % 4)),
        false,
        3);
    if (plan->position_input < 0 || plan->position_output < 0 || plan->clip_output < 0 ||
        plan->side_output < 0) {
        return false;
    }
    const AffineSnapshot *snapshot = &analysis->snapshots[analysis->first_snapshots[0]];
    for (int field = 0; field < program->output_count; ++field) {
        if (field == plan->position_output || field == plan->clip_output ||
            field == plan->side_output) {
            continue;
        }
        if (plan->attribute_count == HLSL_AFFINE_MAX_ATTRIBUTES) {
            return false;
        }
        HLSLAffineAttribute attribute = {.output_field = field};
        int input_register = -1;
        uint8_t input_mask = 0;
        for (int lane = 0; lane < 4; ++lane) {
            if (!(program->outputs[field].mask & (1u << lane))) {
                continue;
            }
            const HLSLAffineExpression *value =
                &snapshot->values[program->outputs[field].register_id * 4 + (unsigned)lane];
            int component = -1;
            for (size_t term = 0; term < value->count; ++term) {
                const HLSLAffineAtom atom = value->terms[term].factors[0];
                if (value->terms[term].factor_count != 1 || atom.kind != HLSL_AFFINE_INPUT ||
                    atom.index >= 3 ||
                    (input_register >= 0 && atom.row != (unsigned)input_register) ||
                    (component >= 0 && atom.component != (unsigned)component)) {
                    return false;
                }
                input_register = (int)atom.row;
                component = (int)atom.component;
            }
            if (component < 0 || component >= 4) {
                return false;
            }
            attribute.components[attribute.width++] = (uint8_t)component;
            input_mask |= (uint8_t)(1u << component);
        }
        const uint32_t component_type = program->outputs[field].component_type;
        attribute.input_field = unique_field(program->inputs,
            program->input_count,
            input_register,
            input_mask,
            true,
            component_type);
        if (attribute.input_field < 0) {
            return false;
        }
        const bool weighted = component_type == 3 &&
                              attribute_matches(analysis, plan, &attribute, input_register, false);
        const bool vertex_zero =
            component_type == 3
                ? attribute_matches(analysis, plan, &attribute, input_register, true)
                : integer_attribute_matches(analysis, plan, &attribute, (uint32_t)input_register);
        if (weighted == vertex_zero) {
            return false;
        }
        attribute.vertex_zero = vertex_zero;
        plan->attributes[plan->attribute_count++] = attribute;
    }
    return plan->attribute_count != 0;
}

static bool own_source(AffineAnalysis *analysis,
    HLSLGeometryAffinePlan *plan,
    AffineReference reference,
    unsigned depth) {
    if (depth > 64) {
        return false;
    }
    const DXBCOperand *source =
        &analysis->ctx->program->instructions[reference.instruction].operands[reference.operand];
    if (source->type != OPERAND_TYPE_TEMP) {
        return true;
    }
    const int variable =
        variable_at(analysis->ctx, reference.instruction, reference.operand, reference.lane);
    if (variable < 0 || variable >= analysis->ctx->ssa.ssa_var_count) {
        return false;
    }
    const AffineReference owner = analysis->owners[variable];
    if (owner.instruction < 0) {
        return false;
    }
    if (owner.instruction <= plan->prefix_end) {
        return true;
    }
    const uint8_t mask = (uint8_t)(1u << owner.lane);
    if (plan->owned_lanes[owner.instruction] & mask) {
        return true;
    }
    const USILInstruction *instruction = &analysis->ctx->program->instructions[owner.instruction];
    if (owner.operand != 0 || instruction->saturate || instruction->precise_mask ||
        (instruction->opcode != USIL_OP_MOV && instruction->opcode != USIL_OP_ADD &&
            instruction->opcode != USIL_OP_MUL && instruction->opcode != USIL_OP_MAD)) {
        return false;
    }
    plan->owned_lanes[owner.instruction] |= mask;
    for (int argument = 1; argument < instruction->operand_count; ++argument) {
        if (!own_source(analysis,
                plan,
                (AffineReference){owner.instruction, argument, owner.lane},
                depth + 1)) {
            return false;
        }
    }
    return true;
}

static bool close_ownership(AffineAnalysis *analysis, HLSLGeometryAffinePlan *plan) {
    const HLSLEmitterContext *ctx = analysis->ctx;
    const size_t count = (size_t)ctx->program->instruction_count;
    plan->owned_lanes = calloc(count, sizeof(*plan->owned_lanes));
    plan->owned_effects = calloc(count, sizeof(*plan->owned_effects));
    bool *externally_used = calloc((size_t)ctx->ssa.ssa_var_count, sizeof(*externally_used));
    if (!plan->owned_lanes || !plan->owned_effects || !externally_used) {
        free(externally_used);
        return false;
    }
    bool success = false;
    for (size_t snapshot = 0; snapshot < analysis->snapshot_count; ++snapshot) {
        if (analysis->snapshots[snapshot].append <= plan->prefix_end &&
            !analysis->snapshots[snapshot].fully_written) {
            goto cleanup;
        }
    }
    for (size_t pair = 0; pair < plan->pair_count; ++pair) {
        for (int side = 0; side < 2; ++side) {
            const AffineSnapshot *snapshot =
                &analysis->snapshots[side ? analysis->second_snapshots[pair]
                                          : analysis->first_snapshots[pair]];
            plan->owned_effects[snapshot->append] = true;
            for (int lane = 0; lane < AFFINE_LANES; ++lane) {
                const AffineReference reference = snapshot->sources[lane];
                if (reference.instruction < 0) {
                    continue;
                }
                if (reference.instruction <= plan->prefix_end) {
                    goto cleanup;
                }
                plan->owned_lanes[reference.instruction] |= (uint8_t)(1u << reference.lane);
                if (!own_source(analysis, plan, reference, 0)) {
                    goto cleanup;
                }
            }
        }
    }
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        const USILInstruction *instruction = &ctx->program->instructions[index];
        if (index > plan->prefix_end &&
            instruction->geometry_effect == USIL_GEOMETRY_EFFECT_APPEND &&
            !plan->owned_effects[index]) {
            goto cleanup;
        }
        if (plan->owned_lanes[index]) {
            continue;
        }
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            USILOperandUseInfo use;
            if (!usil_instruction_operand_use(ctx->program, instruction, operand, &use)) {
                goto cleanup;
            }
            if (use.use == USIL_OPERAND_USE_SOURCE &&
                instruction->operands[operand].type == OPERAND_TYPE_OUTPUT) {
                goto cleanup;
            }
            const DXBCOperand *source = &instruction->operands[operand];
            const DXBCOperand *relative[3] = {source->rel_op0, source->rel_op1, source->rel_op2};
            for (int dimension = 0; dimension < 3; ++dimension) {
                if (relative[dimension] && relative[dimension]->type == OPERAND_TYPE_TEMP) {
                    const int variable = relative_variable_at(ctx, index, operand, dimension);
                    if (variable < 0 || variable >= ctx->ssa.ssa_var_count) {
                        goto cleanup;
                    }
                    externally_used[variable] = true;
                }
            }
            if (use.use != USIL_OPERAND_USE_SOURCE ||
                instruction->operands[operand].type != OPERAND_TYPE_TEMP) {
                continue;
            }
            for (int lane = 0; lane < 4; ++lane) {
                const int variable = variable_at(ctx, index, operand, lane);
                if ((use.source_lane_mask & (1u << lane)) && variable >= 0) {
                    externally_used[variable] = true;
                }
            }
        }
    }
    /* Phi values are not instruction definitions. Propagate real outside uses
     * through their incoming edges before deciding that a removed lane is dead. */
    bool changed = true;
    for (int round = 0; changed && round <= ctx->ssa.ssa_var_count; ++round) {
        changed = false;
        for (int block = 0; block < ctx->cfg.block_count; ++block) {
            const HLSLBlockPhis *phis = &ctx->ssa.block_phis[block];
            for (int index = 0; index < phis->phi_count; ++index) {
                const HLSLPhiNode *phi = &phis->phis[index];
                if (!externally_used[phi->ssa_var]) {
                    continue;
                }
                for (int edge = 0; edge < ctx->cfg.blocks[block].predecessor_count; ++edge) {
                    const int variable = phi->incoming_vars[edge];
                    if (variable >= 0 && !externally_used[variable]) {
                        externally_used[variable] = true;
                        changed = true;
                    }
                }
            }
        }
    }
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        if (!plan->owned_lanes[index]) {
            continue;
        }
        const DXBCOperand *destination = &ctx->program->instructions[index].operands[0];
        const uint8_t remaining =
            usil_operand_destination_lane_mask(destination) & (uint8_t)~plan->owned_lanes[index];
        if (remaining && destination->type != OPERAND_TYPE_TEMP) {
            goto cleanup;
        }
        for (int lane = 0; lane < 4; ++lane) {
            if (!(usil_operand_destination_lane_mask(destination) & (1u << lane)) ||
                destination->type != OPERAND_TYPE_TEMP) {
                continue;
            }
            const int variable = variable_at(ctx, index, 0, lane);
            if (variable < 0 || externally_used[variable]) {
                goto cleanup;
            }
            if (remaining & (1u << lane)) {
                /* A partially owned instruction can be removed only when all
                 * other destination lanes are unused, including inside the lift. */
                for (int use_index = 0; use_index < ctx->program->instruction_count; ++use_index) {
                    const USILInstruction *use_instruction = &ctx->program->instructions[use_index];
                    for (int operand = 0; operand < use_instruction->operand_count; ++operand) {
                        USILOperandUseInfo use;
                        if (!usil_instruction_operand_use(
                                ctx->program, use_instruction, operand, &use)) {
                            goto cleanup;
                        }
                        for (int dimension = 0; dimension < 3; ++dimension) {
                            if (relative_variable_at(ctx, use_index, operand, dimension) ==
                                variable) {
                                goto cleanup;
                            }
                        }
                        if (use.use != USIL_OPERAND_USE_SOURCE ||
                            use_instruction->operands[operand].type != OPERAND_TYPE_TEMP) {
                            continue;
                        }
                        for (int component = 0; component < 4; ++component) {
                            if ((use.source_lane_mask & (1u << component)) &&
                                variable_at(ctx, use_index, operand, component) == variable) {
                                goto cleanup;
                            }
                        }
                    }
                }
            }
        }
    }
    success = true;
cleanup:
    free(externally_used);
    return success;
}

static void dispose_analysis(AffineAnalysis *analysis) {
    if (analysis->variables) {
        for (int variable = 0; variable < analysis->ctx->ssa.ssa_var_count; ++variable) {
            hlsl_affine_expression_dispose(&analysis->variables[variable]);
        }
    }
    for (size_t snapshot = 0; snapshot < analysis->snapshot_count; ++snapshot) {
        for (int lane = 0; lane < AFFINE_LANES; ++lane) {
            hlsl_affine_expression_dispose(&analysis->snapshots[snapshot].values[lane]);
        }
    }
    for (size_t pair = 0; pair < HLSL_AFFINE_MAX_PAIRS; ++pair) {
        for (int lane = 0; lane < 3; ++lane) {
            hlsl_affine_expression_dispose(&analysis->deltas[pair][lane]);
        }
    }
    free(analysis->snapshots);
    free(analysis->depths);
    free(analysis->owners);
    free(analysis->variables);
}

static void dispose_plan(HLSLGeometryAffinePlan *plan) {
    if (plan) {
        free(plan->owned_effects);
        free(plan->owned_lanes);
        free(plan);
    }
}

void hlsl_geometry_affine_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        dispose_plan(ctx->geometry_affine_plan);
        ctx->geometry_affine_plan = NULL;
    }
}

static bool signature_supported(const DXBCSignatureElement *fields, int count) {
    uint8_t occupied[32] = {0};
    for (int field = 0; field < count; ++field) {
        const DXBCSignatureElement *element = &fields[field];
        if (!element->mask || element->mask > 15 || element->register_id >= 32 ||
            element->min_precision || element->stream_index || element->component_type < 1 ||
            element->component_type > 3 || (occupied[element->register_id] & element->mask)) {
            return false;
        }
        occupied[element->register_id] |= element->mask;
    }
    return true;
}

bool hlsl_geometry_affine_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !hlsl_geometry_affine_candidate(ctx->program) || ctx->geometry_affine_plan ||
        ctx->emit_mode == HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE || ctx->expression_source_map ||
        ctx->matrix_use_capture || ctx->stage_coverage || ctx->source_quality_forward_observer ||
        ctx->ssa.ssa_var_count <= 0 || ctx->ssa.ssa_var_count > AFFINE_MAX_VARIABLES ||
        !signature_supported(ctx->program->inputs, ctx->program->input_count) ||
        !signature_supported(ctx->program->outputs, ctx->program->output_count)) {
        return false;
    }
    const char *identifiers[] = {"dxbc_affine_mix",
        "dxbc_affine_project",
        "dxbc_affine_append_pair",
        "dxbc_affine_offset0",
        "dxbc_affine_offset1",
        "dxbc_affine_offset2",
        "dxbc_affine_offsets",
        "a",
        "b",
        "c",
        "w",
        "p",
        "clip",
        "stream",
        "input",
        "output",
        "offsets",
        "weights",
        "position"};
    for (size_t index = 0; index < sizeof(identifiers) / sizeof(*identifiers); ++index) {
        if (!hlsl_high_level_name_available(ctx, identifiers[index]) ||
            (ctx->preferred_input_struct_name &&
                !strcmp(ctx->preferred_input_struct_name, identifiers[index])) ||
            (ctx->preferred_output_struct_name &&
                !strcmp(ctx->preferred_output_struct_name, identifiers[index]))) {
            return false;
        }
    }
    HLSLGeometryAffinePlan *plan = calloc(1, sizeof(*plan));
    AffineAnalysis *analysis = calloc(1, sizeof(*analysis));
    if (!plan || !analysis) {
        free(analysis);
        free(plan);
        return false;
    }
    analysis->ctx = ctx;
    bool success = build_expressions(analysis) && build_snapshots(analysis);
    for (size_t snapshot = 0; success && snapshot + 1 < analysis->snapshot_count;) {
        if (discover_pair(analysis, snapshot, snapshot + 1, plan)) {
            snapshot += 2;
        } else {
            ++snapshot;
        }
    }
    success = success && plan->pair_count && validate_projections(analysis, plan) &&
              validate_offsets(analysis, plan) && identify_attributes(analysis, plan) &&
              validate_indexed_projection_buffer(analysis, plan) && close_ownership(analysis, plan);
    dispose_analysis(analysis);
    free(analysis);
    if (!success) {
        dispose_plan(plan);
        return false;
    }
    ctx->geometry_affine_plan = plan;
    return true;
}
