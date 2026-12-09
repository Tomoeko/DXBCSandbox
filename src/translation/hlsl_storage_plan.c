// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_emitter_internal.h"
#include "translation/usil_validation.h"
#include "hlsl_scalar_value.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static bool instruction_requires_raw_storage(const USILInstruction *instruction);

static unsigned mixed_output_word_mask(const USILProgram *program, unsigned reg) {
    unsigned floats = 0;
    unsigned words = 0;
    unsigned seen = 0;
    for (int index = 0; index < program->output_count; ++index) {
        const DXBCSignatureElement *field = program->outputs + index;
        if (field->register_id != reg) {
            continue;
        }
        if (!field->mask || field->mask > 15 || (seen & field->mask) || field->min_precision ||
            field->stream_index || field->component_type < 1 || field->component_type > 3) {
            return 0;
        }
        seen |= field->mask;
        if (field->component_type == 3) {
            floats |= field->mask;
        } else {
            words |= field->mask;
        }
    }
    return floats ? words : 0;
}

/* The ordinary float carrier loses small integer payloads in FXC, even across
 * asfloat/asuint. Separate word locals cover disjoint MOV/bitwise stores;
 * other writes and output reads retain the existing unverified candidate. */
static bool output_word_writes_supported(const USILProgram *program, unsigned reg, unsigned words) {
    bool written = false;
    for (int index = 0; index < program->instruction_count; ++index) {
        const USILInstruction *code = program->instructions + index;
        if (!usil_instruction_shape_valid(program, code)) {
            return false;
        }
        for (int operand = 0; operand < code->operand_count; ++operand) {
            const DXBCOperand *value = code->operands + operand;
            if (value->type != OPERAND_TYPE_OUTPUT || value->register_index != (int)reg) {
                continue;
            }
            USILOperandUseInfo use;
            if (!usil_instruction_operand_use(program, code, operand, &use) ||
                use.use != USIL_OPERAND_USE_DESTINATION || operand != 0) {
                return false;
            }
            const unsigned mask = usil_operand_destination_lane_mask(value);
            if (!(mask & words)) {
                continue;
            }
            const bool word_store =
                code->opcode == USIL_OP_MOV ||
                (instruction_requires_raw_storage(code) && code->opcode != USIL_OP_SAMPLEINFO);
            if ((mask & ~words) || !word_store || code->saturate || code->precise_mask ||
                code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
                !hlsl_scalar_modifier(value, 0)) {
                return false;
            }
            for (int source = 1; source < code->operand_count; ++source) {
                if (!hlsl_scalar_modifier(code->operands + source, 0)) {
                    return false;
                }
            }
            written = true;
        }
    }
    return written;
}

static void prepare_output_word_storage(HLSLEmitterContext *ctx) {
    const USILProgram *program = ctx->program;
    if (!ctx->is_vertex || ctx->high_level_interface ||
        ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE || ctx->expression_source_map ||
        ctx->matrix_use_capture || ctx->stage_coverage || ctx->source_quality_forward_observer ||
        !program->instructions || program->instruction_count < 1 ||
        program->instruction_count > 4096 ||
        program->instruction_count > program->instruction_alloc ||
        program->program_type != DXBC_PROGRAM_TYPE_VERTEX || !program->has_stage_contract ||
        !program->has_parsed_signature_authority || program->shader_model_minor ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        strcmp(
            program->shader_type_model, program->shader_model_major == 4 ? "vs_4_0" : "vs_5_0") ||
        program->output_count < 1 || program->output_count > 128 ||
        program->output_count > program->output_alloc || !program->outputs) {
        return;
    }
    for (unsigned reg = 0; reg < HLSL_SM5_IO_REGISTER_COUNT; ++reg) {
        const unsigned mask = mixed_output_word_mask(program, reg);
        if (!mask || !output_word_writes_supported(program, reg, mask)) {
            continue;
        }
        char name[64];
        const int length = snprintf(name, sizeof(name), "o%u_words", reg);
        if (length > 0 && (size_t)length < sizeof(name) &&
            !hlsl_local_identifier_conflicts(ctx, name)) {
            ctx->output_word_masks[reg] = (uint8_t)mask;
        }
    }
}

static bool instruction_requires_raw_storage(
    const USILInstruction *instruction) {
    switch (instruction->opcode) {
        case USIL_OP_AND:
        case USIL_OP_OR:
        case USIL_OP_XOR:
        case USIL_OP_NOT:
        case USIL_OP_ISHL:
        case USIL_OP_ISHR:
        case USIL_OP_USHR:
        case USIL_OP_UBFE:
        case USIL_OP_BFI:
            return true;
        case USIL_OP_SAMPLEINFO:
            return instruction->sample_info_return_type == 1u;
        default:
            return false;
    }
}

bool build_hlsl_storage_plan(HLSLEmitterContext *ctx) {
    int register_count = ctx->program->temp_count > 0
                             ? ctx->program->temp_count
                             : 1;
    HLSLStoragePlan *plan = &ctx->storage_plan;
    plan->register_count = register_count;
    plan->register_storage =
        (unsigned char *)calloc((size_t)register_count,
                                sizeof(unsigned char));
    if (!plan->register_storage) return false;
    bool requires_raw_default = false;
    for (int index = 0; index < ctx->program->instruction_count; index++) {
        const USILInstruction *inst = &ctx->program->instructions[index];
        if (!instruction_requires_raw_storage(inst)) continue;
        requires_raw_default = true;
        for (int operand = 0; operand < inst->operand_count; operand++) {
            const DXBCOperand *value = &inst->operands[operand];
            if (value->type == OPERAND_TYPE_TEMP &&
                value->register_index >= 0 &&
                value->register_index < register_count)
                plan->register_storage[value->register_index] =
                    HLSL_TEMP_STORAGE_RAW_UINT;
        }
    }
    plan->default_storage = requires_raw_default
                                ? HLSL_TEMP_STORAGE_RAW_UINT
                                : HLSL_TEMP_STORAGE_FLOAT;
    /* Preserve the established whole-program storage ABI while emitters are
     * migrated to the per-register plan. This is a storage decision, not a
     * value-type inference. */
    ctx->use_uint_temps =
        plan->default_storage == HLSL_TEMP_STORAGE_RAW_UINT;
    prepare_output_word_storage(ctx);
    return true;
}

bool temp_register_requires_raw_storage(const HLSLEmitterContext *ctx,
                                        int reg) {
    return ctx->storage_plan.register_storage && reg >= 0 &&
           reg < ctx->storage_plan.register_count &&
           ctx->storage_plan.register_storage[reg] ==
               HLSL_TEMP_STORAGE_RAW_UINT;
}

void free_hlsl_storage_plan(HLSLEmitterContext *ctx) {
    memset(ctx->output_word_masks, 0, sizeof(ctx->output_word_masks));
    free(ctx->storage_plan.register_storage);
    ctx->storage_plan.register_storage = NULL;
    ctx->storage_plan.register_count = 0;
    ctx->storage_plan.default_storage = HLSL_TEMP_STORAGE_FLOAT;
}
