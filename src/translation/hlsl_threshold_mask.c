// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_threshold_mask.h"
#include "translation/usil_validation.h"

#include <stdlib.h>
#include <string.h>

enum { THRESHOLD_DEPTH_LIMIT = 16, THRESHOLD_STEP_LIMIT = 2048 };

typedef struct {
    int instruction;
    int operand;
    int lane;
} ThresholdReference;

typedef struct {
    int instruction;
    int lane;
} ThresholdNode;

typedef struct {
    const HLSLEmitterContext *ctx;
    HLSLThresholdMaskCandidate candidate;
    int base;
    int block;
    int index_variable;
    bool has_index;
    bool has_cutoff[HLSL_THRESHOLD_COUNT];
    bool has_level[HLSL_THRESHOLD_COUNT];
    uint8_t owned[HLSL_THRESHOLD_REGION_LIMIT];
    unsigned *steps;
} ThresholdMatch;

static bool plain_operand(const DXBCOperand *operand, bool negate) {
    return operand && operand->has_neg == negate && !operand->has_abs && !operand->min_precision &&
           !operand->rel_op0 && !operand->rel_op1 && !operand->rel_op2 &&
           ((!operand->extended_token_count && !operand->extended_tokens) ||
               (negate && operand->extended_token_count == 1 && operand->extended_tokens &&
                   operand->extended_tokens[0] == UINT32_C(0x41)));
}

static int variable_at(const HLSLEmitterContext *ctx, ThresholdReference reference) {
    return ctx->ssa.operand_ssa_vars[((size_t)reference.instruction * DXBC_MAX_OPERANDS +
                                         (unsigned)reference.operand) *
                                         4u +
                                     (unsigned)reference.lane];
}

static const DXBCOperand *reference_operand(
    const ThresholdMatch *match, ThresholdReference reference) {
    if (reference.instruction < 0 || reference.instruction > match->candidate.last_instruction ||
        reference.operand < 1 || reference.lane < 0 || reference.lane > 3) {
        return NULL;
    }
    const USILInstruction *instruction = &match->ctx->program->instructions[reference.instruction];
    return reference.operand < instruction->operand_count
               ? &instruction->operands[reference.operand]
               : NULL;
}

static bool instruction_shape(
    const USILInstruction *instruction, USILOpcode opcode, int operands, bool saturate) {
    return instruction->opcode == opcode && instruction->operand_count == operands &&
           instruction->saturate == saturate && !instruction->precise_mask;
}

static bool own_node(ThresholdMatch *match, ThresholdNode node) {
    if (++*match->steps > THRESHOLD_STEP_LIMIT || node.instruction < match->base ||
        node.instruction > match->candidate.last_instruction || node.lane < 0 || node.lane > 3 ||
        match->ctx->cfg.instruction_block[node.instruction] != match->block) {
        return false;
    }
    const DXBCOperand *destination =
        &match->ctx->program->instructions[node.instruction].operands[0];
    if (!plain_operand(destination, false) || destination->type != OPERAND_TYPE_TEMP ||
        !(usil_operand_destination_lane_mask(destination) & (1u << node.lane))) {
        return false;
    }
    match->owned[node.instruction - match->base] |= (uint8_t)(1u << node.lane);
    if (node.instruction < match->candidate.first_instruction) {
        match->candidate.first_instruction = node.instruction;
    }
    return true;
}

/* Strip only unmodified MOV bit copies. Negation is consumed by the caller's
 * exact grammar, not propagated across arithmetic or numeric conversions. */
