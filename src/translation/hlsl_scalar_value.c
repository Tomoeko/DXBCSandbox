// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <string.h>

bool hlsl_scalar_modifier(const DXBCOperand *operand, unsigned expected) {
    const bool negate = (expected & 1u) != 0;
    const bool absolute = (expected & 2u) != 0;
    return operand->has_neg == negate && operand->has_abs == absolute && !operand->min_precision &&
           !operand->rel_op0 && !operand->rel_op1 && !operand->rel_op2 &&
           (expected ? operand->extended_token_count == 1 && operand->extended_tokens &&
                           operand->extended_tokens[0] == (UINT32_C(1) | expected << 6u)
                     : !operand->extended_token_count && !operand->extended_tokens);
}

int hlsl_scalar_variable(const HLSLEmitterContext *ctx, int instruction, int operand, int lane) {
    return ctx->ssa
        .operand_ssa_vars[((size_t)instruction * DXBC_MAX_OPERANDS + (unsigned)operand) * 4u +
                          (unsigned)lane];
}

bool hlsl_scalar_register(HLSLEmitterContext *ctx, const DXBCOperand *operand) {
    const int limit = operand->type == OPERAND_TYPE_TEMP ? ctx->temp_state_count : 32;
    return (operand->type == OPERAND_TYPE_TEMP || operand->type == OPERAND_TYPE_INPUT) &&
           operand->register_index >= 0 && operand->register_index < limit &&
           operand->register_index_dim == 1 && operand->index_has_immediate[0] &&
           !operand->index_representations[0] && !operand->index_value_exceeds_int[0] &&
           operand->index_values[0] == (unsigned)operand->register_index &&
           (operand->type != OPERAND_TYPE_TEMP ||
               !is_register_decomposed(ctx, operand->register_index));
}

bool hlsl_scalar_fixed_cbuffer(const DXBCOperand *operand) {
    if (!operand || !hlsl_scalar_modifier(operand, 0) ||
        operand->type != OPERAND_TYPE_CONSTANT_BUFFER || operand->register_index < 0 ||
        operand->register_index_dim != 2 || operand->rel_offset0 < 0 ||
        operand->index_values[0] != (unsigned)operand->register_index ||
        operand->index_values[1] != (unsigned)operand->rel_offset0) {
        return false;
    }
    for (unsigned dimension = 0; dimension < 2; ++dimension) {
        if (!operand->index_has_immediate[dimension] || operand->index_representations[dimension] ||
            operand->index_value_exceeds_int[dimension]) {
            return false;
        }
    }
    return true;
}

static bool definition_matches(
    HLSLEmitterContext *ctx, int definition, int operand, int reg, int component, int variable) {
    const DXBCOperand *destination = &ctx->program->instructions[definition].operands[operand];
    return destination->type == OPERAND_TYPE_TEMP && destination->register_index == reg &&
           (usil_operand_destination_lane_mask(destination) & (1u << component)) &&
           hlsl_scalar_variable(ctx, definition, operand, component) == variable;
}

bool hlsl_scalar_value(
    HLSLEmitterContext *ctx, int instruction, int operand, int lane, HLSLScalarValue *value) {
    const DXBCOperand *source = &ctx->program->instructions[instruction].operands[operand];
    const int component = usil_operand_source_component(source, lane);
    if (!hlsl_scalar_register(ctx, source) || component < 0 || component > 3) {
        return false;
    }
    int variable = -1;
    if (source->type == OPERAND_TYPE_TEMP) {
        variable = hlsl_scalar_variable(ctx, instruction, operand, lane);
        if (variable < 0 || variable >= ctx->ssa.ssa_var_count) {
            return false;
        }
        const int definition = ctx->ssa.ssa_var_defs[variable];
        if (definition >= instruction) {
            return false;
        }
        if (definition >= 0) {
            if (!definition_matches(
                    ctx, definition, 0, source->register_index, component, variable)) {
                /* SINCOS and the integer multi-output operations can define
                 * this value through their second destination. */
                const USILInstruction *producer = ctx->program->instructions + definition;
                USILOperandUseInfo use;
                if (producer->operand_count < 2 ||
                    !usil_instruction_operand_use(ctx->program, producer, 1, &use) ||
                    use.use != USIL_OPERAND_USE_DESTINATION ||
                    !definition_matches(
                        ctx, definition, 1, source->register_index, component, variable)) {
                    return false;
                }
            }
        }
    }
    *value = (HLSLScalarValue){.operand = *source, .component = component, .variable = variable};
    value->operand.has_neg = false;
    value->operand.has_abs = false;
    value->operand.extended_token_count = 0;
    value->operand.extended_tokens = NULL;
    value->operand.swizzle_mode = 2;
    for (unsigned index = 0; index < 4; ++index) {
        value->operand.swizzle[index] = (uint8_t)component;
    }
    return true;
}