static bool resolve_reference(
    ThresholdMatch *match, ThresholdReference *reference, bool negate, ThresholdNode *node) {
    for (unsigned depth = 0; depth < THRESHOLD_DEPTH_LIMIT; ++depth) {
        const DXBCOperand *source = reference_operand(match, *reference);
        if (!plain_operand(source, negate)) {
            return false;
        }
        negate = false;
        if (source->type != OPERAND_TYPE_TEMP) {
            *node = (ThresholdNode){-1, -1};
            return true;
        }
        const int variable = variable_at(match->ctx, *reference);
        const int lane = usil_operand_source_component(source, reference->lane);
        if (variable < 0 || variable >= match->ctx->ssa.ssa_var_count || lane < 0 || lane > 3) {
            return false;
        }
        const int definition = match->ctx->ssa.ssa_var_defs[variable];
        const ThresholdReference destination = {definition, 0, lane};
        if (definition < match->base || definition > reference->instruction ||
            definition > match->candidate.last_instruction ||
            variable_at(match->ctx, destination) != variable ||
            !own_node(match, (ThresholdNode){definition, lane})) {
            return false;
        }
        const USILInstruction *instruction = &match->ctx->program->instructions[definition];
        if (!instruction_shape(instruction, USIL_OP_MOV, 2, false)) {
            *node = (ThresholdNode){definition, lane};
            return true;
        }
        *reference = (ThresholdReference){definition, 1, lane};
    }
    return false;
}

static void select_component(DXBCOperand *operand, int component) {
    operand->swizzle_mode = 2;
    for (unsigned lane = 0; lane < 4; ++lane) {
        operand->swizzle[lane] = (uint8_t)component;
    }
    if (operand->has_neg) {
        operand->extended_token_count = 0;
        operand->extended_tokens = NULL;
        operand->has_neg = false;
    }
}

static bool constant_scalar(
    ThresholdMatch *match, ThresholdReference reference, bool negate, DXBCOperand *result) {
    const DXBCOperand *source = reference_operand(match, reference);
    if (!plain_operand(source, negate) || source->type != OPERAND_TYPE_CONSTANT_BUFFER ||
        source->register_index_dim != 2 || !source->index_has_immediate[0] ||
        !source->index_has_immediate[1] || source->index_representations[0] ||
        source->index_representations[1] || source->index_value_exceeds_int[0] ||
        source->index_value_exceeds_int[1] || source->register_index < 0 ||
        source->index_values[0] != (unsigned)source->register_index) {
        return false;
    }
    const int component = usil_operand_source_component(source, reference.lane);
    if (component < 0 || component > 3) {
        return false;
    }
    const USILConstantBuffer *declaration = NULL;
    for (int buffer = 0; buffer < match->ctx->program->cbuffer_count; ++buffer) {
        const USILConstantBuffer *candidate = &match->ctx->program->cbuffers[buffer];
        if (candidate->reg_idx == source->register_index) {
            if (declaration) {
                return false;
            }
            declaration = candidate;
        }
    }
    if (!declaration || declaration->size <= 0 ||
        source->index_values[1] >= (unsigned)declaration->size ||
        source->rel_offset0 != (int)source->index_values[1]) {
        return false;
    }
    *result = *source;
    select_component(result, component);
    return true;
}

static bool same_constant(const DXBCOperand *left, const DXBCOperand *right) {
    return left->register_index == right->register_index &&
           left->index_values[1] == right->index_values[1] && left->swizzle[0] == right->swizzle[0];
}

static bool record_constant(DXBCOperand values[HLSL_THRESHOLD_COUNT],
    bool present[HLSL_THRESHOLD_COUNT],
    unsigned slot,
    const DXBCOperand *operand) {
    if (present[slot]) {
        return same_constant(&values[slot], operand);
    }
    values[slot] = *operand;
    present[slot] = true;
    return true;
}

static bool literal_one(ThresholdMatch *match, ThresholdReference reference) {
    ThresholdNode node;
    if (!resolve_reference(match, &reference, false, &node) || node.instruction >= 0) {
        return false;
    }
    const DXBCOperand *source = reference_operand(match, reference);
    const int component = usil_operand_source_component(source, reference.lane);
    if (source->type != OPERAND_TYPE_IMMEDIATE32 ||
        (source->imm_value_count != 1 && source->imm_value_count != 4) ||
        source->immediate_word_count != source->imm_value_count || component < 0 || component > 3) {
        return false;
    }
    const int word = source->imm_value_count == 1 ? 0 : component;
    return source->imm_values[word] == UINT32_C(0x3f800000) &&
           source->immediate_words[word] == UINT32_C(0x3f800000);
}

static bool index_source(ThresholdMatch *match, ThresholdReference reference) {
    const DXBCOperand *source = reference_operand(match, reference);
    if (!plain_operand(source, false) ||
        (source->type != OPERAND_TYPE_TEMP && source->type != OPERAND_TYPE_INPUT) ||
        source->register_index_dim != 1 || !source->index_has_immediate[0] ||
        source->index_representations[0] || source->index_value_exceeds_int[0] ||
        source->register_index < 0 || source->index_values[0] != (unsigned)source->register_index) {
        return false;
    }
    const int component = usil_operand_source_component(source, reference.lane);
    const int variable =
        source->type == OPERAND_TYPE_TEMP ? variable_at(match->ctx, reference) : -1;
    if (component < 0 || component > 3 ||
        (source->type == OPERAND_TYPE_TEMP &&
            (variable < 0 || variable >= match->ctx->ssa.ssa_var_count))) {
        return false;
    }
    if (match->has_index) {
        return match->candidate.index.type == source->type &&
               match->candidate.index.register_index == source->register_index &&
               match->candidate.index.swizzle[0] == component && match->index_variable == variable;
    }
    match->candidate.index = *source;
    select_component(&match->candidate.index, component);
    match->index_variable = variable;
    match->has_index = true;
    return true;
}

static bool distance_value(
    ThresholdMatch *match, ThresholdReference reference, bool negate, unsigned slot) {
    ThresholdNode conversion;
    if (!resolve_reference(match, &reference, negate, &conversion) || conversion.instruction < 0) {
        return false;
    }
    const USILInstruction *instruction = &match->ctx->program->instructions[conversion.instruction];
    if (!instruction_shape(instruction, USIL_OP_ITOF, 2, false)) {
        return false;
    }
    reference = (ThresholdReference){conversion.instruction, 1, conversion.lane};
    ThresholdNode difference;
    if (!resolve_reference(match, &reference, false, &difference) || difference.instruction < 0) {
        return false;
    }
    instruction = &match->ctx->program->instructions[difference.instruction];
    DXBCOperand cutoff;
    return instruction_shape(instruction, USIL_OP_IADD, 3, false) &&
           index_source(match, (ThresholdReference){difference.instruction, 1, difference.lane}) &&
           constant_scalar(match,
               (ThresholdReference){difference.instruction, 2, difference.lane},
               true,
               &cutoff) &&
           record_constant(match->candidate.cutoffs, match->has_cutoff, slot, &cutoff);
}

static bool positive_clamp(ThresholdMatch *match, ThresholdReference reference, unsigned slot) {
    ThresholdNode node;
    if (!resolve_reference(match, &reference, false, &node) || node.instruction < 0 ||
        !instruction_shape(
            &match->ctx->program->instructions[node.instruction], USIL_OP_ADD, 3, true)) {
        return false;
    }
    return literal_one(match, (ThresholdReference){node.instruction, 2, node.lane}) &&
           distance_value(match, (ThresholdReference){node.instruction, 1, node.lane}, false, slot);
}

static bool negative_clamp(ThresholdMatch *match, ThresholdReference reference, unsigned slot) {
    ThresholdNode node;
    if (!resolve_reference(match, &reference, false, &node) || node.instruction < 0 ||
        !instruction_shape(
            &match->ctx->program->instructions[node.instruction], USIL_OP_MOV, 2, true)) {
        return false;
    }
    return distance_value(match, (ThresholdReference){node.instruction, 1, node.lane}, true, slot);
}