bool hlsl_scalar_equal(const HLSLScalarValue *left, const HLSLScalarValue *right) {
    return left->operand.type == right->operand.type &&
           left->operand.register_index == right->operand.register_index &&
           left->component == right->component && left->variable == right->variable;
}

bool hlsl_scalar_stage_graph_supported(HLSLEmitterContext *ctx, DXBCProgramType stage) {
    if (!ctx || !ctx->program) {
        return false;
    }
    const USILProgram *program = ctx->program;
    const bool vertex = stage == DXBC_PROGRAM_TYPE_VERTEX;
    if (!vertex && stage != DXBC_PROGRAM_TYPE_PIXEL) {
        return false;
    }
    const char *model4 = vertex ? "vs_4_0" : "ps_4_0";
    const char *model5 = vertex ? "vs_5_0" : "ps_5_0";
    return program->instructions && program->instruction_count > 0 &&
           program->instruction_count <= 4096 &&
           program->instruction_alloc >= program->instruction_count &&
           program->program_type == stage && program->has_stage_contract &&
           program->has_parsed_signature_authority && !program->shader_model_minor &&
           ((program->shader_model_major == 4 && !strcmp(program->shader_type_model, model4)) ||
               (program->shader_model_major == 5 && !strcmp(program->shader_type_model, model5))) &&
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

bool hlsl_scalar_graph_supported(HLSLEmitterContext *ctx) {
    return hlsl_scalar_stage_graph_supported(ctx, DXBC_PROGRAM_TYPE_PIXEL);
}

bool hlsl_scalar_join_definition(HLSLEmitterContext *ctx,
    int block,
    int reg,
    int lane,
    int known_definition,
    int *other_definition) {
    if (!other_definition || !hlsl_scalar_graph_supported(ctx) || !ctx->ssa.block_phis ||
        block < 0 || block >= ctx->cfg.block_count || reg < 0 || reg >= ctx->temp_state_count ||
        lane < 0 || lane > 3 || known_definition < 0 ||
        known_definition >= ctx->program->instruction_count ||
        ctx->cfg.blocks[block].predecessor_count != 2) {
        return false;
    }
    const HLSLBlockPhis *phis = ctx->ssa.block_phis + block;
    if (phis->phi_count < 0 || phis->phi_count > 256) {
        return false;
    }
    for (int index = 0; index < phis->phi_count; ++index) {
        const HLSLPhiNode *phi = phis->phis + index;
        if (phi->register_index != reg || phi->component != lane) {
            continue;
        }
        if (!phi->incoming_vars || !phi->incoming_blocks || phi->ssa_var < 0 ||
            phi->ssa_var >= ctx->ssa.ssa_var_count ||
            ctx->ssa.ssa_var_defs[phi->ssa_var] != HLSL_DEFINITION_AMBIGUOUS) {
            return false;
        }
        int definitions[2];
        for (int edge = 0; edge < 2; ++edge) {
            const int variable = phi->incoming_vars[edge];
            if (variable < 0 || variable >= ctx->ssa.ssa_var_count ||
                phi->incoming_blocks[edge] != ctx->cfg.blocks[block].predecessors[edge]) {
                return false;
            }
            definitions[edge] = ctx->ssa.ssa_var_defs[variable];
            if (definitions[edge] < 0 || definitions[edge] >= ctx->program->instruction_count ||
                !definition_matches(ctx, definitions[edge], 0, reg, lane, variable)) {
                return false;
            }
        }
        const bool first_known = definitions[0] == known_definition;
        const bool second_known = definitions[1] == known_definition;
        if (first_known == second_known) {
            return false;
        }
        *other_definition = definitions[first_known ? 1 : 0];
        return true;
    }
    return false;
}