static bool threshold_weight(ThresholdMatch *match, ThresholdReference reference, unsigned slot) {
    if (slot == HLSL_THRESHOLD_COUNT - 1) {
        ThresholdMatch trial = *match;
        if (positive_clamp(&trial, reference, slot)) {
            *match = trial;
            return true;
        }
    }
    ThresholdNode node;
    if (!resolve_reference(match, &reference, false, &node) || node.instruction < 0 ||
        !instruction_shape(
            &match->ctx->program->instructions[node.instruction], USIL_OP_MUL, 3, false)) {
        return false;
    }
    for (int first = 1; first <= 2; ++first) {
        ThresholdMatch trial = *match;
        const ThresholdReference positive = {node.instruction, first, node.lane};
        const ThresholdReference negative = {node.instruction, 3 - first, node.lane};
        if (positive_clamp(&trial, positive, slot) &&
            (slot == HLSL_THRESHOLD_COUNT - 1 ? literal_one(&trial, negative)
                                              : negative_clamp(&trial, negative, slot + 1))) {
            *match = trial;
            return true;
        }
    }
    return false;
}

static bool weighted_half(ThresholdMatch *match, ThresholdReference reference, unsigned first) {
    ThresholdNode node;
    if (!resolve_reference(match, &reference, false, &node) || node.instruction < 0 ||
        !instruction_shape(
            &match->ctx->program->instructions[node.instruction], USIL_OP_DP4, 3, false)) {
        return false;
    }
    for (int flags = 1; flags <= 2; ++flags) {
        ThresholdMatch trial = *match;
        bool matches = true;
        for (unsigned lane = 0; matches && lane < 4; ++lane) {
            ThresholdReference source = {node.instruction, flags, (int)lane};
            ThresholdNode copy;
            DXBCOperand level;
            matches =
                resolve_reference(&trial, &source, false, &copy) && copy.instruction < 0 &&
                constant_scalar(&trial, source, false, &level) &&
                record_constant(trial.candidate.levels, trial.has_level, first + lane, &level) &&
                threshold_weight(&trial,
                    (ThresholdReference){node.instruction, 3 - flags, (int)lane},
                    first + lane);
        }
        if (matches) {
            *match = trial;
            return true;
        }
    }
    return false;
}

static bool contiguous_constants(const DXBCOperand operands[HLSL_THRESHOLD_COUNT]) {
    const uint64_t first = operands[0].index_values[1] * 4u + operands[0].swizzle[0];
    for (unsigned index = 1; index < HLSL_THRESHOLD_COUNT; ++index) {
        if (operands[index].register_index != operands[0].register_index ||
            operands[index].index_values[1] * 4u + operands[index].swizzle[0] != first + index) {
            return false;
        }
    }
    return true;
}

typedef struct {
    const HLSLPhiNode *phi;
    int incoming_count;
} ThresholdPhi;

static bool closed_region(const ThresholdMatch *match) {
    const HLSLEmitterContext *ctx = match->ctx;
    const int first = match->candidate.first_instruction;
    const int last = match->candidate.last_instruction;
    const int result_lane = usil_operand_source_component(&match->candidate.destination, 0);
    const int result_variable = variable_at(ctx, (ThresholdReference){last, 0, result_lane});
    const size_t count = (size_t)ctx->ssa.ssa_var_count;
    if (dxbc_size_multiply_overflows(count, sizeof(bool)) ||
        dxbc_size_multiply_overflows(count, sizeof(ThresholdPhi)) ||
        dxbc_size_multiply_overflows(count, sizeof(int))) {
        return false;
    }
    bool *external = calloc(count, sizeof(*external));
    ThresholdPhi *phis = calloc(count, sizeof(*phis));
    int *queue = malloc(count * sizeof(*queue));
    bool success = false;
    size_t queued = 0;
    if (!external || !phis || !queue || result_variable < 0 ||
        (match->index_variable >= 0 && ctx->ssa.ssa_var_defs[match->index_variable] >= first)) {
        goto cleanup;
    }
    for (int index = first; index <= last; ++index) {
        const uint8_t written =
            usil_operand_destination_lane_mask(&ctx->program->instructions[index].operands[0]);
        if (!written || match->owned[index - match->base] != written ||
            ctx->cfg.instruction_block[index] != match->block) {
            goto cleanup;
        }
    }
    for (int block = 0; block < ctx->cfg.block_count; ++block) {
        const HLSLBlockPhis *source = &ctx->ssa.block_phis[block];
        if (source->phi_count < 0 || source->phi_count > ctx->ssa.ssa_var_count ||
            (source->phi_count && !source->phis)) {
            goto cleanup;
        }
        for (int index = 0; index < source->phi_count; ++index) {
            const HLSLPhiNode *phi = &source->phis[index];
            if (phi->ssa_var < 0 || (size_t)phi->ssa_var >= count || phis[phi->ssa_var].phi) {
                goto cleanup;
            }
            const int incoming = ctx->cfg.blocks[block].predecessor_count;
            if (incoming < 0 || incoming > ctx->cfg.block_count ||
                (incoming && !phi->incoming_vars)) {
                goto cleanup;
            }
            phis[phi->ssa_var] = (ThresholdPhi){phi, incoming};
        }
    }
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        const USILInstruction *instruction = &ctx->program->instructions[index];
        if (instruction->operand_count < 0 || instruction->operand_count > DXBC_MAX_OPERANDS) {
            goto cleanup;
        }
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            const DXBCOperand *source = &instruction->operands[operand];
            const DXBCOperand *relative[3] = {source->rel_op0, source->rel_op1, source->rel_op2};
            for (int dimension = 0; dimension < 3; ++dimension) {
                const DXBCOperand *address = relative[dimension];
                if (!address) {
                    continue;
                }
                if (address->rel_op0 || address->rel_op1 || address->rel_op2) {
                    goto cleanup;
                }
                if (address->type == OPERAND_TYPE_TEMP) {
                    if (!ctx->ssa.relative_operand_ssa_vars) {
                        goto cleanup;
                    }
                    const int variable =
                        ctx->ssa.relative_operand_ssa_vars[((size_t)index * DXBC_MAX_OPERANDS +
                                                               (unsigned)operand) *
                                                               4u +
                                                           (unsigned)dimension];
                    if (variable < 0 || (size_t)variable >= count) {
                        goto cleanup;
                    }
                    if (!external[variable]) {
                        external[variable] = true;
                        queue[queued++] = variable;
                    }
                }
            }
            if (index >= first && index <= last) {
                continue;
            }
            USILOperandUseInfo use;
            if (!usil_instruction_operand_use(ctx->program, instruction, operand, &use)) {
                goto cleanup;
            }
            if (use.use != USIL_OPERAND_USE_SOURCE || source->type != OPERAND_TYPE_TEMP) {
                continue;
            }
            for (int lane = 0; lane < 4; ++lane) {
                if (!(use.source_lane_mask & (1u << lane))) {
                    continue;
                }
                const int variable = variable_at(ctx, (ThresholdReference){index, operand, lane});
                if (variable >= 0 && (size_t)variable < count && !external[variable]) {
                    external[variable] = true;
                    queue[queued++] = variable;
                }
            }
        }
    }
    /* Structural Phi nodes may be dead. Follow only Phis reached by real
     * instruction/address uses, preserving live escapes without treating
     * unused join records as runtime consumers. Each variable is queued once. */
    for (size_t next = 0; next < queued; ++next) {
        const ThresholdPhi *source = &phis[queue[next]];
        if (!source->phi) {
            continue;
        }
        for (int edge = 0; edge < source->incoming_count; ++edge) {
            const int variable = source->phi->incoming_vars[edge];
            if (variable < 0) {
                continue;
            }
            if ((size_t)variable >= count) {
                goto cleanup;
            }
            if (!external[variable]) {
                external[variable] = true;
                queue[queued++] = variable;
            }
        }
    }
    for (int index = first; index <= last; ++index) {
        const uint8_t written = match->owned[index - match->base];
        for (int lane = 0; lane < 4; ++lane) {
            if (!(written & (1u << lane))) {
                continue;
            }
            const int variable = variable_at(ctx, (ThresholdReference){index, 0, lane});
            if (variable < 0 || (size_t)variable >= count ||
                (variable != result_variable && external[variable])) {
                goto cleanup;
            }
        }
    }
    success = true;
cleanup:
    free(queue);
    free(phis);
    free(external);
    return success;
}

bool hlsl_threshold_mask_match(
    const HLSLEmitterContext *ctx, int instruction, HLSLThresholdMaskCandidate *candidate) {
    if (!ctx || !ctx->program || !ctx->program->instructions || !candidate ||
        !ctx->ssa.operand_ssa_vars || !ctx->ssa.ssa_var_defs ||
        !ctx->use_def.definition_use_counts ||
        ctx->program->program_type != DXBC_PROGRAM_TYPE_VERTEX ||
        ctx->program->instruction_count <= 0 || ctx->program->instruction_count > 4096 ||
        ctx->program->instruction_alloc < ctx->program->instruction_count ||
        !ctx->cfg.instruction_block || !ctx->cfg.blocks || !ctx->ssa.block_phis ||
        ctx->cfg.block_count <= 0 || ctx->cfg.block_count > 4096 ||
        ctx->cfg.instruction_count != ctx->program->instruction_count ||
        ctx->use_def.instruction_count != ctx->program->instruction_count ||
        ctx->program->cbuffer_count < 1 || !ctx->program->cbuffers ||
        ctx->program->cbuffer_alloc < ctx->program->cbuffer_count ||
        ctx->ssa.instruction_count != ctx->program->instruction_count ||
        ctx->ssa.ssa_var_count <= 0 || ctx->ssa.ssa_var_count > 65536 || instruction < 0 ||
        instruction >= ctx->program->instruction_count ||
        !compiler_float_truthiness_comparison(
            ctx->program, &ctx->program->instructions[instruction])) {
        return false;
    }
    const DXBCOperand *destination = &ctx->program->instructions[instruction].operands[0];
    if (!plain_operand(destination, false) || destination->type != OPERAND_TYPE_TEMP) {
        return false;
    }
    int lane = 0;
    while (lane < 4 && !(destination->destination_mask & (16 << lane))) {
        ++lane;
    }
    unsigned steps = 0;
    ThresholdMatch match = {.ctx = ctx,
        .candidate = {.first_instruction = instruction, .last_instruction = instruction},
        .base = instruction >= HLSL_THRESHOLD_REGION_LIMIT
                    ? instruction - HLSL_THRESHOLD_REGION_LIMIT + 1
                    : 0,
        .block = ctx->cfg.instruction_block[instruction],
        .index_variable = -1,
        .steps = &steps};
    match.candidate.destination = *destination;
    select_component(&match.candidate.destination, lane);
    if (match.block < 0 || match.block >= ctx->cfg.block_count ||
        !own_node(&match, (ThresholdNode){instruction, lane})) {
        return false;
    }
    ThresholdReference sum = {instruction, 2, lane};
    ThresholdNode addition;
    if (!resolve_reference(&match, &sum, false, &addition) || addition.instruction < 0 ||
        !instruction_shape(
            &ctx->program->instructions[addition.instruction], USIL_OP_ADD, 3, false)) {
        return false;
    }
    /* Either physical DP4 order can arise from register reuse. This chooses
     * a source candidate; it does not certify floating-point reordering.
     * Acceptance still requires a complete released-container comparison. */
    for (int lower = 2; lower >= 1; --lower) {
        ThresholdMatch trial = match;
        if (weighted_half(
                &trial, (ThresholdReference){addition.instruction, lower, addition.lane}, 0) &&
            weighted_half(
                &trial, (ThresholdReference){addition.instruction, 3 - lower, addition.lane}, 4) &&
            trial.has_index && contiguous_constants(trial.candidate.cutoffs) &&
            contiguous_constants(trial.candidate.levels) && closed_region(&trial)) {
            *candidate = trial.candidate;
            return true;
        }
    }
    return false;
}
