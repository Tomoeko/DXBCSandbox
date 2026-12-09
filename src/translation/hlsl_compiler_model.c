// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_emitter_internal.h"
#include "translation/usil_validation.h"
#include "hlsl_matrix_lift.h"
#include "hlsl_scalar_value.h"
#include "hlsl_compiler_lobe_graph.h"
#include "hlsl_compiler_tent_graph.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HLSL_XYZ_MASK (16 | 32 | 64)
#define HLSL_XYZW_MASK (16 | 32 | 64 | 128)

enum {
    HLSL_COMPILER_SCREEN_COMBINED = 0,
    HLSL_COMPILER_SCREEN_SPLIT = 1,
    HLSL_COMPILER_SCREEN_INPLACE = 2,
    HLSL_COMPILER_SCREEN_INPLACE_SCRATCH = 3,
};

static bool compiler_screen_pattern_is_inplace(unsigned char pattern) {
    return pattern == HLSL_COMPILER_SCREEN_INPLACE ||
           pattern == HLSL_COMPILER_SCREEN_INPLACE_SCRATCH;
}

static bool compiler_plain_operand(const DXBCOperand *operand) {
    return operand && !operand->has_abs && !operand->has_neg &&
           operand->min_precision == 0 && !operand->rel_op0 &&
           !operand->rel_op1 && !operand->rel_op2;
}

static bool compiler_instruction_shape(const USILInstruction *instruction,
                                       USILOpcode opcode,
                                       int operand_count) {
    return instruction && instruction->opcode == opcode &&
           instruction->operand_count == operand_count &&
           !instruction->saturate && instruction->precise_mask == 0;
}

static bool compiler_destination(const DXBCOperand *operand,
                                 DXBCOperandType type, int reg, int mask) {
    return compiler_plain_operand(operand) && operand->type == type &&
           operand->register_index == reg &&
           operand->destination_mask == mask;
}

static bool compiler_scalar_source(const DXBCOperand *operand,
                                   DXBCOperandType type, int reg,
                                   int component) {
    return compiler_plain_operand(operand) && operand->type == type &&
           operand->register_index == reg &&
           is_replicate_swizzle(operand) &&
           usil_operand_source_component(operand, 0) == component;
}

static bool compiler_vector_source(const DXBCOperand *operand,
                                   DXBCOperandType type, int reg,
                                   const int components[3]) {
    if (!compiler_plain_operand(operand) || operand->type != type ||
        operand->register_index != reg || operand->swizzle_mode != 1)
        return false;
    for (int lane = 0; lane < 3; lane++) {
        if (operand->swizzle[lane] != components[lane]) return false;
    }
    return true;
}

static bool compiler_negated_vector_source(const DXBCOperand *operand,
                                           DXBCOperandType type, int reg,
                                           const int components[3]) {
    if (!operand || !operand->has_neg || operand->has_abs) return false;
    DXBCOperand positive = *operand;
    positive.has_neg = false;
    return compiler_vector_source(&positive, type, reg, components);
}

static bool compiler_vector4_source(const DXBCOperand *operand,
                                    DXBCOperandType type, int reg,
                                    const int components[4]) {
    if (!compiler_plain_operand(operand) || operand->type != type ||
        operand->register_index != reg || operand->swizzle_mode != 1)
        return false;
    for (int lane = 0; lane < 4; lane++) {
        if (operand->swizzle[lane] != components[lane]) return false;
    }
    return true;
}

static bool compiler_static_cbuffer_row(const DXBCOperand *operand,
                                        int buffer, int row,
                                        const int components[3]) {
    return compiler_vector_source(operand, OPERAND_TYPE_CONSTANT_BUFFER,
                                  buffer, components) &&
           operand->register_index_dim == 2 &&
           operand->index_has_immediate[0] &&
           operand->index_has_immediate[1] &&
           !operand->index_value_exceeds_int[0] &&
           !operand->index_value_exceeds_int[1] &&
           operand->rel_offset0 == row;
}

static bool compiler_static_cbuffer_row4(const DXBCOperand *operand,
                                         int buffer, int row,
                                         const int components[4]) {
    return compiler_vector4_source(operand, OPERAND_TYPE_CONSTANT_BUFFER,
                                   buffer, components) &&
           operand->register_index_dim == 2 &&
           operand->index_has_immediate[0] &&
           operand->index_has_immediate[1] &&
           !operand->index_value_exceeds_int[0] &&
           !operand->index_value_exceeds_int[1] &&
           operand->rel_offset0 == row;
}

static bool compiler_mov_scalar(const USILInstruction *instruction,
                                int output_reg, int output_lane,
                                int source_reg, int source_lane) {
    return compiler_instruction_shape(instruction, USIL_OP_MOV, 2) &&
           compiler_destination(&instruction->operands[0],
                                OPERAND_TYPE_OUTPUT, output_reg,
                                16 << output_lane) &&
           compiler_scalar_source(&instruction->operands[1],
                                  OPERAND_TYPE_TEMP, source_reg,
                                  source_lane);
}

/* Exact inverse of D3DCompiler's packed tangent-frame lowering.  This is not
 * a source semantic or a Unity-name heuristic: every arithmetic edge, lane
 * permutation, sign dependency, and output lane is proven from the decoded
 * instruction stream.  Grouping the physical operations into logical
 * float3 values is required for D3DCompiler to choose the serialized lane
 * allocation again. */
static bool compiler_tangent_frame_matches(
    const USILProgram *program, int start,
    HLSLCompilerTangentFrame *out_frame) {
    static const int identity[3] = {0, 1, 2};
    if (!program || !out_frame || start < 0 ||
        start + 19 >= program->instruction_count)
        return false;
    const USILInstruction *instruction = program->instructions + start;
    if (!compiler_instruction_shape(&instruction[0], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[1], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&instruction[2], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&instruction[3], USIL_OP_DP3, 3) ||
        !compiler_instruction_shape(&instruction[4], USIL_OP_RSQ, 2) ||
        !compiler_instruction_shape(&instruction[5], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[6], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[7], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&instruction[8], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[9], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[19], USIL_OP_RET, 0))
        return false;

    const int tangent_reg = instruction[0].operands[0].register_index;
    const int input_reg = instruction[0].operands[1].register_index;
    const int matrix_buffer = instruction[0].operands[2].register_index;
    if (tangent_reg < 0 || input_reg < 0 || matrix_buffer < 0 ||
        !compiler_destination(&instruction[0].operands[0],
                              OPERAND_TYPE_TEMP, tangent_reg,
                              HLSL_XYZ_MASK) ||
        instruction[0].operands[1].type != OPERAND_TYPE_INPUT ||
        instruction[0].operands[2].type !=
            OPERAND_TYPE_CONSTANT_BUFFER)
        return false;

    int permutation[3];
    if (!compiler_plain_operand(&instruction[0].operands[2]) ||
        instruction[0].operands[2].swizzle_mode != 1)
        return false;
    for (int lane = 0; lane < 3; lane++) {
        permutation[lane] = instruction[0].operands[2].swizzle[lane];
        if (permutation[lane] < 0 || permutation[lane] > 2) return false;
        for (int previous = 0; previous < lane; previous++) {
            if (permutation[previous] == permutation[lane]) return false;
        }
    }

    int input_components[3];
    const DXBCOperand *matrix_rows[3] = {
        &instruction[0].operands[2], &instruction[1].operands[1],
        &instruction[2].operands[1]};
    const DXBCOperand *input_scalars[3] = {
        &instruction[0].operands[1], &instruction[1].operands[2],
        &instruction[2].operands[2]};
    for (int item = 0; item < 3; item++) {
        if (!compiler_plain_operand(input_scalars[item]) ||
            input_scalars[item]->type != OPERAND_TYPE_INPUT ||
            input_scalars[item]->register_index != input_reg ||
            !is_replicate_swizzle(input_scalars[item]))
            return false;
        input_components[item] =
            usil_operand_source_component(input_scalars[item], 0);
        if (input_components[item] < 0 || input_components[item] > 2 ||
            !compiler_static_cbuffer_row(matrix_rows[item], matrix_buffer,
                                         input_components[item],
                                         permutation))
            return false;
        for (int previous = 0; previous < item; previous++) {
            if (input_components[previous] == input_components[item])
                return false;
        }
        if (!compiler_destination(&instruction[item].operands[0],
                                  OPERAND_TYPE_TEMP, tangent_reg,
                                  HLSL_XYZ_MASK))
            return false;
        if (item > 0 &&
            (!compiler_vector_source(&instruction[item].operands[3],
                                     OPERAND_TYPE_TEMP, tangent_reg,
                                     identity)))
            return false;
    }

    const int scalar_reg = instruction[3].operands[0].register_index;
    const int scalar_lane = 3;
    if (scalar_reg < 0 ||
        !compiler_destination(&instruction[3].operands[0],
                              OPERAND_TYPE_TEMP, scalar_reg,
                              16 << scalar_lane) ||
        !compiler_vector_source(&instruction[3].operands[1],
                                OPERAND_TYPE_TEMP, tangent_reg, identity) ||
        !compiler_vector_source(&instruction[3].operands[2],
                                OPERAND_TYPE_TEMP, tangent_reg, identity) ||
        !compiler_destination(&instruction[4].operands[0],
                              OPERAND_TYPE_TEMP, scalar_reg,
                              16 << scalar_lane) ||
        !compiler_scalar_source(&instruction[4].operands[1],
                                OPERAND_TYPE_TEMP, scalar_reg, scalar_lane) ||
        !compiler_destination(&instruction[5].operands[0],
                              OPERAND_TYPE_TEMP, tangent_reg,
                              HLSL_XYZ_MASK) ||
        !compiler_scalar_source(&instruction[5].operands[1],
                                OPERAND_TYPE_TEMP, scalar_reg, scalar_lane) ||
        !compiler_vector_source(&instruction[5].operands[2],
                                OPERAND_TYPE_TEMP, tangent_reg, identity))
        return false;

    const DXBCOperand *cross_mul_left = &instruction[6].operands[1];
    const DXBCOperand *cross_mul_right = &instruction[6].operands[2];
    if (!compiler_plain_operand(cross_mul_left) ||
        !compiler_plain_operand(cross_mul_right) ||
        cross_mul_left->type != OPERAND_TYPE_TEMP ||
        cross_mul_right->type != OPERAND_TYPE_TEMP)
        return false;
    const DXBCOperand *cross_mul_tangent = NULL;
    const DXBCOperand *cross_mul_normal = NULL;
    if (cross_mul_left->register_index == tangent_reg &&
        cross_mul_right->register_index != tangent_reg) {
        cross_mul_tangent = cross_mul_left;
        cross_mul_normal = cross_mul_right;
    } else if (cross_mul_right->register_index == tangent_reg &&
               cross_mul_left->register_index != tangent_reg) {
        cross_mul_tangent = cross_mul_right;
        cross_mul_normal = cross_mul_left;
    } else {
        return false;
    }
    const int normal_reg = cross_mul_normal->register_index;
    const int binormal_reg = instruction[6].operands[0].register_index;
    if (normal_reg < 0 || normal_reg == tangent_reg ||
        binormal_reg < 0 || binormal_reg == normal_reg ||
        binormal_reg == tangent_reg ||
        !compiler_destination(&instruction[6].operands[0],
                              OPERAND_TYPE_TEMP, binormal_reg,
                              HLSL_XYZ_MASK) ||
        !compiler_destination(&instruction[7].operands[0],
                              OPERAND_TYPE_TEMP, binormal_reg,
                              HLSL_XYZ_MASK) ||
        !compiler_negated_vector_source(&instruction[7].operands[3],
                                        OPERAND_TYPE_TEMP, binormal_reg,
                                        identity))
        return false;
    for (int lane = 0; lane < 3; lane++) {
        const int previous_normal = (lane + 2) % 3;
        const int previous_tangent = (lane + 1) % 3;
        const int add_normal = (lane + 1) % 3;
        const int add_tangent = (lane + 2) % 3;
        const int mul_normal =
            usil_operand_source_component(cross_mul_normal, lane);
        const int mul_tangent_physical =
            usil_operand_source_component(cross_mul_tangent, lane);
        const int mad_normal =
            usil_operand_source_component(&instruction[7].operands[1], lane);
        const int mad_tangent_physical =
            usil_operand_source_component(&instruction[7].operands[2], lane);
        if (mul_normal != previous_normal || mad_normal != add_normal ||
            mul_tangent_physical < 0 || mul_tangent_physical > 2 ||
            mad_tangent_physical < 0 || mad_tangent_physical > 2 ||
            permutation[mul_tangent_physical] != previous_tangent ||
            permutation[mad_tangent_physical] != add_tangent)
            return false;
    }
    if (!compiler_plain_operand(&instruction[7].operands[1]) ||
        instruction[7].operands[1].type != OPERAND_TYPE_TEMP ||
        instruction[7].operands[1].register_index != normal_reg ||
        !compiler_plain_operand(&instruction[7].operands[2]) ||
        instruction[7].operands[2].type != OPERAND_TYPE_TEMP ||
        instruction[7].operands[2].register_index != tangent_reg)
        return false;

    if (!compiler_destination(&instruction[8].operands[0],
                              OPERAND_TYPE_TEMP, scalar_reg,
                              16 << scalar_lane) ||
        !compiler_scalar_source(&instruction[8].operands[1],
                                OPERAND_TYPE_INPUT, input_reg, 3) ||
        !compiler_plain_operand(&instruction[8].operands[2]) ||
        instruction[8].operands[2].type != OPERAND_TYPE_CONSTANT_BUFFER ||
        instruction[8].operands[2].register_index != matrix_buffer ||
        !is_replicate_swizzle(&instruction[8].operands[2]) ||
        !compiler_destination(&instruction[9].operands[0],
                              OPERAND_TYPE_TEMP, binormal_reg,
                              HLSL_XYZ_MASK) ||
        !compiler_scalar_source(&instruction[9].operands[1],
                                OPERAND_TYPE_TEMP, scalar_reg, scalar_lane) ||
        !compiler_vector_source(&instruction[9].operands[2],
                                OPERAND_TYPE_TEMP, binormal_reg, identity))
        return false;

    const int output0 = instruction[10].operands[0].register_index;
    const int output1 = instruction[13].operands[0].register_index;
    const int output2 = instruction[14].operands[0].register_index;
    int inverse_permutation[3] = {-1, -1, -1};
    for (int lane = 0; lane < 3; lane++)
        inverse_permutation[permutation[lane]] = lane;
    if (output0 < 0 || output1 < 0 || output2 < 0 ||
        output0 == output1 || output0 == output2 || output1 == output2 ||
        !compiler_mov_scalar(&instruction[10], output0, 1,
                             binormal_reg, 0) ||
        !compiler_mov_scalar(&instruction[11], output0, 2,
                             normal_reg, 0) ||
        !compiler_mov_scalar(&instruction[12], output0, 0,
                             tangent_reg, inverse_permutation[0]) ||
        !compiler_mov_scalar(&instruction[13], output1, 0,
                             tangent_reg, inverse_permutation[1]) ||
        !compiler_mov_scalar(&instruction[14], output2, 0,
                             tangent_reg, inverse_permutation[2]) ||
        !compiler_mov_scalar(&instruction[15], output1, 2,
                             normal_reg, 1) ||
        !compiler_mov_scalar(&instruction[16], output2, 2,
                             normal_reg, 2) ||
        !compiler_mov_scalar(&instruction[17], output1, 1,
                             binormal_reg, 1) ||
        !compiler_mov_scalar(&instruction[18], output2, 1,
                             binormal_reg, 2))
        return false;

    *out_frame = (HLSLCompilerTangentFrame){
        .valid = true,
        .end_instruction = start + 18,
        .normal_register = normal_reg,
        .tangent_register = tangent_reg,
        .binormal_register = binormal_reg,
        .tangent_input_register = input_reg,
        .output_registers = {output0, output1, output2}};
    return true;
}

bool hlsl_compiler_tangent_frame_matches(const USILProgram *program,
                                         int instruction) {
    HLSLCompilerTangentFrame frame;
    return compiler_tangent_frame_matches(program, instruction, &frame);
}

static bool compiler_operand_temp_read_mask(
    const DXBCOperand *operand, bool operand_is_source,
    uint8_t logical_lane_mask, int reg, unsigned int depth,
    unsigned int *read_mask) {
    if (!read_mask) return false;
    if (!operand) return true;
    if (depth >= DXBC_MAX_NESTED_OPERAND_TOKENS) return false;

    if (operand_is_source &&
        (operand->type == OPERAND_TYPE_TEMP ||
         operand->type == OPERAND_TYPE_INDEXABLE_TEMP) &&
        operand->register_index == reg) {
        if (operand->swizzle_mode == 0) {
            /* Mask-selection sources retain their physical lane in the
             * operand mask.  In particular IF r0.z is operand zero with
             * destination_mask == 0x40, not a destination write. */
            *read_mask |=
                ((unsigned int)operand->destination_mask >> 4) & 0x0fu;
        } else if (operand->swizzle_mode == 1) {
            for (int lane = 0; lane < 4; ++lane) {
                if ((logical_lane_mask & (uint8_t)(1u << lane)) == 0)
                    continue;
                const int component = operand->swizzle[lane];
                if (component < 0 || component > 3) return false;
                *read_mask |= 1u << component;
            }
        } else if (operand->swizzle_mode == 2) {
            const int component = operand->swizzle[0];
            if (logical_lane_mask == 0 || component < 0 || component > 3)
                return false;
            *read_mask |= 1u << component;
        } else {
            return false;
        }
    }

    const DXBCOperand *relative_operands[3] = {
        operand->rel_op0, operand->rel_op1, operand->rel_op2};
    for (size_t relative = 0; relative < 3; ++relative) {
        if (!compiler_operand_temp_read_mask(
                relative_operands[relative], true, 1u, reg, depth + 1u,
                read_mask)) {
            return false;
        }
    }
    return true;
}

/* Derive both sides of the use/def relation from the validated opcode table.
 * No operand-position or destination-mask heuristic is authoritative here:
 * control-flow sources occupy operand zero and SM4/5 IMUL/UDIV/SINCOS each
 * have two destination operands.  Relative indices are executable sources
 * even when attached to a destination or binding operand. */
static bool compiler_instruction_temp_access_masks(
    const USILProgram *program, const USILInstruction *instruction, int reg,
    unsigned int *read_mask, unsigned int *write_mask) {
    if (read_mask) *read_mask = 0u;
    if (write_mask) *write_mask = 0u;
    if (!program || !instruction || reg < 0 || !read_mask || !write_mask ||
        !usil_instruction_shape_valid(program, instruction)) {
        return false;
    }

    for (int operand_index = 0;
         operand_index < instruction->operand_count; ++operand_index) {
        USILOperandUseInfo use;
        if (!usil_instruction_operand_use(program, instruction,
                                          operand_index, &use) ||
            use.use == USIL_OPERAND_USE_INVALID) {
            return false;
        }
        const DXBCOperand *operand = &instruction->operands[operand_index];
        if (!compiler_operand_temp_read_mask(
                operand, use.use == USIL_OPERAND_USE_SOURCE,
                use.source_lane_mask, reg, 0u, read_mask)) {
            return false;
        }
        if (use.use != USIL_OPERAND_USE_DESTINATION ||
            (operand->type != OPERAND_TYPE_TEMP &&
             operand->type != OPERAND_TYPE_INDEXABLE_TEMP) ||
            operand->register_index != reg) {
            continue;
        }
        *write_mask |=
            ((unsigned int)operand->destination_mask >> 4) & 0x0fu;
    }
    return true;
}

bool hlsl_compiler_temp_access_masks(const USILProgram *program,
    const USILInstruction *instruction, int reg, unsigned int *reads, unsigned int *writes) {
    return compiler_instruction_temp_access_masks(program, instruction, reg, reads, writes);
}

/* A compiler-model lift may stop materializing a physical temporary after
 * its logical value has been copied to a private source variable.  This
 * proof admits later register reuse only when every read is dominated by a
 * write to the same lane.  It therefore distinguishes harmless allocation
 * reuse from an actual downstream dependency on a removed assignment. */
static bool compiler_temp_value_is_dead_after(
    const USILProgram *program, int start, int reg,
    unsigned int live_mask) {
    if (!program || start < 0 || reg < 0) return false;
    live_mask &= 0x0fu;
    for (int index = start; index < program->instruction_count; index++) {
        const USILInstruction *instruction = &program->instructions[index];
        unsigned int reads = 0u;
        unsigned int writes = 0u;
        if (!compiler_instruction_temp_access_masks(
                program, instruction, reg, &reads, &writes)) {
            return false;
        }
        if ((reads & live_mask) != 0u) return false;
        live_mask &= ~writes;
        if (instruction->opcode == USIL_OP_RET) return true;
    }
    return false;
}

static bool compiler_opcode_is_control_flow(USILOpcode opcode) {
    switch (opcode) {
        case USIL_OP_IF:
        case USIL_OP_ELSE:
        case USIL_OP_ENDIF:
        case USIL_OP_LOOP:
        case USIL_OP_ENDLOOP:
        case USIL_OP_SWITCH:
        case USIL_OP_CASE:
        case USIL_OP_DEFAULT:
        case USIL_OP_ENDSWITCH:
        case USIL_OP_BREAK:
        case USIL_OP_BREAKC:
        case USIL_OP_CONTINUE:
        case USIL_OP_CONTINUEC:
        case USIL_OP_RET:
        case USIL_OP_DISCARD:
            return true;
        default:
            return false;
    }
}

static bool compiler_signed_scalar_immediate(const DXBCOperand *operand,
                                             int *out_value) {
    if (!out_value || !compiler_plain_operand(operand) ||
        operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        operand->imm_value_count != 1) {
        return false;
    }
    *out_value = (int32_t)operand->imm_values[0];
    return true;
}

static bool compiler_temp_value_is_dead_in_linear_tail(
    const USILProgram *program, int start, int reg,
    unsigned int live_mask);

static bool compiler_temp_lane_is_never_read_after(
    const USILProgram *program, int start, int reg,
    unsigned int lane_mask) {
    if (!program || start < 0 || reg < 0) return false;
    lane_mask &= 0x0fu;
    for (int index = start; index < program->instruction_count; index++) {
        unsigned int reads = 0u;
        unsigned int writes = 0u;
        if (!compiler_instruction_temp_access_masks(
                program, &program->instructions[index], reg, &reads,
                &writes) ||
            (reads & lane_mask) != 0u) {
            return false;
        }
    }
    return true;
}

static bool compiler_identifier_matches_indexed(const char *candidate,
                                                const char *prefix,
                                                int index,
                                                const char *suffix) {
    char generated[128];
    if (!candidate || !prefix || !suffix) return true;
    const int written = snprintf(generated, sizeof(generated), "%s%d%s",
                                 prefix, index, suffix);
    return written < 0 || (size_t)written >= sizeof(generated) ||
           strcmp(candidate, generated) == 0;
}

static bool compiler_identifier_matches_two_indices(
    const char *candidate, const char *prefix, int first, int second,
    const char *suffix) {
    char generated[128];
    if (!candidate || !prefix || !suffix) return true;
    const int written = snprintf(generated, sizeof(generated), "%s%d_%d%s",
                                 prefix, first, second, suffix);
    return written < 0 || (size_t)written >= sizeof(generated) ||
           strcmp(candidate, generated) == 0;
}

static bool compiler_identifier_conflicts_with_cbuffer(
    const HLSLEmitterContext *ctx, const char *candidate) {
    if (!ctx || !candidate || !ctx->cbuffer_layouts_built) return true;
    for (int buffer = 0; buffer < ctx->cbuffer_layout_count; ++buffer) {
        const HLSLCBufferLayout *layout = &ctx->cbuffer_layouts[buffer];
        if ((layout->declaration_name &&
             strcmp(candidate, layout->declaration_name) == 0) ||
            (layout->serialized_name &&
             strcmp(candidate, layout->serialized_name) == 0) ||
            compiler_identifier_matches_indexed(candidate, "cb", layout->reg,
                                                "") ||
            compiler_identifier_matches_indexed(candidate, "cb", layout->reg,
                                                "_rows") ||
            compiler_identifier_matches_indexed(candidate, "cb", layout->reg,
                                                "_data") ||
            compiler_identifier_matches_indexed(
                candidate, "dxbc_reflection_tail_cb", layout->reg, "") ||
            compiler_identifier_matches_indexed(candidate, "get_cb",
                                                layout->reg, "")) {
            return true;
        }
        for (int variable = 0; variable < layout->variable_count;
             ++variable) {
            if (layout->variables[variable].name &&
                strcmp(candidate, layout->variables[variable].name) == 0) {
                return true;
            }
        }
        if (layout->row_struct_parameter) {
            const SerializedStructParam *structure =
                layout->row_struct_parameter;
            if (structure->name && strcmp(candidate, structure->name) == 0)
                return true;
            for (int member = 0; member < structure->member_count; ++member) {
                if (structure->members && structure->members[member].name &&
                    strcmp(candidate, structure->members[member].name) == 0) {
                    return true;
                }
            }
        }
    }
    for (size_t builtin = 0; builtin < g_builtins_count; ++builtin) {
        if ((g_builtins[builtin].cb_name &&
             strcmp(candidate, g_builtins[builtin].cb_name) == 0) ||
            (g_builtins[builtin].var_name &&
             strcmp(candidate, g_builtins[builtin].var_name) == 0)) {
            return true;
        }
    }
    return false;
}

static bool compiler_identifier_conflicts_with_resources(
    const HLSLEmitterContext *ctx, const char *candidate) {
    if (!ctx || !ctx->program || !candidate) return true;
    const USILProgram *program = ctx->program;
    for (int texture = 0; texture < program->texture_count; ++texture) {
        const USILTexture *declaration = &program->textures[texture];
        const SerializedResourceType kind =
            strcmp(declaration->dimension, "structured") == 0 ||
                    strcmp(declaration->dimension, "raw") == 0
                ? SERIALIZED_RESOURCE_BUFFER
                : SERIALIZED_RESOURCE_TEXTURE;
        const char *name = NULL;
        if (!resolve_srv_name_ctx(ctx, declaration->reg_idx, kind, &name))
            return true;
        if ((name && strcmp(candidate, name) == 0) ||
            (!name && compiler_identifier_matches_indexed(
                          candidate, "t", declaration->reg_idx, "")) ||
            (strcmp(declaration->dimension, "structured") == 0 &&
             compiler_identifier_matches_indexed(
                 candidate, "dxbc_struct_t", declaration->reg_idx, ""))) {
            return true;
        }
    }
    for (int sampler = 0; sampler < program->sampler_count; ++sampler) {
        const int reg = program->samplers[sampler].reg_idx;
        if (reg < 0 || reg >= HLSL_SM5_SAMPLER_REGISTER_COUNT ||
            !ctx->sampler_names[reg] || !ctx->sampler_names[reg][0]) {
            return true;
        }
        const char *name = ctx->sampler_names[reg];
        if (strcmp(candidate, name) == 0) return true;
        bool uses_regular = false;
        bool uses_comparison = false;
        get_sampler_usage(program, reg, &uses_regular, &uses_comparison);
        if (uses_regular && uses_comparison) {
            const size_t name_length = strlen(name);
            static const char suffix[] = "_cmp";
            const size_t candidate_length = strlen(candidate);
            if (name_length <= SIZE_MAX - sizeof(suffix) &&
                candidate_length == name_length + sizeof(suffix) - 1u &&
                memcmp(candidate, name, name_length) == 0 &&
                memcmp(candidate + name_length, suffix, sizeof(suffix)) == 0) {
                return true;
            }
        }
    }
    for (int uav = 0; uav < program->uav_count; ++uav) {
        const USILUav *declaration = &program->uavs[uav];
        const char *name = resolve_uav_name(ctx->params,
                                            declaration->reg_idx);
        if ((name && strcmp(candidate, name) == 0) ||
            (!name && compiler_identifier_matches_indexed(
                          candidate, "u", declaration->reg_idx, "")) ||
            (strcmp(declaration->dimension, "structured") == 0 &&
             compiler_identifier_matches_indexed(
                 candidate, "dxbc_struct_u", declaration->reg_idx, ""))) {
            return true;
        }
    }
    return false;
}

static bool compiler_identifier_conflicts_with_generated_locals(
    const HLSLEmitterContext *ctx, const char *candidate) {
    static const char *const fixed[] = {
        "input", "output", "oDepth", "u_xlat_temp_x", "u_xlat_temp_y",
        "u_xlat_temp_z", "u_xlat_temp_w", "atomic_temp", "w", "h",
        "d", "elements", "levels", "samples", "unk0_arr",
        "dxbc_static_uv_condition", "dxbc_surface_world_position",
        "dxbc_surface_world_normal", "dxbc_surface_world_tangent",
        "dxbc_surface_tangent_sign", "dxbc_surface_world_binormal",
        "dxbc_face_index", "dxbc_transform_u", "dxbc_transform_v",
        "dxbc_face_normal", "dxbc_face_uv", "dxbc_global_wind_original",
        "dxbc_global_wind_length", "dxbc_global_wind_position",
        "dxbc_ray_direction", "dxbc_center", "dxbc_position", "dxbc_i",
        "dxbc_j", "dxbc_stream", "dxbc_instance_id",
        "dxbc_ray_box_intersection", "dxbc_unpack_normal"};
    if (!ctx || !ctx->program || !candidate) return true;
    for (size_t index = 0; index < sizeof(fixed) / sizeof(fixed[0]); ++index) {
        if (strcmp(candidate, fixed[index]) == 0) return true;
    }
    if (ctx->readable_screen_pos_helper &&
        strcmp(candidate, ctx->readable_screen_pos_helper) == 0) {
        return true;
    }
    for (int reg = 0; reg < ctx->program->temp_count; ++reg) {
        if (compiler_identifier_matches_indexed(candidate, "r", reg, ""))
            return true;
        const int max_generation = hlsl_register_max_generation(
            (HLSLEmitterContext *)ctx, reg);
        for (int generation = 0; generation <= max_generation; ++generation) {
            if (compiler_identifier_matches_two_indices(
                    candidate, "r", reg, generation, "")) {
                return true;
            }
        }
        if (reg < ctx->temp_state_count) {
            if (ctx->has_decomposition && ctx->has_decomposition[reg] &&
                (strcmp(candidate, ctx->decompositions[reg].IntVarName) == 0 ||
                 strcmp(candidate,
                        ctx->decompositions[reg].Float2VarName) == 0)) {
                return true;
            }
            for (int lane = 0; lane < 4; ++lane) {
                if ((ctx->has_ftoi_temp[reg][lane] &&
                     strcmp(candidate, ctx->ftoi_temps[reg][lane]) == 0) ||
                    (ctx->has_int_temp[reg][lane] &&
                     strcmp(candidate, ctx->int_temps[reg][lane]) == 0) ||
                    (ctx->has_write_redirect[reg][lane] &&
                     strcmp(candidate, ctx->write_redirects[reg][lane]) ==
                         0) ||
                    (ctx->has_deferred_float[reg][lane] &&
                     strcmp(candidate, ctx->deferred_floats[reg][lane]) ==
                         0)) {
                    return true;
                }
            }
        }
    }
    for (int input = 0; input < HLSL_SM5_IO_REGISTER_COUNT; ++input) {
        if (compiler_identifier_matches_indexed(candidate, "v", input, "") ||
            compiler_identifier_matches_indexed(candidate, "o", input, ""))
            return true;
        if (hlsl_output_word_mask(ctx, (uint32_t)input) &&
            compiler_identifier_matches_indexed(candidate, "o", input, "_words")) {
            return true;
        }
    }
    for (int indexable = 0; indexable < ctx->program->indexable_temp_count;
         ++indexable) {
        if (compiler_identifier_matches_indexed(
                candidate, "x",
                ctx->program->indexable_temps[indexable].reg_idx, "")) {
            return true;
        }
    }
    for (int instruction = 0;
         instruction < ctx->program->instruction_count; ++instruction) {
        static const char *const indexed_prefixes[] = {
            "dxbc_saved_mul", "dxbc_compiler_world_",
            "dxbc_compiler_projection_pack_", "dxbc_compiler_clip_",
            "dxbc_compiler_screen_", "dxbc_row_index_i",
            "dxbc_sample_position", "dxbc_intersection", "color"};
        for (size_t prefix = 0;
             prefix < sizeof(indexed_prefixes) / sizeof(indexed_prefixes[0]);
             ++prefix) {
            if (compiler_identifier_matches_indexed(
                    candidate, indexed_prefixes[prefix], instruction, "")) {
                return true;
            }
        }
        static const char *const frame_suffixes[] = {
            "_normal", "_tangent", "_sign", "_binormal"};
        for (size_t suffix = 0;
             suffix < sizeof(frame_suffixes) / sizeof(frame_suffixes[0]);
             ++suffix) {
            if (compiler_identifier_matches_indexed(
                    candidate, "dxbc_compiler_frame_", instruction,
                    frame_suffixes[suffix])) {
                return true;
            }
        }
        for (int lane = 0; lane < 4; ++lane) {
            char truth[64];
            const int written = snprintf(truth, sizeof(truth),
                                         "dxbc_truth_%d_%c", instruction,
                                         "xyzw"[lane]);
            if (written < 0 || (size_t)written >= sizeof(truth) ||
                strcmp(candidate, truth) == 0) {
                return true;
            }
        }
    }
    if (ctx->compiler_model.screen_projections) {
        for (int index = 0; index < ctx->program->instruction_count; ++index) {
            const HLSLCompilerScreenProjection *position =
                &ctx->compiler_model.screen_projections[index];
            if (position->valid && strcmp(candidate, position->local_name) == 0) {
                return true;
            }
        }
    }
    for (int loop = 0; loop < ctx->program->instruction_count; ++loop) {
        const char *reserved = ctx->loop_info[loop].typed_bound_alias;
        if (reserved[0] && strcmp(candidate, reserved) == 0) return true;
    }
    return false;
}

bool hlsl_local_identifier_conflicts(const HLSLEmitterContext *ctx, const char *candidate) {
    static const char *const hlsl_keywords[] = {
        "asm", "bool", "break", "buffer", "cbuffer", "case", "catch",
        "class", "const", "continue", "default", "discard", "do",
        "double", "else", "false", "float", "for", "half", "if", "in",
        "inline", "inout", "int", "interface", "matrix", "namespace",
        "out", "return", "sampler", "static", "struct", "switch", "true",
        "typedef", "uint", "uniform", "vector", "void", "volatile", "while"};
    if (!ctx || !candidate || !candidate[0]) return true;
    for (size_t keyword = 0;
         keyword < sizeof(hlsl_keywords) / sizeof(hlsl_keywords[0]);
         ++keyword) {
        if (strcmp(candidate, hlsl_keywords[keyword]) == 0) return true;
    }
    for (size_t identifier = 0;
         identifier < ctx->reserved_preprocessor_identifier_count;
         ++identifier) {
        if (strcmp(candidate,
                   ctx->reserved_preprocessor_identifiers[identifier]) == 0) {
            return true;
        }
    }
    if (ctx->matrix_index_captures) {
        for (int index = 0; index < ctx->program->instruction_count; ++index) {
            const HLSLMatrixIndexCapture *capture = &ctx->matrix_index_captures[index];
            if (capture->source && strcmp(candidate, capture->name) == 0) {
                return true;
            }
        }
    }
    return compiler_identifier_conflicts_with_cbuffer(ctx, candidate) ||
           compiler_identifier_conflicts_with_resources(ctx, candidate) ||
           compiler_identifier_conflicts_with_generated_locals(ctx,
                                                               candidate);
}

static bool compiler_allocate_typed_loop_alias(
    const HLSLEmitterContext *ctx, int ftoi_idx, char *alias,
    size_t alias_size) {
    if (!ctx || ftoi_idx < 0 || !alias || alias_size == 0) return false;
    alias[0] = '\0';
    enum { HLSL_TYPED_LOOP_ALIAS_ATTEMPTS = 1024 };
    for (unsigned int attempt = 0;
         attempt < HLSL_TYPED_LOOP_ALIAS_ATTEMPTS; ++attempt) {
        const int written =
            attempt == 0
                ? snprintf(alias, alias_size, "dxbc_loop_bound_%d", ftoi_idx)
                : snprintf(alias, alias_size,
                           "dxbc_loop_bound_%d_dxbc_%u", ftoi_idx, attempt);
        if (written < 0 || (size_t)written >= alias_size) {
            alias[0] = '\0';
            return false;
        }
        if (!hlsl_local_identifier_conflicts(ctx, alias))
            return true;
    }
    alias[0] = '\0';
    return false;
}

static void compiler_reject_typed_loop_owner(HLSLEmitterContext *ctx,
                                             int loop_idx) {
    if (!ctx || !ctx->program || !ctx->loop_info ||
        !ctx->typed_loop_bound_instructions || loop_idx < 0 ||
        loop_idx >= ctx->program->instruction_count) {
        return;
    }
    LoopOptimizationInfo *info = &ctx->loop_info[loop_idx];
    const int claimed[4] = {
        info->typed_bound_ftoi_idx, info->typed_bound_imax_idx,
        info->typed_bound_imin_idx, info->typed_bound_itof_idx};
    for (size_t phase = 0; phase < 4; ++phase) {
        const int instruction = claimed[phase];
        if (instruction < 0 ||
            instruction >= ctx->program->instruction_count) {
            continue;
        }
        HLSLTypedLoopBoundInstruction *association =
            &ctx->typed_loop_bound_instructions[instruction];
        if (association->loop_instruction == loop_idx) {
            association->loop_instruction = -2;
            association->phase = HLSL_TYPED_LOOP_BOUND_NONE;
        }
    }
    info->typed_bound_ftoi_idx = -1;
    info->typed_bound_imax_idx = -1;
    info->typed_bound_imin_idx = -1;
    info->typed_bound_itof_idx = -1;
    info->typed_bound_alias[0] = '\0';
}

static bool compiler_register_typed_loop_bound(
    HLSLEmitterContext *ctx, int loop_idx, int ftoi_idx, int imax_idx,
    int imin_idx, int itof_idx, const char *alias) {
    if (!ctx || !ctx->program || !ctx->loop_info ||
        !ctx->typed_loop_bound_instructions || !alias || !alias[0] ||
        loop_idx < 0 || loop_idx >= ctx->program->instruction_count) {
        return false;
    }
    const int claimed[4] = {ftoi_idx, imax_idx, imin_idx, itof_idx};
    const HLSLTypedLoopBoundPhase phases[4] = {
        HLSL_TYPED_LOOP_BOUND_FTOI, HLSL_TYPED_LOOP_BOUND_IMAX,
        HLSL_TYPED_LOOP_BOUND_IMIN, HLSL_TYPED_LOOP_BOUND_ITOF};
    bool conflict = false;
    for (size_t phase = 0; phase < 4; ++phase) {
        if (claimed[phase] < 0 ||
            claimed[phase] >= ctx->program->instruction_count) {
            return false;
        }
        for (size_t previous = 0; previous < phase; ++previous) {
            if (claimed[phase] == claimed[previous]) return false;
        }
        if (ctx->typed_loop_bound_instructions[claimed[phase]]
                .loop_instruction != -1) {
            conflict = true;
        }
    }
    if (conflict) {
        for (size_t phase = 0; phase < 4; ++phase) {
            HLSLTypedLoopBoundInstruction *association =
                &ctx->typed_loop_bound_instructions[claimed[phase]];
            if (association->loop_instruction >= 0) {
                compiler_reject_typed_loop_owner(
                    ctx, association->loop_instruction);
            }
            association->loop_instruction = -2;
            association->phase = HLSL_TYPED_LOOP_BOUND_NONE;
        }
        return false;
    }

    LoopOptimizationInfo *info = &ctx->loop_info[loop_idx];
    const size_t alias_length = strlen(alias);
    if (alias_length >= sizeof(info->typed_bound_alias)) return false;
    memcpy(info->typed_bound_alias, alias, alias_length + 1u);
    info->typed_bound_ftoi_idx = ftoi_idx;
    info->typed_bound_imax_idx = imax_idx;
    info->typed_bound_imin_idx = imin_idx;
    info->typed_bound_itof_idx = itof_idx;
    for (size_t phase = 0; phase < 4; ++phase) {
        ctx->typed_loop_bound_instructions[claimed[phase]] =
            (HLSLTypedLoopBoundInstruction){loop_idx, phases[phase]};
    }
    return true;
}

/* FXC's loop simulator can lose the integer range when an exact DXBC scalar
 * is carried through float-backed temporary bits.  For the resulting source
 * spelling it then diagnoses a zero-iteration loop and may remove the loop
 * before HLSLcc sees it.  Admit a typed compiler inverse only for the complete
 * physical form observed in Unity's post-processing shaders:
 *
 *   ftoi bound, value
 *   imax bound, bound, positive-lower
 *   imin bound, bound, upper>=lower
 *   itof denominator, bound
 *   ... straight-line code that does not rewrite bound ...
 *   loop; ige predicate, counter, bound; breakc_nz predicate
 *   itof predicate, counter
 *
 * The first body instruction proves the comparison result is unconditionally
 * overwritten before a read, and the post-loop liveness proofs reject any
 * observable exit value.  Keeping the typed alias live through the loop
 * condition is therefore an exact source inverse, while every near-match
 * retains the assignment-preserving generic loop emission. */
static void detect_typed_integer_loop_bounds(HLSLEmitterContext *ctx) {
    const USILProgram *program = ctx ? ctx->program : NULL;
    if (!program || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        ctx->use_uint_temps || !ctx->loop_info) {
        return;
    }

    for (int loop_idx = 0; loop_idx < program->instruction_count;
         loop_idx++) {
        LoopOptimizationInfo *info = &ctx->loop_info[loop_idx];
        if (!info->is_optimized || info->comparison_inst_idx != loop_idx + 1 ||
            info->breakc_inst_idx != loop_idx + 2 ||
            loop_idx + 3 >= program->instruction_count) {
            continue;
        }

        const USILInstruction *comparison =
            &program->instructions[info->comparison_inst_idx];
        const USILInstruction *breakc =
            &program->instructions[info->breakc_inst_idx];
        const USILInstruction *first_body =
            &program->instructions[loop_idx + 3];
        if (!compiler_instruction_shape(comparison, USIL_OP_IGE, 3) ||
            !compiler_instruction_shape(breakc, USIL_OP_BREAKC, 1) ||
            breakc->condition_test != DXBC_INSTRUCTION_TEST_NONZERO ||
            !compiler_instruction_shape(first_body, USIL_OP_ITOF, 2)) {
            continue;
        }

        const DXBCOperand *predicate = &comparison->operands[0];
        if (!compiler_plain_operand(predicate) ||
            predicate->type != OPERAND_TYPE_TEMP) {
            continue;
        }
        int predicate_lane = -1;
        for (int lane = 0; lane < 4; lane++) {
            if (predicate->destination_mask == (16 << lane)) {
                predicate_lane = lane;
                break;
            }
        }
        if (predicate_lane < 0 ||
            !compiler_scalar_source(&breakc->operands[0],
                                    OPERAND_TYPE_TEMP,
                                    predicate->register_index,
                                    predicate_lane) ||
            !compiler_destination(&first_body->operands[0],
                                  OPERAND_TYPE_TEMP,
                                  predicate->register_index,
                                  16 << predicate_lane)) {
            continue;
        }

        const int endloop_idx =
            ctx->cfg.instruction_flow ? ctx->cfg.instruction_flow[loop_idx].end : -1;
        const unsigned int predicate_mask = 1u << predicate_lane;
        if (endloop_idx < 0 ||
            (!compiler_temp_lane_is_never_read_after(
                 program, endloop_idx + 1, predicate->register_index,
                 predicate_mask) &&
             !compiler_temp_value_is_dead_in_linear_tail(
                 program, endloop_idx + 1, predicate->register_index,
                 predicate_mask))) {
            continue;
        }

        const DXBCOperand *counter = &comparison->operands[1];
        const DXBCOperand *bound = &comparison->operands[2];
        if (!compiler_plain_operand(counter) ||
            counter->type != OPERAND_TYPE_TEMP ||
            !is_replicate_swizzle(counter) ||
            !compiler_plain_operand(bound) ||
            bound->type != OPERAND_TYPE_TEMP ||
            !is_replicate_swizzle(bound)) {
            continue;
        }
        const int counter_lane = usil_operand_source_component(counter, 0);
        const int bound_lane = usil_operand_source_component(bound, 0);
        const int counter_reg = counter->register_index;
        const int bound_reg = bound->register_index;
        if (counter_lane < 0 || counter_lane > 3 || bound_lane < 0 ||
            bound_lane > 3 || counter_reg < 0 || bound_reg < 0 ||
            (predicate->register_index == counter_reg &&
             predicate_lane == counter_lane) ||
            (predicate->register_index == bound_reg &&
             predicate_lane == bound_lane) ||
            !compiler_scalar_source(&first_body->operands[1],
                                    OPERAND_TYPE_TEMP, counter_reg,
                                    counter_lane)) {
            continue;
        }

        int imin_idx = -1;
        bool bound_access_valid = true;
        for (int index = loop_idx - 1; index >= 0; index--) {
            const USILInstruction *instruction =
                &program->instructions[index];
            if (compiler_opcode_is_control_flow(instruction->opcode)) break;
            unsigned int reads = 0u;
            unsigned int writes = 0u;
            if (!compiler_instruction_temp_access_masks(
                    program, instruction, bound_reg, &reads, &writes)) {
                bound_access_valid = false;
                break;
            }
            if ((writes & (1u << bound_lane)) != 0u) {
                imin_idx = index;
                break;
            }
        }
        if (!bound_access_valid || imin_idx < 2 || imin_idx + 1 >= loop_idx)
            continue;
        const int ftoi_idx = imin_idx - 2;
        const int imax_idx = imin_idx - 1;
        const int itof_idx = imin_idx + 1;
        const USILInstruction *ftoi = &program->instructions[ftoi_idx];
        const USILInstruction *imax = &program->instructions[imax_idx];
        const USILInstruction *imin = &program->instructions[imin_idx];
        const USILInstruction *itof = &program->instructions[itof_idx];
        const int bound_mask = 16 << bound_lane;
        if (!compiler_instruction_shape(ftoi, USIL_OP_FTOI, 2) ||
            !compiler_instruction_shape(imax, USIL_OP_IMAX, 3) ||
            !compiler_instruction_shape(imin, USIL_OP_IMIN, 3) ||
            !compiler_instruction_shape(itof, USIL_OP_ITOF, 2) ||
            !compiler_destination(&ftoi->operands[0], OPERAND_TYPE_TEMP,
                                  bound_reg, bound_mask) ||
            !compiler_scalar_source(&ftoi->operands[1], OPERAND_TYPE_TEMP,
                                    bound_reg, bound_lane) ||
            !compiler_destination(&imax->operands[0], OPERAND_TYPE_TEMP,
                                  bound_reg, bound_mask) ||
            !compiler_scalar_source(&imax->operands[1], OPERAND_TYPE_TEMP,
                                    bound_reg, bound_lane) ||
            !compiler_destination(&imin->operands[0], OPERAND_TYPE_TEMP,
                                  bound_reg, bound_mask) ||
            !compiler_scalar_source(&imin->operands[1], OPERAND_TYPE_TEMP,
                                    bound_reg, bound_lane) ||
            !compiler_scalar_source(&itof->operands[1], OPERAND_TYPE_TEMP,
                                    bound_reg, bound_lane)) {
            continue;
        }

        int lower = 0;
        int upper = 0;
        if (!compiler_signed_scalar_immediate(&imax->operands[2], &lower) ||
            !compiler_signed_scalar_immediate(&imin->operands[2], &upper) ||
            lower <= 0 || upper < lower) {
            continue;
        }

        if (bound_reg >= ctx->temp_state_count ||
            is_register_decomposed(ctx, bound_reg) ||
            ctx->has_ftoi_temp[bound_reg][bound_lane] ||
            ctx->has_int_temp[bound_reg][bound_lane] ||
            ctx->has_deferred_float[bound_reg][bound_lane] ||
            ctx->has_write_redirect[bound_reg][bound_lane] ||
            hlsl_operand_backing_storage(ctx, &ftoi->operands[0],
                                         bound_mask, true) !=
                HLSL_BACKING_STORAGE_FLOAT) {
            continue;
        }

        bool straight_line = true;
        for (int index = ftoi_idx; index < loop_idx; index++) {
            const USILInstruction *instruction =
                &program->instructions[index];
            if (compiler_opcode_is_control_flow(instruction->opcode)) {
                straight_line = false;
                break;
            }
            unsigned int reads = 0u;
            unsigned int writes = 0u;
            if (!compiler_instruction_temp_access_masks(
                    program, instruction, bound_reg, &reads, &writes)) {
                straight_line = false;
                break;
            }
            if (index > imin_idx &&
                (writes & (1u << bound_lane)) != 0u) {
                straight_line = false;
                break;
            }
        }
        for (int index = loop_idx + 3;
             straight_line && index < endloop_idx; index++) {
            unsigned int reads = 0u;
            unsigned int writes = 0u;
            if (!compiler_instruction_temp_access_masks(
                    program, &program->instructions[index], bound_reg,
                    &reads, &writes) ||
                (writes & (1u << bound_lane)) != 0u) {
                straight_line = false;
            }
        }
        if (!straight_line) continue;

        char alias[HLSL_TYPED_LOOP_BOUND_ALIAS_SIZE];
        if (!compiler_allocate_typed_loop_alias(ctx, ftoi_idx, alias,
                                                sizeof(alias))) {
            continue;
        }
        (void)compiler_register_typed_loop_bound(
            ctx, loop_idx, ftoi_idx, imax_idx, imin_idx, itof_idx, alias);
    }
}

const LoopOptimizationInfo *hlsl_typed_loop_bound_for_instruction(
    const HLSLEmitterContext *ctx, int instruction,
    HLSLTypedLoopBoundPhase *out_phase) {
    if (out_phase) *out_phase = HLSL_TYPED_LOOP_BOUND_NONE;
    if (!ctx || !ctx->program || !ctx->loop_info ||
        !ctx->typed_loop_bound_instructions || instruction < 0 ||
        instruction >= ctx->program->instruction_count) {
        return NULL;
    }
    const HLSLTypedLoopBoundInstruction *association =
        &ctx->typed_loop_bound_instructions[instruction];
    if (association->loop_instruction < 0 ||
        association->loop_instruction >= ctx->program->instruction_count ||
        association->phase < HLSL_TYPED_LOOP_BOUND_FTOI ||
        association->phase > HLSL_TYPED_LOOP_BOUND_ITOF) {
        return NULL;
    }
    const LoopOptimizationInfo *info =
        &ctx->loop_info[association->loop_instruction];
    const int expected_instruction =
        association->phase == HLSL_TYPED_LOOP_BOUND_FTOI
            ? info->typed_bound_ftoi_idx
            : association->phase == HLSL_TYPED_LOOP_BOUND_IMAX
                  ? info->typed_bound_imax_idx
                  : association->phase == HLSL_TYPED_LOOP_BOUND_IMIN
                        ? info->typed_bound_imin_idx
                        : info->typed_bound_itof_idx;
    if (!info->typed_bound_alias[0] || expected_instruction != instruction)
        return NULL;
    if (out_phase) *out_phase = association->phase;
    return info;
}

/* This is a deliberately stricter liveness proof than the general helper
 * above.  A split source expression is allowed to span only one straight-line
 * region: all lanes of the physical temporary must be overwritten, or the
 * program must return, before a branch boundary can make a linear scan
 * ambiguous. */
static bool compiler_temp_value_is_dead_in_linear_tail(
    const USILProgram *program, int start, int reg,
    unsigned int live_mask) {
    if (!program || start < 0 || reg < 0) return false;
    live_mask &= 0x0fu;
    for (int index = start; index < program->instruction_count; index++) {
        const USILInstruction *instruction = &program->instructions[index];
        if (instruction->opcode == USIL_OP_RET) return true;
        if (compiler_opcode_is_control_flow(instruction->opcode)) return false;
        unsigned int reads = 0u;
        unsigned int writes = 0u;
        if (!compiler_instruction_temp_access_masks(
                program, instruction, reg, &reads, &writes)) {
            return false;
        }
        if ((reads & live_mask) != 0u) return false;
        live_mask &= ~writes;
        if (live_mask == 0u) return true;
    }
    return false;
}

/* Follow the validated CFG instead of assuming lexical writes dominate reads.
 * Each block receives at most four previously unseen lane bits. The initial
 * partial block is separate, so a backedge still visits that block's prefix. */
bool hlsl_compiler_temp_lanes_dead_in_cfg(
    const HLSLEmitterContext *ctx, int start, int reg, unsigned int lanes) {
    if (!ctx || !ctx->program || !ctx->program->instructions || reg < 0 ||
        reg >= ctx->program->temp_count || start < 0 || start >= ctx->program->instruction_count ||
        (lanes & ~0x0fu) || ctx->program->instruction_count > ctx->program->instruction_alloc ||
        ctx->program->indexable_temp_count != 0) {
        return false;
    }
    const HLSLControlFlowGraph *cfg = &ctx->cfg;
    if (!cfg->blocks || !cfg->instruction_block || !cfg->instruction_flow || cfg->block_count < 1 ||
        cfg->block_count > ctx->program->instruction_count ||
        cfg->instruction_count != ctx->program->instruction_count) {
        return false;
    }
    if (!lanes) {
        return true;
    }
    const int first_block = cfg->instruction_block[start];
    if (first_block < 0 || first_block >= cfg->block_count) {
        return false;
    }
    typedef struct {
        int block;
        int first;
        unsigned int lanes;
    } PendingLanes;
    const size_t blocks = (size_t)cfg->block_count;
    if (blocks > (SIZE_MAX / sizeof(PendingLanes) - 1u) / 4u) {
        return false;
    }
    const size_t capacity = blocks * 4u + 1u;
    PendingLanes *pending = malloc(capacity * sizeof(*pending));
    unsigned char *seen = calloc(blocks, sizeof(*seen));
    if (!pending || !seen) {
        free(pending);
        free(seen);
        return false;
    }
    size_t head = 0;
    size_t count = 1;
    pending[0] = (PendingLanes){first_block, start, lanes};
    bool dead = false;
    while (head < count) {
        const PendingLanes state = pending[head++];
        const HLSLBasicBlock *block = &cfg->blocks[state.block];
        if (block->first_instruction < 0 || state.first < block->first_instruction ||
            state.first > block->last_instruction ||
            block->last_instruction >= ctx->program->instruction_count ||
            block->successor_count < 0 || block->successor_count > cfg->block_count ||
            (block->successor_count && !block->successors)) {
            goto cleanup;
        }
        /* SWITCH markers retain the legacy single-path recognizer flag, but
         * the shared CFG includes every dispatch and fallthrough edge. This
         * all-path query can use those validated edges without guessing a case. */
        const USILOpcode last = ctx->program->instructions[block->last_instruction].opcode;
        const bool switch_boundary = last == USIL_OP_SWITCH || last == USIL_OP_CASE ||
                                     last == USIL_OP_DEFAULT || last == USIL_OP_ENDSWITCH;
        if (block->has_ambiguous_flow && !switch_boundary) {
            goto cleanup;
        }
        unsigned int live = state.lanes;
        for (int index = state.first; live && index <= block->last_instruction; ++index) {
            unsigned int reads = 0;
            unsigned int writes = 0;
            if (cfg->instruction_block[index] != state.block ||
                !compiler_instruction_temp_access_masks(
                    ctx->program, &ctx->program->instructions[index], reg, &reads, &writes) ||
                (reads & live)) {
                goto cleanup;
            }
            live &= ~writes;
        }
        for (int edge = 0; live && edge < block->successor_count; ++edge) {
            const int next = block->successors[edge];
            if (next < 0 || next >= cfg->block_count) {
                goto cleanup;
            }
            const unsigned int fresh = live & ~seen[next];
            if (!fresh) {
                continue;
            }
            if (count >= capacity) {
                goto cleanup;
            }
            seen[next] |= (unsigned char)fresh;
            pending[count++] = (PendingLanes){next, cfg->blocks[next].first_instruction, fresh};
        }
    }
    dead = true;
cleanup:
    free(pending);
    free(seen);
    return dead;
}

static bool compiler_split_object_chain_matches(
    const USILInstruction *instruction, int destination_reg,
    int input_reg, int matrix_buffer, int first_row,
    bool homogeneous_input) {
    static const int identity3[3] = {0, 1, 2};
    static const int identity4[4] = {0, 1, 2, 3};
    if (!instruction || destination_reg < 0 || input_reg < 0 ||
        matrix_buffer < 0 || first_row < 0 ||
        !compiler_instruction_shape(&instruction[0], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[1], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&instruction[2], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&instruction[3],
                                    homogeneous_input ? USIL_OP_MAD
                                                      : USIL_OP_ADD,
                                    homogeneous_input ? 4 : 3)) {
        return false;
    }
    const int mask = homogeneous_input ? HLSL_XYZ_MASK : HLSL_XYZW_MASK;
    for (int item = 0; item < 4; item++) {
        if (!compiler_destination(&instruction[item].operands[0],
                                  OPERAND_TYPE_TEMP, destination_reg,
                                  mask)) {
            return false;
        }
    }
    bool row1_matches = homogeneous_input
                            ? compiler_static_cbuffer_row(
                                  &instruction[0].operands[2], matrix_buffer,
                                  first_row + 1, identity3)
                            : compiler_static_cbuffer_row4(
                                  &instruction[0].operands[2], matrix_buffer,
                                  first_row + 1, identity4);
    bool row0_matches = homogeneous_input
                            ? compiler_static_cbuffer_row(
                                  &instruction[1].operands[1], matrix_buffer,
                                  first_row, identity3)
                            : compiler_static_cbuffer_row4(
                                  &instruction[1].operands[1], matrix_buffer,
                                  first_row, identity4);
    bool accumulator1_matches = homogeneous_input
                                    ? compiler_vector_source(
                                          &instruction[1].operands[3],
                                          OPERAND_TYPE_TEMP,
                                          destination_reg, identity3)
                                    : compiler_vector4_source(
                                          &instruction[1].operands[3],
                                          OPERAND_TYPE_TEMP,
                                          destination_reg, identity4);
    bool row2_matches = homogeneous_input
                            ? compiler_static_cbuffer_row(
                                  &instruction[2].operands[1], matrix_buffer,
                                  first_row + 2, identity3)
                            : compiler_static_cbuffer_row4(
                                  &instruction[2].operands[1], matrix_buffer,
                                  first_row + 2, identity4);
    bool accumulator2_matches = homogeneous_input
                                    ? compiler_vector_source(
                                          &instruction[2].operands[3],
                                          OPERAND_TYPE_TEMP,
                                          destination_reg, identity3)
                                    : compiler_vector4_source(
                                          &instruction[2].operands[3],
                                          OPERAND_TYPE_TEMP,
                                          destination_reg, identity4);
    if (!compiler_scalar_source(&instruction[0].operands[1],
                                OPERAND_TYPE_INPUT, input_reg, 1) ||
        !row1_matches || !row0_matches ||
        !compiler_scalar_source(&instruction[1].operands[2],
                                OPERAND_TYPE_INPUT, input_reg, 0) ||
        !accumulator1_matches || !row2_matches ||
        !compiler_scalar_source(&instruction[2].operands[2],
                                OPERAND_TYPE_INPUT, input_reg, 2) ||
        !accumulator2_matches) {
        return false;
    }
    if (homogeneous_input) {
        return compiler_static_cbuffer_row(
                   &instruction[3].operands[1], matrix_buffer,
                   first_row + 3, identity3) &&
               compiler_scalar_source(&instruction[3].operands[2],
                                      OPERAND_TYPE_INPUT, input_reg, 3) &&
               compiler_vector_source(&instruction[3].operands[3],
                                      OPERAND_TYPE_TEMP, destination_reg,
                                      identity3);
    }
    return compiler_vector4_source(&instruction[3].operands[1],
                                   OPERAND_TYPE_TEMP, destination_reg,
                                   identity4) &&
           compiler_static_cbuffer_row4(
               &instruction[3].operands[2], matrix_buffer,
               first_row + 3, identity4);
}

/* Shared physical graph for a homogeneous-position transform followed by a
 * second matrix transform. Source type/orientation authority is separate. */
bool hlsl_compiler_matrix_vector_chain_matches(
    const USILProgram *program, int clip_start,
    HLSLMatrixVectorChain *out_chain) {
    static const int identity4[4] = {0, 1, 2, 3};
    if (!program || !program->instructions || !out_chain || clip_start < 0 ||
        program->instruction_count < 8 ||
        clip_start > program->instruction_count - 8) {
        return false;
    }
    const USILInstruction *clip = program->instructions + clip_start;
    for (int item = 0; item < 8; ++item) {
        if (clip[item].operand_count < 1 || clip[item].operand_count > DXBC_MAX_OPERANDS) return false;
        for (int operand = 0; operand < clip[item].operand_count; ++operand) {
            const DXBCOperand *value = &clip[item].operands[operand];
            if (value->extended_token_count || value->register_index < 0 ||
                !value->index_has_immediate[0] || value->index_value_exceeds_int[0] ||
                value->index_values[0] != (uint32_t)value->register_index)
                return false;
            if (value->type == OPERAND_TYPE_CONSTANT_BUFFER) {
                if (value->register_index_dim != 2 || value->rel_offset0 < 0 ||
                    !value->index_has_immediate[1] || value->index_value_exceeds_int[1] ||
                    value->index_values[1] != (uint32_t)value->rel_offset0)
                    return false;
            } else if (value->register_index_dim != 1) {
                return false;
            }
        }
    }
    const int clip_temp = clip[0].operands[0].register_index;
    const int input_reg = clip[0].operands[1].register_index;
    const int object_buffer = clip[0].operands[2].register_index;
    if (clip[0].operands[2].rel_offset0 < 1 ||
        clip[0].operands[2].rel_offset0 > INT_MAX - 2) return false;
    const int object_first_row = clip[0].operands[2].rel_offset0 - 1;
    if (clip_temp < 0 || input_reg < 0 || object_buffer < 0 ||
        object_first_row < 0 ||
        !compiler_split_object_chain_matches(
            clip, clip_temp, input_reg, object_buffer, object_first_row,
            false)) {
        return false;
    }

    const int clip_accumulator = clip[4].operands[0].register_index;
    const int clip_buffer = clip[4].operands[2].register_index;
    if (clip[4].operands[2].rel_offset0 < 1 ||
        clip[4].operands[2].rel_offset0 > INT_MAX - 2) return false;
    const int clip_first_row = clip[4].operands[2].rel_offset0 - 1;
    if (clip_accumulator < 0 || clip_accumulator == clip_temp ||
        clip_buffer < 0 || clip_first_row < 0 ||
        !compiler_instruction_shape(&clip[4], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&clip[5], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&clip[6], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&clip[7], USIL_OP_MAD, 4) ||
        !compiler_destination(&clip[4].operands[0], OPERAND_TYPE_TEMP,
                              clip_accumulator, HLSL_XYZW_MASK) ||
        !compiler_scalar_source(&clip[4].operands[1], OPERAND_TYPE_TEMP,
                                clip_temp, 1) ||
        !compiler_static_cbuffer_row4(&clip[4].operands[2], clip_buffer,
                                     clip_first_row + 1, identity4)) {
        return false;
    }
    const int clip_components[3] = {0, 2, 3};
    const int clip_rows[3] = {0, 2, 3};
    for (int item = 0; item < 3; item++) {
        const USILInstruction *mad = &clip[5 + item];
        DXBCOperandType destination_type = item == 2
                                               ? OPERAND_TYPE_OUTPUT
                                               : OPERAND_TYPE_TEMP;
        int destination_reg = item == 2
                                  ? mad->operands[0].register_index
                                  : clip_accumulator;
        if (destination_reg < 0 ||
            !compiler_destination(&mad->operands[0], destination_type,
                                  destination_reg, HLSL_XYZW_MASK) ||
            !compiler_static_cbuffer_row4(
                &mad->operands[1], clip_buffer,
                clip_first_row + clip_rows[item], identity4) ||
            !compiler_scalar_source(&mad->operands[2], OPERAND_TYPE_TEMP,
                                    clip_temp, clip_components[item]) ||
            !compiler_vector4_source(&mad->operands[3], OPERAND_TYPE_TEMP,
                                     clip_accumulator, identity4)) {
            return false;
        }
    }
    if (!compiler_temp_value_is_dead_in_linear_tail(
            program, clip_start + 8, clip_temp, 0x0fu) ||
        !compiler_temp_value_is_dead_in_linear_tail(
            program, clip_start + 8, clip_accumulator, 0x0fu)) {
        return false;
    }
    *out_chain = (HLSLMatrixVectorChain){
        .start_instruction = clip_start,
        .position_input_register = input_reg,
        .world_temporary = clip_temp,
        .clip_temporary = clip_accumulator,
        .world_matrix_buffer = object_buffer,
        .world_matrix_first_row = object_first_row,
        .clip_matrix_buffer = clip_buffer,
        .clip_matrix_first_row = clip_first_row};
    return true;
}

/* D3DCompiler CSE merges the shared prefix if clip and a later world value
 * are flattened. Keeping both matrix expressions independent reproduces this
 * split graph; every expression and intervening liveness edge is checked. */
static bool compiler_split_matrix_transform_matches(
    const USILProgram *program, int clip_start,
    HLSLCompilerSplitMatrixTransform *out_transform) {
    HLSLMatrixVectorChain chain;
    if (!out_transform ||
        !hlsl_compiler_matrix_vector_chain_matches(program, clip_start, &chain))
        return false;
    const int input_reg = chain.position_input_register;
    const int object_buffer = chain.world_matrix_buffer;
    const int object_first_row = chain.world_matrix_first_row;
    const int clip_buffer = chain.clip_matrix_buffer;
    const int clip_first_row = chain.clip_matrix_first_row;
    if (object_buffer == clip_buffer &&
        object_first_row == clip_first_row) {
        return false;
    }

    int world_start = -1;
    int search_end = program->instruction_count - 4;
    for (int candidate = clip_start + 8; candidate <= search_end;
         candidate++) {
        if (compiler_opcode_is_control_flow(
                program->instructions[candidate].opcode)) {
            break;
        }
        int world_reg =
            program->instructions[candidate].operands[0].register_index;
        if (!compiler_split_object_chain_matches(
                program->instructions + candidate, world_reg, input_reg,
                object_buffer, object_first_row, true)) {
            continue;
        }
        if (world_start >= 0) return false;
        world_start = candidate;
    }
    if (world_start < 0) return false;

    *out_transform = (HLSLCompilerSplitMatrixTransform){
        .valid = true,
        .phase = 0,
        .clip_instruction = clip_start,
        .world_instruction = world_start,
        .position_input_register = input_reg,
        .object_matrix_buffer = object_buffer,
        .object_matrix_first_row = object_first_row,
        .clip_matrix_buffer = clip_buffer,
        .clip_matrix_first_row = clip_first_row};
    return true;
}

bool hlsl_compiler_split_matrix_transform_matches(
    const USILProgram *program, int clip_instruction,
    int *out_world_instruction) {
    HLSLCompilerSplitMatrixTransform transform;
    bool matches = compiler_split_matrix_transform_matches(
        program, clip_instruction, &transform);
    if (matches && out_world_instruction)
        *out_world_instruction = transform.world_instruction;
    return matches;
}

static bool compiler_half_scalar(const DXBCOperand *operand) {
    return compiler_plain_operand(operand) &&
           operand->type == OPERAND_TYPE_IMMEDIATE32 &&
           operand->imm_value_count == 1 &&
           operand->immediate_word_count == 1 &&
           operand->immediate_words[0] == 0x3f000000u;
}

static bool compiler_projection_scalar(const DXBCOperand *operand) {
    return compiler_plain_operand(operand) &&
           operand->type == OPERAND_TYPE_CONSTANT_BUFFER &&
           operand->register_index_dim == 2 &&
           operand->index_has_immediate[0] &&
           operand->index_has_immediate[1] &&
           !operand->index_value_exceeds_int[0] &&
           !operand->index_value_exceeds_int[1] &&
           is_replicate_swizzle(operand);
}

static bool compiler_screen_sequence_combined_matches(
    const USILProgram *program, int start, int clip_reg,
    int *out_work_reg) {
    if (!program || !out_work_reg || start < 0 ||
        start + 3 >= program->instruction_count)
        return false;
    const USILInstruction *instruction = program->instructions + start;
    if (!compiler_instruction_shape(&instruction[0], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[1], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[2], USIL_OP_MOV, 2) ||
        !compiler_instruction_shape(&instruction[3], USIL_OP_ADD, 3) ||
        !compiler_destination(&instruction[0].operands[0],
                              OPERAND_TYPE_TEMP, clip_reg, 32) ||
        !compiler_scalar_source(&instruction[0].operands[1],
                                OPERAND_TYPE_TEMP, clip_reg, 1) ||
        !compiler_projection_scalar(&instruction[0].operands[2]))
        return false;

    const int work_reg = instruction[1].operands[0].register_index;
    const DXBCOperand *work_destination = &instruction[1].operands[0];
    const DXBCOperand *clip_xxwy = &instruction[1].operands[1];
    const DXBCOperand *half = &instruction[1].operands[2];
    if (work_reg < 0 || work_reg == clip_reg ||
        !compiler_destination(work_destination, OPERAND_TYPE_TEMP, work_reg,
                              16 | 64 | 128) ||
        !compiler_plain_operand(clip_xxwy) ||
        clip_xxwy->type != OPERAND_TYPE_TEMP ||
        clip_xxwy->register_index != clip_reg ||
        clip_xxwy->swizzle_mode != 1 || clip_xxwy->swizzle[0] != 0 ||
        clip_xxwy->swizzle[2] != 3 || clip_xxwy->swizzle[3] != 1 ||
        !compiler_plain_operand(half) ||
        half->type != OPERAND_TYPE_IMMEDIATE32 ||
        half->imm_value_count != 4 || half->immediate_word_count != 4 ||
        half->immediate_words[0] != 0x3f000000u ||
        half->immediate_words[1] != 0u ||
        half->immediate_words[2] != 0x3f000000u ||
        half->immediate_words[3] != 0x3f000000u)
        return false;

    const int screen_output = instruction[2].operands[0].register_index;
    const DXBCOperand *copy_source = &instruction[2].operands[1];
    if (screen_output < 0 ||
        !compiler_destination(&instruction[2].operands[0],
                              OPERAND_TYPE_OUTPUT, screen_output,
                              64 | 128) ||
        !compiler_plain_operand(copy_source) ||
        copy_source->type != OPERAND_TYPE_TEMP ||
        copy_source->register_index != clip_reg ||
        copy_source->swizzle_mode != 1 ||
        usil_operand_source_component(copy_source, 2) != 2 ||
        usil_operand_source_component(copy_source, 3) != 3 ||
        !compiler_destination(&instruction[3].operands[0],
                              OPERAND_TYPE_OUTPUT, screen_output,
                              16 | 32) ||
        !compiler_scalar_source(&instruction[3].operands[1],
                                OPERAND_TYPE_TEMP, work_reg, 2) ||
        !compiler_plain_operand(&instruction[3].operands[2]) ||
        instruction[3].operands[2].type != OPERAND_TYPE_TEMP ||
        instruction[3].operands[2].register_index != work_reg ||
        instruction[3].operands[2].swizzle_mode != 1 ||
        usil_operand_source_component(&instruction[3].operands[2], 0) != 0 ||
        usil_operand_source_component(&instruction[3].operands[2], 1) != 3)
        return false;

    *out_work_reg = work_reg;
    return true;
}

static bool compiler_screen_sequence_split_matches(
    const USILProgram *program, int start, int clip_reg,
    int *out_work_reg) {
    if (!program || !out_work_reg || start < 0 ||
        start + 4 >= program->instruction_count)
        return false;
    const USILInstruction *instruction = program->instructions + start;
    if (!compiler_instruction_shape(&instruction[0], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[1], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[2], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[3], USIL_OP_MOV, 2) ||
        !compiler_instruction_shape(&instruction[4], USIL_OP_ADD, 3))
        return false;

    const int work_reg = instruction[0].operands[0].register_index;
    if (work_reg < 0 || work_reg == clip_reg ||
        !compiler_destination(&instruction[0].operands[0],
                              OPERAND_TYPE_TEMP, work_reg, 16) ||
        !compiler_scalar_source(&instruction[0].operands[1],
                                OPERAND_TYPE_TEMP, clip_reg, 1) ||
        !compiler_projection_scalar(&instruction[0].operands[2]) ||
        !compiler_destination(&instruction[1].operands[0],
                              OPERAND_TYPE_TEMP, work_reg, 128) ||
        !compiler_scalar_source(&instruction[1].operands[1],
                                OPERAND_TYPE_TEMP, work_reg, 0) ||
        !compiler_half_scalar(&instruction[1].operands[2]) ||
        !compiler_destination(&instruction[2].operands[0],
                              OPERAND_TYPE_TEMP, work_reg, 16 | 64) ||
        !compiler_plain_operand(&instruction[2].operands[1]) ||
        instruction[2].operands[1].type != OPERAND_TYPE_TEMP ||
        instruction[2].operands[1].register_index != clip_reg ||
        instruction[2].operands[1].swizzle_mode != 1 ||
        usil_operand_source_component(&instruction[2].operands[1], 0) != 0 ||
        usil_operand_source_component(&instruction[2].operands[1], 2) != 3 ||
        !compiler_plain_operand(&instruction[2].operands[2]) ||
        instruction[2].operands[2].type != OPERAND_TYPE_IMMEDIATE32 ||
        instruction[2].operands[2].imm_value_count != 4 ||
        instruction[2].operands[2].immediate_word_count != 4 ||
        instruction[2].operands[2].immediate_words[0] != 0x3f000000u ||
        instruction[2].operands[2].immediate_words[1] != 0u ||
        instruction[2].operands[2].immediate_words[2] != 0x3f000000u ||
        instruction[2].operands[2].immediate_words[3] != 0u)
        return false;

    const int screen_output = instruction[3].operands[0].register_index;
    const DXBCOperand *copy_source = &instruction[3].operands[1];
    if (screen_output < 0 ||
        !compiler_destination(&instruction[3].operands[0],
                              OPERAND_TYPE_OUTPUT, screen_output,
                              64 | 128) ||
        !compiler_plain_operand(copy_source) ||
        copy_source->type != OPERAND_TYPE_TEMP ||
        copy_source->register_index != clip_reg ||
        copy_source->swizzle_mode != 1 ||
        usil_operand_source_component(copy_source, 2) != 2 ||
        usil_operand_source_component(copy_source, 3) != 3 ||
        !compiler_destination(&instruction[4].operands[0],
                              OPERAND_TYPE_OUTPUT, screen_output,
                              16 | 32) ||
        !compiler_scalar_source(&instruction[4].operands[1],
                                OPERAND_TYPE_TEMP, work_reg, 2) ||
        !compiler_plain_operand(&instruction[4].operands[2]) ||
        instruction[4].operands[2].type != OPERAND_TYPE_TEMP ||
        instruction[4].operands[2].register_index != work_reg ||
        instruction[4].operands[2].swizzle_mode != 1 ||
        usil_operand_source_component(&instruction[4].operands[2], 0) != 0 ||
        usil_operand_source_component(&instruction[4].operands[2], 1) != 3)
        return false;

    *out_work_reg = work_reg;
    return true;
}

static bool compiler_screen_sequence_inplace_matches(
    const USILProgram *program, int start, int clip_reg,
    int *out_work_reg) {
    if (!program || !out_work_reg || start < 0 ||
        start + 3 >= program->instruction_count)
        return false;
    const USILInstruction *instruction = program->instructions + start;
    if (!compiler_instruction_shape(&instruction[0], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[1], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[2], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[3], USIL_OP_ADD, 3) ||
        !compiler_destination(&instruction[0].operands[0],
                              OPERAND_TYPE_TEMP, clip_reg, 32) ||
        !compiler_scalar_source(&instruction[0].operands[1],
                                OPERAND_TYPE_TEMP, clip_reg, 1) ||
        !compiler_projection_scalar(&instruction[0].operands[2]) ||
        !compiler_destination(&instruction[1].operands[0],
                              OPERAND_TYPE_TEMP, clip_reg, 16 | 64) ||
        !compiler_plain_operand(&instruction[1].operands[1]) ||
        instruction[1].operands[1].type != OPERAND_TYPE_TEMP ||
        instruction[1].operands[1].register_index != clip_reg ||
        instruction[1].operands[1].swizzle_mode != 1 ||
        usil_operand_source_component(&instruction[1].operands[1], 0) != 0 ||
        usil_operand_source_component(&instruction[1].operands[1], 2) != 3 ||
        !compiler_plain_operand(&instruction[1].operands[2]) ||
        instruction[1].operands[2].type != OPERAND_TYPE_IMMEDIATE32 ||
        instruction[1].operands[2].imm_value_count != 4 ||
        instruction[1].operands[2].immediate_word_count != 4 ||
        instruction[1].operands[2].immediate_words[0] != 0x3f000000u ||
        instruction[1].operands[2].immediate_words[1] != 0u ||
        instruction[1].operands[2].immediate_words[2] != 0x3f000000u ||
        instruction[1].operands[2].immediate_words[3] != 0u ||
        !compiler_destination(&instruction[2].operands[0],
                              OPERAND_TYPE_TEMP, clip_reg, 128) ||
        !compiler_scalar_source(&instruction[2].operands[1],
                                OPERAND_TYPE_TEMP, clip_reg, 1) ||
        !compiler_half_scalar(&instruction[2].operands[2]))
        return false;

    const int screen_output = instruction[3].operands[0].register_index;
    if (screen_output < 0 ||
        !compiler_destination(&instruction[3].operands[0],
                              OPERAND_TYPE_OUTPUT, screen_output,
                              16 | 32) ||
        !compiler_scalar_source(&instruction[3].operands[1],
                                OPERAND_TYPE_TEMP, clip_reg, 2) ||
        !compiler_plain_operand(&instruction[3].operands[2]) ||
        instruction[3].operands[2].type != OPERAND_TYPE_TEMP ||
        instruction[3].operands[2].register_index != clip_reg ||
        instruction[3].operands[2].swizzle_mode != 1 ||
        usil_operand_source_component(&instruction[3].operands[2], 0) != 0 ||
        usil_operand_source_component(&instruction[3].operands[2], 1) != 3)
        return false;

    *out_work_reg = clip_reg;
    return true;
}

static bool compiler_screen_sequence_inplace_scratch_matches(
    const USILProgram *program, int start, int clip_reg,
    int *out_work_reg) {
    if (!program || !out_work_reg || start < 0 ||
        start + 3 >= program->instruction_count)
        return false;
    const USILInstruction *instruction = program->instructions + start;
    if (!compiler_instruction_shape(&instruction[0], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[1], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[2], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[3], USIL_OP_ADD, 3))
        return false;

    const int scratch_reg = instruction[0].operands[0].register_index;
    int scratch_lane = -1;
    for (int lane = 0; lane < 4; lane++) {
        if (instruction[0].operands[0].destination_mask == (16 << lane)) {
            scratch_lane = lane;
            break;
        }
    }
    if (scratch_reg < 0 || scratch_reg == clip_reg || scratch_lane < 0 ||
        !compiler_destination(&instruction[0].operands[0],
                              OPERAND_TYPE_TEMP, scratch_reg,
                              16 << scratch_lane) ||
        !compiler_scalar_source(&instruction[0].operands[1],
                                OPERAND_TYPE_TEMP, clip_reg, 1) ||
        !compiler_projection_scalar(&instruction[0].operands[2]) ||
        !compiler_destination(&instruction[1].operands[0],
                              OPERAND_TYPE_TEMP, clip_reg, 16 | 64) ||
        !compiler_plain_operand(&instruction[1].operands[1]) ||
        instruction[1].operands[1].type != OPERAND_TYPE_TEMP ||
        instruction[1].operands[1].register_index != clip_reg ||
        instruction[1].operands[1].swizzle_mode != 1 ||
        usil_operand_source_component(&instruction[1].operands[1], 0) != 0 ||
        usil_operand_source_component(&instruction[1].operands[1], 2) != 3 ||
        !compiler_plain_operand(&instruction[1].operands[2]) ||
        instruction[1].operands[2].type != OPERAND_TYPE_IMMEDIATE32 ||
        instruction[1].operands[2].imm_value_count != 4 ||
        instruction[1].operands[2].immediate_word_count != 4 ||
        instruction[1].operands[2].immediate_words[0] != 0x3f000000u ||
        instruction[1].operands[2].immediate_words[1] != 0u ||
        instruction[1].operands[2].immediate_words[2] != 0x3f000000u ||
        instruction[1].operands[2].immediate_words[3] != 0u ||
        !compiler_destination(&instruction[2].operands[0],
                              OPERAND_TYPE_TEMP, clip_reg, 128) ||
        !compiler_scalar_source(&instruction[2].operands[1],
                                OPERAND_TYPE_TEMP, scratch_reg,
                                scratch_lane) ||
        !compiler_half_scalar(&instruction[2].operands[2]))
        return false;

    const int screen_output = instruction[3].operands[0].register_index;
    if (screen_output < 0 ||
        !compiler_destination(&instruction[3].operands[0],
                              OPERAND_TYPE_OUTPUT, screen_output,
                              16 | 32) ||
        !compiler_scalar_source(&instruction[3].operands[1],
                                OPERAND_TYPE_TEMP, clip_reg, 2) ||
        !compiler_plain_operand(&instruction[3].operands[2]) ||
        instruction[3].operands[2].type != OPERAND_TYPE_TEMP ||
        instruction[3].operands[2].register_index != clip_reg ||
        instruction[3].operands[2].swizzle_mode != 1 ||
        usil_operand_source_component(&instruction[3].operands[2], 0) != 0 ||
        usil_operand_source_component(&instruction[3].operands[2], 1) != 3 ||
        !compiler_temp_value_is_dead_after(program, start + 4, scratch_reg,
                                           1u << scratch_lane))
        return false;

    *out_work_reg = clip_reg;
    return true;
}

static bool compiler_clip_output_copy_matches(
    const USILInstruction *instruction, int clip_reg) {
    if (!compiler_instruction_shape(instruction, USIL_OP_MOV, 2) ||
        instruction->operands[0].type != OPERAND_TYPE_OUTPUT ||
        instruction->operands[0].destination_mask == 0 ||
        !compiler_plain_operand(&instruction->operands[0]) ||
        !compiler_plain_operand(&instruction->operands[1]) ||
        instruction->operands[1].type != OPERAND_TYPE_TEMP ||
        instruction->operands[1].register_index != clip_reg)
        return false;
    unsigned int destination_lanes = 0u;
    for (int lane = 0; lane < 4; lane++) {
        if ((instruction->operands[0].destination_mask & (16 << lane)) != 0)
            destination_lanes++;
    }
    unsigned int source_lanes = 0u;
    if (instruction->operands[1].swizzle_mode == 2) {
        source_lanes = 1u;
    } else if (instruction->operands[1].swizzle_mode == 1) {
        source_lanes = destination_lanes;
    }
    return source_lanes == destination_lanes;
}

static bool compiler_screen_sequence_matches(const USILProgram *program,
                                             int start, int clip_reg,
                                             int *out_work_reg,
                                             int *out_instruction_count,
                                             unsigned char *out_pattern) {
    if (!out_instruction_count || !out_pattern) return false;
    if (compiler_screen_sequence_combined_matches(program, start, clip_reg,
                                                  out_work_reg)) {
        *out_instruction_count = 4;
        *out_pattern = HLSL_COMPILER_SCREEN_COMBINED;
        return true;
    }
    if (compiler_screen_sequence_split_matches(program, start, clip_reg,
                                               out_work_reg)) {
        *out_instruction_count = 5;
        *out_pattern = HLSL_COMPILER_SCREEN_SPLIT;
        return true;
    }
    if (compiler_screen_sequence_inplace_matches(program, start, clip_reg,
                                                 out_work_reg)) {
        *out_instruction_count = 4;
        *out_pattern = HLSL_COMPILER_SCREEN_INPLACE;
        return true;
    }
    if (compiler_screen_sequence_inplace_scratch_matches(
            program, start, clip_reg, out_work_reg)) {
        *out_instruction_count = 4;
        *out_pattern = HLSL_COMPILER_SCREEN_INPLACE_SCRATCH;
        return true;
    }
    return false;
}

/* The screen-position inverse consumes a cbuffer row before writing clip.
 * A scalar temporary may select that row dynamically, including from the
 * same register overwritten by the producer. Formatting reads the original row
 * expression first; the existing proof owns all later clip-value uses. */
static bool compiler_screen_matrix_row(const DXBCOperand *operand) {
    if (!operand) {
        return false;
    }
    if (!operand->rel_op1) {
        return compiler_plain_operand(operand);
    }
    const DXBCOperand *relative = operand->rel_op1;
    if (operand->type != OPERAND_TYPE_CONSTANT_BUFFER || operand->index_representations[1] != 3 ||
        !compiler_plain_operand(relative) || relative->type != OPERAND_TYPE_TEMP ||
        relative->register_index_dim != 1 || relative->register_index < 0 ||
        !relative->index_has_immediate[0] || relative->index_value_exceeds_int[0] ||
        relative->index_representations[0] != 0 ||
        relative->index_values[0] != (uint32_t)relative->register_index ||
        relative->extended_token_count != 0 || relative->extended_tokens ||
        !is_replicate_swizzle(relative) || relative->swizzle[0] > 3) {
        return false;
    }
    DXBCOperand row = *operand;
    row.rel_op1 = NULL;
    return compiler_plain_operand(&row);
}

static bool compiler_static_register_operand(
    const USILProgram *program, const DXBCOperand *operand);
static bool compiler_named_temp_storage_ready(const HLSLEmitterContext *ctx);
static int dot_sum_scalar_destination_lane(const DXBCOperand *operand);

/* The preserved write is a complete physical vector. Split aliases retain the
 * ordinary emitter until their per-lane assignment contract is represented. */
static HLSLBackingStorage compiler_screen_clip_storage(
    const HLSLEmitterContext *ctx, const DXBCOperand *destination) {
    if (!compiler_named_temp_storage_ready(ctx) || destination->type != OPERAND_TYPE_TEMP ||
        destination->register_index < 0 || destination->register_index >= ctx->temp_state_count) {
        return HLSL_BACKING_STORAGE_INVALID;
    }
    const int reg = destination->register_index;
    if (ctx->has_decomposition && ctx->has_decomposition[reg]) {
        return HLSL_BACKING_STORAGE_INVALID;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
            ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane]) {
            return HLSL_BACKING_STORAGE_INVALID;
        }
    }
    return hlsl_operand_backing_storage(ctx, destination, HLSL_XYZW_MASK, true);
}

static bool compiler_screen_position_matches(const USILProgram *program,
    int clip_instruction,
    int *out_screen_instruction,
    int *out_screen_instruction_count,
    unsigned char *out_pattern,
    bool *out_preserve_clip_storage) {
    static const int identity[3] = {0, 1, 2};
    if (!program || !out_screen_instruction ||
        !out_screen_instruction_count || clip_instruction < 0 ||
        !out_pattern ||
        clip_instruction + 5 >= program->instruction_count)
        return false;
    const USILInstruction *clip =
        &program->instructions[clip_instruction];
    const USILInstruction *copy = clip + 1;
    const bool clip_add = compiler_instruction_shape(clip, USIL_OP_ADD, 3);
    if (clip_add) {
        USILEffectFlags effects;
        if (program->program_type != DXBC_PROGRAM_TYPE_VERTEX ||
            !usil_instruction_shape_valid(program, clip) ||
            !usil_instruction_effects(program, clip, &effects) || effects != USIL_EFFECT_NONE ||
            clip->condition_test != DXBC_INSTRUCTION_TEST_NONE || clip->sync_flags ||
            clip->geometry_effect || clip->geometry_stream_id || clip->geometry_stream_explicit ||
            clip->has_resource_dimension || clip->resource_stride || clip->has_texel_offset ||
            clip->has_resource_return_types || clip->resource_info_return_type ||
            clip->sample_info_return_type) {
            return false;
        }
        for (int operand = 0; operand < clip->operand_count; ++operand) {
            DXBCOperand value = clip->operands[operand];
            if (operand == 2) {
                value.rel_op1 = NULL;
            }
            if (!hlsl_scalar_modifier(&value, 0)) {
                return false;
            }
        }
        const DXBCOperand *uniform = &clip->operands[2];
        const DXBCOperand *relative = uniform->rel_op1;
        if (relative && (!compiler_screen_matrix_row(uniform) ||
                            !compiler_static_register_operand(program, relative) ||
                            uniform->index_values[1] != (uint32_t)uniform->rel_offset0)) {
            return false;
        }
        if (uniform->register_index < 0 ||
            uniform->index_values[0] != (unsigned)uniform->register_index ||
            uniform->index_representations[0] ||
            uniform->index_representations[1] != (relative ? 3 : 0) ||
            !compiler_static_register_operand(program, &clip->operands[0]) ||
            !compiler_static_register_operand(program, &clip->operands[1]) ||
            !compiler_static_register_operand(program, &copy->operands[0]) ||
            !compiler_static_register_operand(program, &copy->operands[1])) {
            return false;
        }
    }
    if ((!clip_add && !compiler_instruction_shape(clip, USIL_OP_MAD, 4)) ||
        !compiler_instruction_shape(copy, USIL_OP_MOV, 2))
        return false;
    const DXBCOperand *matrix_row = &clip->operands[clip_add ? 2 : 1];
    const DXBCOperand *accumulator = &clip->operands[clip_add ? 1 : 3];
    const int clip_reg = clip->operands[0].register_index;
    const int position_output = copy->operands[0].register_index;
    if (clip_reg < 0 || position_output < 0 ||
        !compiler_destination(
            &clip->operands[0], OPERAND_TYPE_TEMP, clip_reg, 16 | 32 | 64 | 128) ||
        !compiler_screen_matrix_row(matrix_row) ||
        matrix_row->type != OPERAND_TYPE_CONSTANT_BUFFER || matrix_row->register_index_dim != 2 ||
        !matrix_row->index_has_immediate[0] || !matrix_row->index_has_immediate[1] ||
        matrix_row->index_value_exceeds_int[0] || matrix_row->index_value_exceeds_int[1] ||
        matrix_row->swizzle_mode != 1 || matrix_row->swizzle[0] != 0 ||
        matrix_row->swizzle[1] != 1 || matrix_row->swizzle[2] != 2 || matrix_row->swizzle[3] != 3 ||
        (!clip_add && (!compiler_plain_operand(&clip->operands[2]) ||
                          clip->operands[2].type != OPERAND_TYPE_TEMP ||
                          !is_replicate_swizzle(&clip->operands[2]))) ||
        !compiler_plain_operand(accumulator) || accumulator->type != OPERAND_TYPE_TEMP ||
        accumulator->swizzle_mode != 1 || accumulator->swizzle[0] != identity[0] ||
        accumulator->swizzle[1] != identity[1] || accumulator->swizzle[2] != identity[2] ||
        accumulator->swizzle[3] != 3 ||
        !compiler_destination(
            &copy->operands[0], OPERAND_TYPE_OUTPUT, position_output, 16 | 32 | 64 | 128) ||
        !compiler_plain_operand(&copy->operands[1]) ||
        copy->operands[1].type != OPERAND_TYPE_TEMP ||
        copy->operands[1].register_index != clip_reg || copy->operands[1].swizzle_mode != 1 ||
        copy->operands[1].swizzle[0] != 0 || copy->operands[1].swizzle[1] != 1 ||
        copy->operands[1].swizzle[2] != 2 || copy->operands[1].swizzle[3] != 3)
        return false;

    int match = -1;
    int work_reg = -1;
    int match_count = 0;
    unsigned char match_pattern = HLSL_COMPILER_SCREEN_COMBINED;
    for (int candidate = clip_instruction + 2;
         candidate + 3 < program->instruction_count; candidate++) {
        int candidate_work = -1;
        int candidate_count = 0;
        unsigned char candidate_pattern = HLSL_COMPILER_SCREEN_COMBINED;
        if (!compiler_screen_sequence_matches(program, candidate, clip_reg,
                                              &candidate_work,
                                              &candidate_count,
                                              &candidate_pattern))
            continue;
        if (match >= 0) return false;
        match = candidate;
        work_reg = candidate_work;
        match_count = candidate_count;
        match_pattern = candidate_pattern;
    }
    if (match < 0) return false;
    bool preserve_clip_storage = false;
    unsigned int original_lanes = 0x0fu;
    unsigned int screen_required_lanes =
        compiler_screen_pattern_is_inplace(match_pattern) ? 0x0bu : 0x0fu;
    for (int index = clip_instruction + 2; index < match; index++) {
        const USILInstruction *instruction = &program->instructions[index];
        unsigned int reads = 0u;
        unsigned int writes = 0u;
        if (!compiler_instruction_temp_access_masks(
                program, instruction, clip_reg, &reads, &writes)) {
            return false;
        }
        if (compiler_clip_output_copy_matches(instruction, clip_reg)) {
            if ((reads & ~original_lanes) != 0u) return false;
        } else if ((reads & original_lanes) != 0u) {
            USILEffectFlags effects;
            if (!clip_add || writes || compiler_opcode_is_control_flow(instruction->opcode) ||
                !usil_instruction_shape_valid(program, instruction) ||
                !usil_instruction_effects(program, instruction, &effects) ||
                effects != USIL_EFFECT_NONE) {
                return false;
            }
            for (int operand = 0; operand < instruction->operand_count; ++operand) {
                const DXBCOperand *value = &instruction->operands[operand];
                if ((value->type == OPERAND_TYPE_TEMP || value->type == OPERAND_TYPE_OUTPUT) &&
                    !compiler_static_register_operand(program, value)) {
                    return false;
                }
            }
            preserve_clip_storage = true;
        }
        original_lanes &= ~writes;
    }
    if ((original_lanes & screen_required_lanes) != screen_required_lanes)
        return false;
    if (!compiler_temp_value_is_dead_after(program, match + match_count,
                                           clip_reg,
                                           0x0fu) ||
        !compiler_temp_value_is_dead_after(program, match + match_count,
                                           work_reg,
                                           0x0du))
        return false;
    *out_screen_instruction = match;
    *out_screen_instruction_count = match_count;
    *out_pattern = match_pattern;
    if (out_preserve_clip_storage) {
        *out_preserve_clip_storage = preserve_clip_storage;
    }
    return true;
}

bool hlsl_compiler_screen_position_matches(const USILProgram *program,
                                           int clip_instruction,
                                           int *out_screen_instruction) {
    int screen_instruction = -1;
    int screen_instruction_count = 0;
    unsigned char pattern = HLSL_COMPILER_SCREEN_COMBINED;
    bool matches = compiler_screen_position_matches(
        program, clip_instruction, &screen_instruction, &screen_instruction_count, &pattern, NULL);
    if (matches && out_screen_instruction)
        *out_screen_instruction = screen_instruction;
    return matches;
}

/* Static scalar rows also supply the raw integer bits copied into the
 * relative array index. Do not infer a particular Unity uniform name. */
static bool compiler_static_screen_scalar(const DXBCOperand *operand) {
    return compiler_projection_scalar(operand) && operand->register_index >= 0 &&
           operand->rel_offset0 >= 0 && operand->index_representations[0] == 0 &&
           operand->index_representations[1] == 0 &&
           operand->index_values[0] == (uint32_t)operand->register_index &&
           operand->index_values[1] == (uint32_t)operand->rel_offset0 &&
           !operand->extended_token_count && !operand->extended_tokens;
}

static bool compiler_screen_literal4(const DXBCOperand *operand, const uint32_t words[4]) {
    return compiler_plain_operand(operand) && operand->type == OPERAND_TYPE_IMMEDIATE32 &&
           operand->imm_value_count == 4 && operand->immediate_word_count == 4 &&
           !operand->extended_token_count && !operand->extended_tokens &&
           memcmp(operand->immediate_words, words, 4 * sizeof(*words)) == 0 &&
           memcmp(operand->imm_values, words, 4 * sizeof(*words)) == 0;
}

/* Recover one half-scaled clip vector instead of three independently packed
 * scalars. All removed scratch lanes must be dead on every CFG path. The clip
 * producer remains physical; complete recompilation still decides exactness. */
bool hlsl_compiler_single_screen_position_matches(HLSLEmitterContext *ctx, int start) {
    static const int clip_xxwx[4] = {0, 0, 3, 0};
    static const int work_xwxx[4] = {0, 3, 0, 0};
    static const uint32_t half[4] = {0x3f000000u, 0u, 0x3f000000u, 0u};
    if (!hlsl_scalar_stage_graph_supported(ctx, DXBC_PROGRAM_TYPE_VERTEX) ||
        ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE || start < 0 ||
        ctx->program->instruction_count < 5 || start > ctx->program->instruction_count - 5) {
        return false;
    }
    const USILProgram *program = ctx->program;
    const USILInstruction *code = program->instructions + start;
    const int work = code[0].operands[0].register_index;
    const int clip = code[0].operands[1].register_index;
    const int projected = code[1].operands[0].register_index;
    const int projected_lane = dot_sum_scalar_destination_lane(&code[1].operands[0]);
    const DXBCOperand *destination = &code[3].operands[0];
    const int result = destination->register_index;
    const bool temporary = destination->type == OPERAND_TYPE_TEMP;
    if (clip == work || clip == projected || work == projected || projected_lane < 0 ||
        ctx->cfg.instruction_block[start] < 0 ||
        !compiler_destination(&code[0].operands[0], OPERAND_TYPE_TEMP, work, 16 | 64) ||
        !compiler_vector4_source(&code[0].operands[1], OPERAND_TYPE_TEMP, clip, clip_xxwx) ||
        !compiler_screen_literal4(&code[0].operands[2], half) ||
        !compiler_destination(
            &code[1].operands[0], OPERAND_TYPE_TEMP, projected, 16 << projected_lane) ||
        !compiler_scalar_source(&code[1].operands[1], OPERAND_TYPE_TEMP, clip, 1) ||
        !hlsl_scalar_fixed_cbuffer(&code[1].operands[2]) ||
        !is_replicate_swizzle(&code[1].operands[2]) ||
        !compiler_destination(&code[2].operands[0], OPERAND_TYPE_TEMP, work, 128) ||
        !compiler_scalar_source(
            &code[2].operands[1], OPERAND_TYPE_TEMP, projected, projected_lane) ||
        !compiler_half_scalar(&code[2].operands[2]) ||
        code[2].operands[2].imm_values[0] != 0x3f000000u || (temporary && result != work) ||
        !compiler_destination(
            destination, temporary ? OPERAND_TYPE_TEMP : OPERAND_TYPE_OUTPUT, result, 16 | 32) ||
        (!temporary && hlsl_output_register_component_type(program, (uint32_t)result) != 3) ||
        !compiler_scalar_source(&code[3].operands[1], OPERAND_TYPE_TEMP, work, 2) ||
        !compiler_vector4_source(&code[3].operands[2], OPERAND_TYPE_TEMP, work, work_xwxx)) {
        return false;
    }
    if (temporary && !compiler_named_temp_storage_ready(ctx)) {
        return false;
    }
    const HLSLBackingStorage storage =
        hlsl_operand_backing_storage(ctx, destination, 16 | 32, true);
    if (storage == HLSL_BACKING_STORAGE_INVALID || storage == HLSL_BACKING_STORAGE_MIXED) {
        return false;
    }
    for (int item = 0; item < 4; ++item) {
        const USILInstruction *instruction = code + item;
        USILEffectFlags effects;
        if (!compiler_instruction_shape(instruction, item == 3 ? USIL_OP_ADD : USIL_OP_MUL, 3) ||
            !usil_instruction_shape_valid(program, instruction) ||
            !usil_instruction_effects(program, instruction, &effects) ||
            effects != USIL_EFFECT_NONE ||
            instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE || instruction->sync_flags ||
            instruction->geometry_effect || instruction->geometry_stream_id ||
            instruction->geometry_stream_explicit || instruction->has_resource_dimension ||
            instruction->resource_stride || instruction->has_texel_offset ||
            instruction->has_resource_return_types || instruction->resource_info_return_type ||
            instruction->sample_info_return_type || ctx->skip_instruction[start + item] ||
            (ctx->compiler_model.claim_owner &&
                ctx->compiler_model.claim_owner[start + item] >= 0) ||
            ctx->cfg.instruction_block[start + item] != ctx->cfg.instruction_block[start]) {
            return false;
        }
        for (int operand = 0; operand < 3; ++operand) {
            const DXBCOperand *value = instruction->operands + operand;
            if (!hlsl_scalar_modifier(value, 0)) {
                return false;
            }
            if (value->type != OPERAND_TYPE_TEMP && value->type != OPERAND_TYPE_OUTPUT) {
                continue;
            }
            if (!compiler_static_register_operand(program, value) ||
                (value->type == OPERAND_TYPE_TEMP &&
                    (!hlsl_scalar_register(ctx, value) ||
                        (ctx->inst_reg_is_scrambled &&
                            hlsl_register_is_scrambled(
                                ctx, start + item, value->register_index))))) {
                return false;
            }
            if (operand == 0 || value->type != OPERAND_TYPE_TEMP) {
                continue;
            }
            const unsigned lanes = usil_operand_destination_lane_mask(&instruction->operands[0]);
            for (int lane = 0; lane < 4; ++lane) {
                if (!(lanes & (1u << lane))) {
                    continue;
                }
                HLSLScalarValue scalar;
                if (!hlsl_scalar_value(ctx, start + item, operand, lane, &scalar)) {
                    return false;
                }
                if (item >= 2) {
                    const int definition = item == 2               ? start + 1
                                           : scalar.component == 3 ? start + 2
                                                                   : start;
                    if (ctx->ssa.ssa_var_defs[scalar.variable] != definition) {
                        return false;
                    }
                }
            }
        }
    }
    const unsigned removed =
        0x0du & ~(temporary ? usil_operand_destination_lane_mask(destination) : 0u);
    return hlsl_compiler_temp_lanes_dead_in_cfg(ctx, start + 4, work, removed) &&
           hlsl_compiler_temp_lanes_dead_in_cfg(ctx, start + 4, projected, 1u << projected_lane);
}

/* The two output pairs share half clip.w but apply different Y projections.
 * Preserve that shared value in a float4. The projected Y value occupies
 * either clip.x or work.y; only overwritten lanes must be dead afterward.
 * Unchanged clip lanes and later output copies stay physical. */
static bool compiler_paired_screen_position_matches(
    const USILProgram *program, int start, int gap_count, bool projected_in_work) {
    static const int clip_xxwx[4] = {0, 0, 3, 0};
    static const int clip_xyxx[4] = {0, 1, 0, 0};
    static const int work_xwxx[4] = {0, 3, 0, 0};
    static const uint32_t half_words[4] = {0x3f000000u, 0u, 0x3f000000u, 0u};
    static const uint32_t shadow_words[4] = {0x3f000000u, 0xbf000000u, 0u, 0u};
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_VERTEX ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || start < 0 || gap_count < 0 || gap_count > 8 ||
        program->instruction_count < 5 + gap_count ||
        start > program->instruction_count - 5 - gap_count) {
        return false;
    }
    const USILInstruction *instruction = program->instructions + start;
    const USILInstruction *projection = instruction + 2 + gap_count;
    const USILInstruction *nodes[5] = {
        instruction, instruction + 1, projection, projection + 1, projection + 2};
    const USILOpcode opcodes[5] = {USIL_OP_MUL, USIL_OP_MAD, USIL_OP_MUL, USIL_OP_MUL, USIL_OP_ADD};
    const int counts[5] = {3, 4, 3, 3, 3};
    for (int item = 0; item < 5; ++item) {
        if (!compiler_instruction_shape(nodes[item], opcodes[item], counts[item])) {
            return false;
        }
    }
    const int clip = instruction[0].operands[1].register_index;
    const int work = instruction[0].operands[0].register_index;
    const int shadow_output = instruction[1].operands[0].register_index;
    const int screen_output = projection[2].operands[0].register_index;
    const int projected = projected_in_work ? work : clip;
    const int projected_lane = projected_in_work ? 1 : 0;
    if (clip < 0 || work < 0 || clip == work || shadow_output < 0 || screen_output < 0 ||
        shadow_output == screen_output ||
        !compiler_destination(&instruction[0].operands[0], OPERAND_TYPE_TEMP, work, 16 | 64) ||
        !compiler_vector4_source(&instruction[0].operands[1], OPERAND_TYPE_TEMP, clip, clip_xxwx) ||
        !compiler_screen_literal4(&instruction[0].operands[2], half_words) ||
        !compiler_destination(
            &instruction[1].operands[0], OPERAND_TYPE_OUTPUT, shadow_output, 16 | 32) ||
        !compiler_vector4_source(&instruction[1].operands[1], OPERAND_TYPE_TEMP, clip, clip_xyxx) ||
        !compiler_screen_literal4(&instruction[1].operands[2], shadow_words) ||
        !compiler_scalar_source(&instruction[1].operands[3], OPERAND_TYPE_TEMP, work, 2) ||
        !compiler_destination(
            &projection[0].operands[0], OPERAND_TYPE_TEMP, projected, 16 << projected_lane) ||
        !compiler_scalar_source(&projection[0].operands[1], OPERAND_TYPE_TEMP, clip, 1) ||
        !compiler_static_screen_scalar(&projection[0].operands[2]) ||
        !compiler_destination(&projection[1].operands[0], OPERAND_TYPE_TEMP, work, 128) ||
        !compiler_scalar_source(
            &projection[1].operands[1], OPERAND_TYPE_TEMP, projected, projected_lane) ||
        !compiler_half_scalar(&projection[1].operands[2]) ||
        projection[1].operands[2].imm_values[0] != 0x3f000000u ||
        !compiler_destination(
            &projection[2].operands[0], OPERAND_TYPE_OUTPUT, screen_output, 16 | 32) ||
        !compiler_scalar_source(&projection[2].operands[1], OPERAND_TYPE_TEMP, work, 2) ||
        !compiler_vector4_source(&projection[2].operands[2], OPERAND_TYPE_TEMP, work, work_xwxx) ||
        (!projected_in_work && !compiler_temp_value_is_dead_in_linear_tail(
                                   program, start + 5 + gap_count, clip, 0x01u)) ||
        !compiler_temp_value_is_dead_in_linear_tail(
            program, start + 5 + gap_count, work, projected_in_work ? 0x0fu : 0x0du)) {
        return false;
    }
    return true;
}

bool hlsl_compiler_paired_screen_position_matches(const USILProgram *program, int start) {
    return compiler_paired_screen_position_matches(program, start, 0, false) ||
           compiler_paired_screen_position_matches(program, start, 0, true);
}

static bool compiler_paired_screen_output_copy(const USILInstruction *instruction, int clip) {
    static const uint32_t zero[4] = {0u, 0u, 0u, 0u};
    if (!compiler_instruction_shape(instruction, USIL_OP_MOV, 2) ||
        !compiler_plain_operand(&instruction->operands[0]) ||
        instruction->operands[0].type != OPERAND_TYPE_OUTPUT ||
        instruction->operands[0].register_index < 0 ||
        instruction->operands[0].destination_mask == 0 ||
        (instruction->operands[0].destination_mask & ~HLSL_XYZW_MASK) != 0) {
        return false;
    }
    if (compiler_clip_output_copy_matches(instruction, clip)) {
        return true;
    }
    const DXBCOperand *source = &instruction->operands[1];
    return compiler_screen_literal4(source, zero) ||
           (compiler_plain_operand(source) && source->type == OPERAND_TYPE_IMMEDIATE32 &&
               source->imm_value_count == 1 && source->immediate_word_count == 1 &&
               source->imm_values[0] == 0u && source->immediate_words[0] == 0u &&
               !source->extended_token_count && !source->extended_tokens);
}

/* Only output copies of the unchanged clip value or literal zero may
 * separate the two pairs. The new screen XY assignment moves earlier,
 * so an intervening write to that same pair must reject the inverse. */
bool hlsl_compiler_interleaved_paired_screen_position_matches(
    const USILProgram *program, int start, int *out_projection) {
    if (!program || !program->instructions || start < 0 || program->instruction_count < 6 ||
        start > program->instruction_count - 6) {
        return false;
    }
    const USILInstruction *first = program->instructions + start;
    if (!compiler_instruction_shape(first, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(first + 1, USIL_OP_MAD, 4)) {
        return false;
    }
    const int clip = first[0].operands[1].register_index;
    for (int gap_count = 1; gap_count <= 8; ++gap_count) {
        if (program->instruction_count < 5 + gap_count ||
            start > program->instruction_count - 5 - gap_count) {
            return false;
        }
        const int projection = start + 2 + gap_count;
        const USILInstruction *copy = &program->instructions[projection - 1];
        if (!compiler_paired_screen_output_copy(copy, clip)) {
            return false;
        }
        if (!compiler_paired_screen_position_matches(program, start, gap_count, false) &&
            !compiler_paired_screen_position_matches(program, start, gap_count, true)) {
            continue;
        }
        const int output = program->instructions[projection + 2].operands[0].register_index;
        for (int index = start + 2; index < projection; ++index) {
            const DXBCOperand *destination = &program->instructions[index].operands[0];
            if (destination->register_index == output &&
                (destination->destination_mask & (16 | 32))) {
                return false;
            }
        }
        if (out_projection) {
            *out_projection = projection;
        }
        return true;
    }
    return false;
}

static bool compiler_screen_array_row(
    const DXBCOperand *operand, int index_reg, int index_lane, const int components[4]) {
    if (!operand || !operand->rel_op1 || !compiler_screen_matrix_row(operand) ||
        operand->register_index < 0 || operand->register_index_dim != 2 ||
        operand->rel_offset0 < 0 || !operand->index_has_immediate[0] ||
        !operand->index_has_immediate[1] || operand->index_value_exceeds_int[0] ||
        operand->index_value_exceeds_int[1] || operand->index_representations[0] != 0 ||
        operand->index_values[0] != (uint32_t)operand->register_index ||
        operand->index_values[1] != (uint32_t)operand->rel_offset0 ||
        operand->extended_token_count || operand->extended_tokens ||
        !compiler_scalar_source(operand->rel_op1, OPERAND_TYPE_TEMP, index_reg, index_lane)) {
        return false;
    }
    DXBCOperand row = *operand;
    row.rel_op1 = NULL;
    return compiler_vector4_source(
        &row, OPERAND_TYPE_CONSTANT_BUFFER, operand->register_index, components);
}

typedef enum {
    COMPILER_STEREO_PACK_WORK_XY,
    COMPILER_STEREO_PACK_CLIP_YZ,
    COMPILER_STEREO_PACK_WORK_XZ,
} CompilerStereoPacking;

/* Paired output coordinates can share the same indexed homogeneous offset.
 * The eye-index MOV copies raw cbuffer bits, not a numeric float conversion.
 * WORK_XZ keeps that index in work.y while clip.x holds projected Y. */
static bool compiler_paired_stereo_screen_position_matches(
    const USILProgram *program, int start, int gap_count, CompilerStereoPacking packing) {
    static const int clip_xxwx[4] = {0, 0, 3, 0};
    static const int xyxx[4] = {0, 1, 0, 0};
    static const int zzzw[4] = {2, 2, 2, 3};
    static const int zwzz[4] = {2, 3, 2, 2};
    static const int xxwx[4] = {0, 0, 3, 0};
    static const int yzyy[4] = {1, 2, 1, 1};
    static const int xzxx[4] = {0, 2, 0, 0};
    static const int xwxx[4] = {0, 3, 0, 0};
    static const uint32_t half_words[4] = {0x3f000000u, 0u, 0x3f000000u, 0u};
    static const uint32_t shadow_words[4] = {0x3f000000u, 0xbf000000u, 0u, 0u};
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_VERTEX ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || start < 0 || gap_count < 0 || gap_count > 8 ||
        program->instruction_count < 9 + gap_count ||
        start > program->instruction_count - 9 - gap_count) {
        return false;
    }
    const USILInstruction *instruction = program->instructions + start;
    const USILInstruction *projection = instruction + 5 + gap_count;
    const USILInstruction *nodes[9] = {instruction,
        instruction + 1,
        instruction + 2,
        instruction + 3,
        instruction + 4,
        projection,
        projection + 1,
        projection + 2,
        projection + 3};
    const USILOpcode opcodes[9] = {USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MOV,
        USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_ADD,
        USIL_OP_MAD};
    const int counts[9] = {3, 4, 2, 3, 4, 3, 3, 3, 4};
    for (int item = 0; item < 9; ++item) {
        if (!compiler_instruction_shape(nodes[item], opcodes[item], counts[item])) {
            return false;
        }
    }
    const int clip = instruction[0].operands[1].register_index;
    const int work = instruction[0].operands[0].register_index;
    const int shadow = instruction[1].operands[0].register_index;
    const int shadow_output = instruction[4].operands[0].register_index;
    const int screen_output = projection[3].operands[0].register_index;
    const bool packed_in_clip = packing == COMPILER_STEREO_PACK_CLIP_YZ;
    const bool indexed_in_work = packing == COMPILER_STEREO_PACK_WORK_XZ;
    const int index_register = indexed_in_work ? work : clip;
    const int index_lane = indexed_in_work ? 1 : 0;
    const int projection_lane = indexed_in_work ? 0 : 1;
    const int projected = packed_in_clip ? clip : work;
    const int projected_mask =
        packed_in_clip ? (32 | 64) : (indexed_in_work ? (16 | 64) : (16 | 32));
    const int *pack_components = packed_in_clip || indexed_in_work ? xxwx : xwxx;
    const int *result_components = packed_in_clip ? yzyy : (indexed_in_work ? xzxx : xyxx);
    if (clip < 0 || work < 0 || shadow < 0 || clip == work || clip == shadow || work == shadow ||
        shadow_output < 0 || screen_output < 0 || shadow_output == screen_output ||
        !compiler_destination(&instruction[0].operands[0], OPERAND_TYPE_TEMP, work, 16 | 64) ||
        !compiler_vector4_source(&instruction[0].operands[1], OPERAND_TYPE_TEMP, clip, clip_xxwx) ||
        !compiler_screen_literal4(&instruction[0].operands[2], half_words) ||
        !compiler_destination(&instruction[1].operands[0], OPERAND_TYPE_TEMP, shadow, 16 | 32) ||
        !compiler_vector4_source(&instruction[1].operands[1], OPERAND_TYPE_TEMP, clip, xyxx) ||
        !compiler_screen_literal4(&instruction[1].operands[2], shadow_words) ||
        !compiler_scalar_source(&instruction[1].operands[3], OPERAND_TYPE_TEMP, work, 2) ||
        !compiler_destination(
            &instruction[2].operands[0], OPERAND_TYPE_TEMP, index_register, 16 << index_lane) ||
        !compiler_static_screen_scalar(&instruction[2].operands[1]) ||
        !compiler_destination(&instruction[3].operands[0], OPERAND_TYPE_TEMP, shadow, 64 | 128) ||
        !compiler_scalar_source(&instruction[3].operands[1], OPERAND_TYPE_TEMP, clip, 3) ||
        !compiler_screen_array_row(&instruction[3].operands[2], index_register, index_lane, zzzw) ||
        !compiler_destination(
            &instruction[4].operands[0], OPERAND_TYPE_OUTPUT, shadow_output, 16 | 32) ||
        !compiler_vector4_source(&instruction[4].operands[1], OPERAND_TYPE_TEMP, shadow, xyxx) ||
        !compiler_screen_array_row(&instruction[4].operands[2], index_register, index_lane, xyxx) ||
        !compiler_vector4_source(&instruction[4].operands[3], OPERAND_TYPE_TEMP, shadow, zwzz) ||
        !compiler_destination(
            &projection[0].operands[0], OPERAND_TYPE_TEMP, clip, 16 << projection_lane) ||
        !compiler_scalar_source(&projection[0].operands[1], OPERAND_TYPE_TEMP, clip, 1) ||
        !compiler_static_screen_scalar(&projection[0].operands[2]) ||
        !compiler_destination(&projection[1].operands[0], OPERAND_TYPE_TEMP, work, 128) ||
        !compiler_scalar_source(
            &projection[1].operands[1], OPERAND_TYPE_TEMP, clip, projection_lane) ||
        !compiler_half_scalar(&projection[1].operands[2]) ||
        projection[1].operands[2].imm_values[0] != 0x3f000000u ||
        !compiler_destination(
            &projection[2].operands[0], OPERAND_TYPE_TEMP, projected, projected_mask) ||
        !compiler_scalar_source(&projection[2].operands[1], OPERAND_TYPE_TEMP, work, 2) ||
        !compiler_vector4_source(
            &projection[2].operands[2], OPERAND_TYPE_TEMP, work, pack_components) ||
        !compiler_destination(
            &projection[3].operands[0], OPERAND_TYPE_OUTPUT, screen_output, 16 | 32) ||
        !compiler_vector4_source(
            &projection[3].operands[1], OPERAND_TYPE_TEMP, projected, result_components) ||
        !compiler_screen_array_row(&projection[3].operands[2], index_register, index_lane, xyxx) ||
        !compiler_vector4_source(&projection[3].operands[3], OPERAND_TYPE_TEMP, shadow, zwzz)) {
        return false;
    }
    const DXBCOperand *offset = &instruction[3].operands[2];
    const DXBCOperand *shadow_scale = &instruction[4].operands[2];
    const DXBCOperand *screen_scale = &projection[3].operands[2];
    return offset->register_index == shadow_scale->register_index &&
           offset->register_index == screen_scale->register_index &&
           offset->rel_offset0 == shadow_scale->rel_offset0 &&
           offset->rel_offset0 == screen_scale->rel_offset0 &&
           compiler_temp_value_is_dead_in_linear_tail(program,
               start + 9 + gap_count,
               clip,
               packed_in_clip ? 0x07u : (indexed_in_work ? 0x01u : 0x03u)) &&
           compiler_temp_value_is_dead_in_linear_tail(
               program, start + 9 + gap_count, work, packed_in_clip ? 0x0du : 0x0fu) &&
           compiler_temp_value_is_dead_in_linear_tail(
               program, start + 9 + gap_count, shadow, 0x0fu);
}

bool hlsl_compiler_paired_stereo_screen_position_matches(const USILProgram *program, int start) {
    return compiler_paired_stereo_screen_position_matches(
               program, start, 0, COMPILER_STEREO_PACK_WORK_XY) ||
           compiler_paired_stereo_screen_position_matches(
               program, start, 0, COMPILER_STEREO_PACK_WORK_XZ);
}

bool hlsl_compiler_interleaved_stereo_screen_position_matches(
    const USILProgram *program, int start, int *out_projection) {
    if (!program || !program->instructions || start < 0 || program->instruction_count < 10 ||
        start > program->instruction_count - 10) {
        return false;
    }
    const USILInstruction *first = program->instructions + start;
    if (!compiler_instruction_shape(first, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(first + 4, USIL_OP_MAD, 4)) {
        return false;
    }
    const int clip = first[0].operands[1].register_index;
    for (int gap_count = 1; gap_count <= 8; ++gap_count) {
        if (program->instruction_count < 9 + gap_count ||
            start > program->instruction_count - 9 - gap_count) {
            return false;
        }
        const int projection = start + 5 + gap_count;
        const USILInstruction *copy = &program->instructions[projection - 1];
        unsigned int reads = 0u;
        unsigned int writes = 0u;
        if (!compiler_paired_screen_output_copy(copy, clip) ||
            !compiler_instruction_temp_access_masks(program, copy, clip, &reads, &writes) ||
            (reads & 0x01u) != 0u) {
            return false;
        }
        if (!compiler_paired_stereo_screen_position_matches(
                program, start, gap_count, COMPILER_STEREO_PACK_CLIP_YZ)) {
            continue;
        }
        const int output = program->instructions[projection + 3].operands[0].register_index;
        for (int index = start + 5; index < projection; ++index) {
            const DXBCOperand *destination = &program->instructions[index].operands[0];
            if (destination->register_index == output &&
                (destination->destination_mask & (16 | 32))) {
                return false;
            }
        }
        if (out_projection) {
            *out_projection = projection;
        }
        return true;
    }
    return false;
}

/* Fog packing may reuse clip.xz for shadow coordinates and clip.w for
 * the raw eye index. Keep the independent incoming homogeneous offset
 * source instead of assuming it equals any current clip component. */
static bool compiler_aliased_stereo_screen_position_matches(
    const USILProgram *program, int start, bool indexed_in_work) {
    static const int clip_xxwx[4] = {0, 0, 3, 0};
    static const int clip_xxyx[4] = {0, 0, 1, 0};
    static const int clip_xzxx[4] = {0, 2, 0, 0};
    static const int xyxx[4] = {0, 1, 0, 0};
    static const int zwzz[4] = {2, 3, 2, 2};
    static const int xwxx[4] = {0, 3, 0, 0};
    static const uint32_t half_words[4] = {0x3f000000u, 0u, 0x3f000000u, 0u};
    static const uint32_t shadow_words[4] = {0x3f000000u, 0u, 0xbf000000u, 0u};
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_VERTEX ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || start < 0 || program->instruction_count < 9 ||
        start > program->instruction_count - 9) {
        return false;
    }
    const USILInstruction *instruction = program->instructions + start;
    const USILOpcode opcodes[9] = {USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MOV,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_ADD,
        USIL_OP_MAD,
        USIL_OP_MAD};
    const int counts[9] = {3, 4, 2, 3, 3, 3, 3, 4, 4};
    for (int item = 0; item < 9; ++item) {
        if (!compiler_instruction_shape(&instruction[item], opcodes[item], counts[item])) {
            return false;
        }
    }
    const int clip = instruction[0].operands[1].register_index;
    const int work = instruction[0].operands[0].register_index;
    const int offset = instruction[3].operands[0].register_index;
    const int screen_output = instruction[7].operands[0].register_index;
    const int shadow_output = instruction[8].operands[0].register_index;
    const int index_register = indexed_in_work ? work : clip;
    const int index_lane = indexed_in_work ? 1 : 3;
    const int homogeneous_register = indexed_in_work ? offset : work;
    const int packed_mask = indexed_in_work ? (16 | 64) : (16 | 32);
    const int *packed_source = indexed_in_work ? clip_xxwx : xwxx;
    const int *packed_result = indexed_in_work ? clip_xzxx : xyxx;
    if (clip < 0 || work < 0 || offset < 0 || clip == work || clip == offset || work == offset ||
        screen_output < 0 || shadow_output < 0 || screen_output == shadow_output ||
        !compiler_destination(&instruction[0].operands[0], OPERAND_TYPE_TEMP, work, 16 | 64) ||
        !compiler_vector4_source(&instruction[0].operands[1], OPERAND_TYPE_TEMP, clip, clip_xxwx) ||
        !compiler_screen_literal4(&instruction[0].operands[2], half_words) ||
        !compiler_destination(&instruction[1].operands[0], OPERAND_TYPE_TEMP, clip, 16 | 64) ||
        !compiler_vector4_source(&instruction[1].operands[1], OPERAND_TYPE_TEMP, clip, clip_xxyx) ||
        !compiler_screen_literal4(&instruction[1].operands[2], shadow_words) ||
        !compiler_scalar_source(&instruction[1].operands[3], OPERAND_TYPE_TEMP, work, 2) ||
        !compiler_destination(
            &instruction[2].operands[0], OPERAND_TYPE_TEMP, index_register, 16 << index_lane) ||
        !compiler_static_screen_scalar(&instruction[2].operands[1]) ||
        !compiler_destination(&instruction[3].operands[0], OPERAND_TYPE_TEMP, offset, 16 | 32) ||
        !compiler_scalar_source(
            &instruction[3].operands[1], OPERAND_TYPE_TEMP, homogeneous_register, 1) ||
        !compiler_screen_array_row(&instruction[3].operands[2], index_register, index_lane, zwzz) ||
        !compiler_destination(&instruction[4].operands[0], OPERAND_TYPE_TEMP, clip, 32) ||
        !compiler_scalar_source(&instruction[4].operands[1], OPERAND_TYPE_TEMP, clip, 1) ||
        !compiler_static_screen_scalar(&instruction[4].operands[2]) ||
        !compiler_destination(&instruction[5].operands[0], OPERAND_TYPE_TEMP, work, 128) ||
        !compiler_scalar_source(&instruction[5].operands[1], OPERAND_TYPE_TEMP, clip, 1) ||
        !compiler_half_scalar(&instruction[5].operands[2]) ||
        instruction[5].operands[2].imm_values[0] != 0x3f000000u ||
        !compiler_destination(&instruction[6].operands[0], OPERAND_TYPE_TEMP, work, packed_mask) ||
        !compiler_scalar_source(&instruction[6].operands[1], OPERAND_TYPE_TEMP, work, 2) ||
        !compiler_vector4_source(
            &instruction[6].operands[2], OPERAND_TYPE_TEMP, work, packed_source) ||
        !compiler_destination(
            &instruction[7].operands[0], OPERAND_TYPE_OUTPUT, screen_output, 16 | 32) ||
        !compiler_vector4_source(
            &instruction[7].operands[1], OPERAND_TYPE_TEMP, work, packed_result) ||
        !compiler_screen_array_row(&instruction[7].operands[2], index_register, index_lane, xyxx) ||
        !compiler_vector4_source(&instruction[7].operands[3], OPERAND_TYPE_TEMP, offset, xyxx) ||
        !compiler_destination(
            &instruction[8].operands[0], OPERAND_TYPE_OUTPUT, shadow_output, 16 | 32) ||
        !compiler_vector4_source(&instruction[8].operands[1], OPERAND_TYPE_TEMP, clip, clip_xzxx) ||
        !compiler_screen_array_row(&instruction[8].operands[2], index_register, index_lane, xyxx) ||
        !compiler_vector4_source(&instruction[8].operands[3], OPERAND_TYPE_TEMP, offset, xyxx)) {
        return false;
    }
    const DXBCOperand *offset_row = &instruction[3].operands[2];
    const DXBCOperand *screen_row = &instruction[7].operands[2];
    const DXBCOperand *shadow_row = &instruction[8].operands[2];
    return offset_row->register_index == screen_row->register_index &&
           offset_row->register_index == shadow_row->register_index &&
           offset_row->rel_offset0 == screen_row->rel_offset0 &&
           offset_row->rel_offset0 == shadow_row->rel_offset0 &&
           compiler_temp_value_is_dead_in_linear_tail(
               program, start + 9, clip, indexed_in_work ? 0x07u : 0x0fu) &&
           compiler_temp_value_is_dead_in_linear_tail(program, start + 9, work, 0x0fu) &&
           compiler_temp_value_is_dead_in_linear_tail(program, start + 9, offset, 0x03u);
}

bool hlsl_compiler_aliased_stereo_screen_position_matches(const USILProgram *program, int start) {
    return compiler_aliased_stereo_screen_position_matches(program, start, false) ||
           compiler_aliased_stereo_screen_position_matches(program, start, true);
}

/* D3DCompiler's single-pass stereo projection tail combines the projected
 * clip XY pair with an indexed scale/offset row. The projected pair may use
 * the original clip register or a distinct scratch register. Own every
 * operation and require removed lanes to be dead, preserving untouched ZW
 * lanes in the scratch form. The split form reads a pre-existing result.w
 * index, which no owned instruction writes. Its defining instruction and
 * earlier consumers remain physical; no source uniform identity is inferred. */
typedef enum {
    COMPILER_STEREO_PROJECTION_CLIP,
    COMPILER_STEREO_PROJECTION_WORK,
    COMPILER_STEREO_PROJECTION_SPLIT,
} CompilerStereoProjectionLayout;

static bool compiler_stereo_screen_position_matches(
    const USILProgram *program, int start, CompilerStereoProjectionLayout layout) {
    static const int clip_xxwy[4] = {0, 0, 3, 1};
    static const int clip_xxwx[4] = {0, 0, 3, 0};
    static const int work_xwxx[4] = {0, 3, 0, 0};
    static const int xyxx[4] = {0, 1, 0, 0};
    static const int scale_zzwz[4] = {2, 2, 3, 2};
    static const int scale_zwzz[4] = {2, 3, 2, 2};
    static const int work_yzyy[4] = {1, 2, 1, 1};
    static const int clip_zzzw[4] = {2, 2, 2, 3};
    static const uint32_t half3[4] = {0x3f000000u, 0u, 0x3f000000u, 0x3f000000u};
    static const uint32_t half2[4] = {0x3f000000u, 0u, 0x3f000000u, 0u};
    const bool projected_in_work = layout != COMPILER_STEREO_PROJECTION_CLIP;
    const bool split = layout == COMPILER_STEREO_PROJECTION_SPLIT;
    const int prefix_count = projected_in_work ? 4 : 3;
    const int instruction_count = prefix_count + (split ? 3 : 4);
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_VERTEX ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || start < 0 ||
        program->instruction_count < instruction_count ||
        start > program->instruction_count - instruction_count) {
        return false;
    }
    const USILInstruction *instruction = program->instructions + start;
    const USILInstruction *tail = instruction + prefix_count;
    const USILInstruction *offset_instruction = tail + (split ? 0 : 1);
    const USILInstruction *screen_instruction = offset_instruction + 1;
    const USILInstruction *copy_instruction = offset_instruction + 2;
    const USILInstruction *pack = instruction + (projected_in_work ? 2 : 1);
    const USILInstruction *add = instruction + prefix_count - 1;
    if (!compiler_instruction_shape(instruction, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(pack, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(add, USIL_OP_ADD, 3) ||
        (!split && !compiler_instruction_shape(tail, USIL_OP_MOV, 2)) ||
        !compiler_instruction_shape(offset_instruction, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(screen_instruction, USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(copy_instruction, USIL_OP_MOV, 2)) {
        return false;
    }
    const int clip = instruction[0].operands[1].register_index;
    const int work = pack->operands[0].register_index;
    const int output = screen_instruction->operands[0].register_index;
    const int projected =
        split ? instruction[0].operands[0].register_index : (projected_in_work ? work : clip);
    const int projection_lane = projected_in_work ? 0 : 1;
    const int packed_result = projected_in_work ? projected : clip;
    const int eye_lane = split ? 3 : (projected_in_work ? 2 : 0);
    const int index_register = split ? projected : work;
    const int offset_register = split ? work : (projected_in_work ? clip : work);
    const int offset_mask = projected_in_work ? (16 | 32) : (32 | 64);
    if (clip < 0 || work < 0 || work == clip || output < 0 ||
        (split && (projected < 0 || projected == clip || projected == work)) ||
        !compiler_destination(
            &instruction[0].operands[0], OPERAND_TYPE_TEMP, projected, 16 << projection_lane) ||
        !compiler_scalar_source(&instruction[0].operands[1], OPERAND_TYPE_TEMP, clip, 1) ||
        !compiler_static_screen_scalar(&instruction[0].operands[2]) ||
        !compiler_destination(&pack->operands[0],
            OPERAND_TYPE_TEMP,
            work,
            projected_in_work ? (16 | 64) : (16 | 64 | 128)) ||
        !compiler_vector4_source(&pack->operands[1],
            OPERAND_TYPE_TEMP,
            clip,
            projected_in_work ? clip_xxwx : clip_xxwy) ||
        !compiler_screen_literal4(&pack->operands[2], projected_in_work ? half2 : half3) ||
        !compiler_destination(&add->operands[0], OPERAND_TYPE_TEMP, packed_result, 16 | 32) ||
        !compiler_scalar_source(&add->operands[1], OPERAND_TYPE_TEMP, work, 2) ||
        !compiler_vector4_source(&add->operands[2], OPERAND_TYPE_TEMP, work, work_xwxx) ||
        (!split &&
            (!compiler_destination(&tail[0].operands[0], OPERAND_TYPE_TEMP, work, 16 << eye_lane) ||
                !compiler_static_screen_scalar(&tail[0].operands[1])))) {
        return false;
    }
    if (projected_in_work &&
        (!compiler_instruction_shape(instruction + 1, USIL_OP_MUL, 3) ||
            !compiler_destination(&instruction[1].operands[0], OPERAND_TYPE_TEMP, work, 128) ||
            !compiler_scalar_source(&instruction[1].operands[1], OPERAND_TYPE_TEMP, projected, 0) ||
            !compiler_half_scalar(&instruction[1].operands[2]) ||
            instruction[1].operands[2].imm_values[0] != 0x3f000000u)) {
        return false;
    }
    const DXBCOperand *offset = &offset_instruction->operands[2];
    const DXBCOperand *scale = &screen_instruction->operands[2];
    const int *offset_components = projected_in_work ? scale_zwzz : scale_zzwz;
    const int *offset_result = projected_in_work ? xyxx : work_yzyy;
    if (!compiler_destination(
            &offset_instruction->operands[0], OPERAND_TYPE_TEMP, offset_register, offset_mask) ||
        !compiler_scalar_source(&offset_instruction->operands[1], OPERAND_TYPE_TEMP, clip, 3) ||
        !compiler_screen_array_row(offset, index_register, eye_lane, offset_components) ||
        !compiler_destination(
            &screen_instruction->operands[0], OPERAND_TYPE_OUTPUT, output, 16 | 32) ||
        !compiler_vector4_source(
            &screen_instruction->operands[1], OPERAND_TYPE_TEMP, packed_result, xyxx) ||
        !compiler_screen_array_row(scale, index_register, eye_lane, xyxx) ||
        offset->register_index != scale->register_index ||
        offset->rel_offset0 != scale->rel_offset0 ||
        !compiler_vector4_source(
            &screen_instruction->operands[3], OPERAND_TYPE_TEMP, offset_register, offset_result) ||
        !compiler_destination(
            &copy_instruction->operands[0], OPERAND_TYPE_OUTPUT, output, 64 | 128) ||
        !compiler_vector4_source(
            &copy_instruction->operands[1], OPERAND_TYPE_TEMP, clip, clip_zzzw) ||
        (!split &&
            !compiler_temp_value_is_dead_in_linear_tail(
                program, start + instruction_count, clip, projected_in_work ? 0x03u : 0x0fu)) ||
        (split && !compiler_temp_value_is_dead_in_linear_tail(
                      program, start + instruction_count, projected, 0x03u)) ||
        !compiler_temp_value_is_dead_in_linear_tail(
            program, start + instruction_count, work, 0x0fu)) {
        return false;
    }
    return true;
}

bool hlsl_compiler_stereo_screen_position_matches(const USILProgram *program, int start) {
    return compiler_stereo_screen_position_matches(program, start, COMPILER_STEREO_PROJECTION_CLIP);
}

bool hlsl_compiler_scratch_stereo_screen_position_matches(const USILProgram *program, int start) {
    return compiler_stereo_screen_position_matches(program, start, COMPILER_STEREO_PROJECTION_WORK);
}

bool hlsl_compiler_split_stereo_screen_position_matches(const USILProgram *program, int start) {
    return compiler_stereo_screen_position_matches(
        program, start, COMPILER_STEREO_PROJECTION_SPLIT);
}

/* D3DCompiler lowers a two-component homogeneous projection into this exact
 * physical graph when the projection-scaled source lane is also consumed by
 * independent arithmetic:
 *
 *   mul clip.y, clip.y, projection
 *   mul packed.xzw, clip.xxwy, { .5, 0, .5, .5 }
 *   ... straight-line instructions independent of packed.x/z/w ...
 *   add output.zw, packed.z, packed.xw
 *
 * This is a compiler scheduling/lane-allocation normal form, not a shader or
 * helper-name heuristic.  Every token shape and every removed temporary lane
 * is proven before the inverse is admitted. */
static bool compiler_interleaved_projection_pack_matches(
    const USILProgram *program, int start,
    HLSLCompilerInterleavedProjectionPack *out_pack) {
    if (!program || !out_pack || start < 0 ||
        start + 3 >= program->instruction_count) {
        return false;
    }
    const USILInstruction *scale = &program->instructions[start];
    const USILInstruction *pack = scale + 1;
    if (!compiler_instruction_shape(scale, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(pack, USIL_OP_MUL, 3)) {
        return false;
    }
    const int clip_reg = scale->operands[0].register_index;
    const int packed_reg = pack->operands[0].register_index;
    const DXBCOperand *packed_source = &pack->operands[1];
    const DXBCOperand *half = &pack->operands[2];
    if (clip_reg < 0 || packed_reg < 0 || packed_reg == clip_reg ||
        !compiler_destination(&scale->operands[0], OPERAND_TYPE_TEMP,
                              clip_reg, 32) ||
        !compiler_scalar_source(&scale->operands[1], OPERAND_TYPE_TEMP,
                                clip_reg, 1) ||
        scale->operands[2].register_index < 0 ||
        !compiler_projection_scalar(&scale->operands[2]) ||
        !compiler_destination(&pack->operands[0], OPERAND_TYPE_TEMP,
                              packed_reg, 16 | 64 | 128) ||
        !compiler_plain_operand(packed_source) ||
        packed_source->type != OPERAND_TYPE_TEMP ||
        packed_source->register_index != clip_reg ||
        packed_source->swizzle_mode != 1 ||
        packed_source->swizzle[0] != 0 ||
        packed_source->swizzle[1] != 0 ||
        packed_source->swizzle[2] != 3 ||
        packed_source->swizzle[3] != 1 ||
        !compiler_plain_operand(half) ||
        half->type != OPERAND_TYPE_IMMEDIATE32 ||
        half->imm_value_count != 4 || half->immediate_word_count != 4 ||
        half->immediate_words[0] != 0x3f000000u ||
        half->immediate_words[1] != 0u ||
        half->immediate_words[2] != 0x3f000000u ||
        half->immediate_words[3] != 0x3f000000u) {
        return false;
    }

    const unsigned int packed_lanes = 0x0du;
    int add_instruction = -1;
    for (int candidate = start + 2;
         candidate < program->instruction_count; ++candidate) {
        const USILInstruction *instruction =
            &program->instructions[candidate];
        if (compiler_opcode_is_control_flow(instruction->opcode)) break;
        const DXBCOperand *offset =
            instruction->operand_count >= 3 ? &instruction->operands[2]
                                             : NULL;
        const int output_reg = instruction->operand_count >= 1
            ? instruction->operands[0].register_index : -1;
        if (candidate > start + 2 &&
            compiler_instruction_shape(instruction, USIL_OP_ADD, 3) &&
            output_reg >= 0 &&
            compiler_destination(&instruction->operands[0],
                                 OPERAND_TYPE_OUTPUT,
                                 output_reg,
                                 64 | 128) &&
            compiler_scalar_source(&instruction->operands[1],
                                   OPERAND_TYPE_TEMP, packed_reg, 2) &&
            compiler_plain_operand(offset) &&
            offset->type == OPERAND_TYPE_TEMP &&
            offset->register_index == packed_reg &&
            offset->swizzle_mode == 1 && offset->swizzle[0] == 0 &&
            offset->swizzle[1] == 0 && offset->swizzle[2] == 0 &&
            offset->swizzle[3] == 3) {
            add_instruction = candidate;
            break;
        }
        unsigned int reads = 0u;
        unsigned int writes = 0u;
        if (!compiler_instruction_temp_access_masks(
                program, instruction, packed_reg, &reads, &writes) ||
            ((reads | writes) & packed_lanes) != 0u) {
            return false;
        }
    }
    if (add_instruction < 0 ||
        !compiler_temp_value_is_dead_in_linear_tail(
            program, add_instruction + 1, packed_reg, packed_lanes)) {
        return false;
    }
    *out_pack = (HLSLCompilerInterleavedProjectionPack){
        .valid = true,
        .phase = 0,
        .scale_instruction = start,
        .pack_instruction = start + 1,
        .add_instruction = add_instruction};
    return true;
}

static bool replacement_instructions_available(
    const HLSLEmitterContext *ctx, const int *instructions, int count) {
    const HLSLCompilerModelProgram *model = &ctx->compiler_model;
    int instruction_count = ctx->program->instruction_count;
    for (int item = 0; item < count; item++) {
        int instruction = instructions[item];
        if (instruction < 0 || instruction >= instruction_count ||
            model->claim_owner[instruction] >= 0 ||
            (ctx->semantic_program.claim_owner &&
             ctx->semantic_program.claim_owner[instruction] >= 0)) {
            return false;
        }
    }
    return true;
}

static bool claim_replacement(HLSLEmitterContext *ctx, int trigger,
                              const int *instructions, int count,
                              bool suppress_claimed) {
    HLSLCompilerModelProgram *model = &ctx->compiler_model;
    if (!replacement_instructions_available(ctx, instructions, count)) {
        model->conflict_count++;
        return false;
    }
    int owner = model->replacement_count++;
    for (int item = 0; item < count; item++) {
        int instruction = instructions[item];
        model->claim_owner[instruction] = owner;
        if (suppress_claimed && instruction != trigger)
            ctx->skip_instruction[instruction] = true;
    }
    return true;
}

bool hlsl_compiler_reserve_region(HLSLEmitterContext *ctx, int first, int last) {
    enum { REGION_LIMIT = 64 };
    if (!ctx || !ctx->program || !ctx->skip_instruction || !ctx->compiler_model.claim_owner ||
        first < 0 || last < first || last >= ctx->program->instruction_count ||
        last - first >= REGION_LIMIT) {
        return false;
    }
    int instructions[REGION_LIMIT];
    const int count = last - first + 1;
    for (int item = 0; item < count; ++item) {
        instructions[item] = first + item;
    }
    if (!replacement_instructions_available(ctx, instructions, count)) {
        return false;
    }
    return claim_replacement(ctx, first, instructions, count, false);
}

bool hlsl_compiler_claim_region(HLSLEmitterContext *ctx, int first, int last) {
    if (!hlsl_compiler_reserve_region(ctx, first, last)) {
        return false;
    }
    for (int index = first + 1; index <= last; ++index) {
        ctx->skip_instruction[index] = true;
    }
    return true;
}

/* High-level mul(matrix, vector) is an exact inverse only for the ordinary
 * column-major float4x4 declaration that generated this physical row chain.
 * Serialized row-major shells and arrays have different source semantics and
 * must continue through the flat emitter. */
static const char *compiler_column_major_float4x4_identifier(
    const HLSLEmitterContext *ctx, int buffer, int first_row) {
    bool row_major = false;
    const char *name = hlsl_matrix_lift_identifier(ctx, buffer, first_row, &row_major);
    return row_major ? NULL : name;
}

static void register_split_matrix_transform_replacements(
    HLSLEmitterContext *ctx) {
    const int count = ctx->program->instruction_count;
    for (int clip = 0; clip + 11 < count; clip++) {
        HLSLCompilerSplitMatrixTransform transform;
        if (!compiler_split_matrix_transform_matches(
                ctx->program, clip, &transform)) {
            continue;
        }
        const char *object_matrix =
            compiler_column_major_float4x4_identifier(
                ctx, transform.object_matrix_buffer,
                transform.object_matrix_first_row);
        const char *clip_matrix =
            compiler_column_major_float4x4_identifier(
                ctx, transform.clip_matrix_buffer,
                transform.clip_matrix_first_row);
        if (!object_matrix || !clip_matrix ||
            strcmp(object_matrix, clip_matrix) == 0) {
            continue;
        }

        int clip_claimed[8];
        int world_claimed[4];
        for (int item = 0; item < 8; item++)
            clip_claimed[item] = clip + item;
        for (int item = 0; item < 4; item++)
            world_claimed[item] = transform.world_instruction + item;
        if (!replacement_instructions_available(ctx, clip_claimed, 8) ||
            !replacement_instructions_available(ctx, world_claimed, 4)) {
            continue;
        }
        if (!claim_replacement(ctx, clip, clip_claimed, 8, true) ||
            !claim_replacement(ctx, transform.world_instruction,
                               world_claimed, 4, true)) {
            continue;
        }
        ctx->compiler_model.split_matrix_transforms[clip] = transform;
        transform.phase = 1;
        ctx->compiler_model.split_matrix_transforms[
            transform.world_instruction] = transform;
        clip = transform.world_instruction + 3;
    }
}

static void register_tangent_frame_replacements(HLSLEmitterContext *ctx) {
    const int count = ctx->program->instruction_count;
    for (int start = 0; start + 19 < count; start++) {
        HLSLCompilerTangentFrame frame;
        if (!compiler_tangent_frame_matches(ctx->program, start, &frame))
            continue;
        int claimed[19];
        for (int item = 0; item < 19; item++) claimed[item] = start + item;
        if (!claim_replacement(ctx, start, claimed, 19, true)) continue;
        ctx->compiler_model.tangent_frames[start] = frame;
        start = frame.end_instruction;
    }
}

static void register_screen_position_replacements(HLSLEmitterContext *ctx) {
    const int count = ctx->program->instruction_count;
    for (int clip = 0; clip + 5 < count; clip++) {
        int screen = -1;
        int screen_count = 0;
        unsigned char pattern = HLSL_COMPILER_SCREEN_COMBINED;
        bool preserve_clip_storage = false;
        if (!compiler_screen_position_matches(
                ctx->program, clip, &screen, &screen_count, &pattern, &preserve_clip_storage))
            continue;
        if (preserve_clip_storage) {
            const DXBCOperand *destination = &ctx->program->instructions[clip].operands[0];
            const HLSLBackingStorage storage = compiler_screen_clip_storage(ctx, destination);
            if (storage != HLSL_BACKING_STORAGE_FLOAT && storage != HLSL_BACKING_STORAGE_UINT) {
                continue;
            }
        }
        int clip_claimed[2] = {clip, clip + 1};
        if (!replacement_instructions_available(ctx, clip_claimed, 2))
            continue;
        int screen_claimed[5];
        for (int item = 0; item < screen_count; item++)
            screen_claimed[item] = screen + item;
        if (!replacement_instructions_available(ctx, screen_claimed,
                                                screen_count))
            continue;
        bool consumers_available = true;
        const int clip_reg =
            ctx->program->instructions[clip].operands[0].register_index;
        for (int index = clip + 2; index < screen; index++) {
            if (!compiler_clip_output_copy_matches(
                    &ctx->program->instructions[index], clip_reg))
                continue;
            if (!replacement_instructions_available(ctx, &index, 1)) {
                consumers_available = false;
                break;
            }
        }
        if (!consumers_available) continue;
        if (!claim_replacement(ctx, clip, clip_claimed, 2, true) ||
            !claim_replacement(ctx, screen, screen_claimed, screen_count,
                               true))
            continue;
        ctx->compiler_model.screen_positions[clip] = (HLSLCompilerScreenPosition){.valid = true,
            .preserve_clip_storage = preserve_clip_storage,
            .phase = 0,
            .pattern = pattern,
            .clip_instruction = clip,
            .screen_instruction = screen,
            .screen_instruction_count = screen_count};
        ctx->compiler_model.screen_positions[screen] =
            (HLSLCompilerScreenPosition){
                .valid = true, .phase = 1, .pattern = pattern,
                .clip_instruction = clip,
                .screen_instruction = screen,
                .screen_instruction_count = screen_count};
        for (int index = clip + 2; index < screen; index++) {
            if (!compiler_clip_output_copy_matches(
                    &ctx->program->instructions[index], clip_reg))
                continue;
            if (!claim_replacement(ctx, index, &index, 1, true)) break;
            ctx->compiler_model.screen_positions[index] =
                (HLSLCompilerScreenPosition){
                    .valid = true, .phase = 2, .pattern = pattern,
                    .clip_instruction = clip,
                    .screen_instruction = screen,
                    .screen_instruction_count = screen_count};
        }
        clip = screen + screen_count - 1;
    }
}

static int dot_sum_scalar_destination_lane(const DXBCOperand *operand) {
    for (int lane = 0; lane < 4; ++lane) {
        if (operand->destination_mask == (16 << lane)) {
            return lane;
        }
    }
    return -1;
}

/* Three scalar sums share one four-lane input. The final DOT can overwrite
 * input.x after all three reads or use an independent W scratch. Its scalar
 * result is consumed before the next instruction. The first sum can use a
 * separate W scratch or be accumulated directly in result.x, with result.w
 * holding the second DOT. Vertex programs additionally admit two distinct
 * lanes of one independent scratch register, both dead after the group.
 * A Y/Z/W result may share its first two DOT writes; neither the second DOT
 * nor the final sum may destroy an earlier live result. Removed input and
 * scratch writes require dead lanes after the complete group.
 * Reconstruct the logical float3 directly, preserving each DOT/ADD operand
 * order and every value that remains live afterward. */
bool hlsl_compiler_dot_sum_triplet_matches(const USILProgram *program, int start) {
    static const int identity[4] = {0, 1, 2, 3};
    static const int dot_indices[3] = {0, 2, 3};
    static const int add_indices[3] = {1, 5, 4};
    if (!program || !program->instructions ||
        (program->program_type != DXBC_PROGRAM_TYPE_PIXEL &&
            program->program_type != DXBC_PROGRAM_TYPE_VERTEX) ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || start < 0 || program->instruction_count < 6 ||
        program->instruction_count > program->instruction_alloc ||
        start > program->instruction_count - 6) {
        return false;
    }
    const USILInstruction *instructions = program->instructions + start;
    for (int item = 0; item < 3; ++item) {
        if (!compiler_instruction_shape(instructions + dot_indices[item], USIL_OP_DP4, 3) ||
            !compiler_instruction_shape(instructions + add_indices[item], USIL_OP_ADD, 3)) {
            return false;
        }
    }
    const int scratch = instructions[0].operands[0].register_index;
    const int input = instructions[0].operands[2].register_index;
    const int result = instructions[1].operands[0].register_index;
    const int third_scratch = instructions[3].operands[0].register_index;
    const bool third_in_input = third_scratch == input;
    const bool first_in_result = scratch == result;
    const bool shared_vertex_scratch = program->program_type == DXBC_PROGRAM_TYPE_VERTEX &&
                                       third_scratch == scratch && scratch != result;
    const int result_lane = dot_sum_scalar_destination_lane(&instructions[1].operands[0]);
    const int first_lane = dot_sum_scalar_destination_lane(&instructions[0].operands[0]);
    const int second_lane = dot_sum_scalar_destination_lane(&instructions[2].operands[0]);
    const int third_lane = dot_sum_scalar_destination_lane(&instructions[3].operands[0]);
    const bool packed_vertex_sum = program->program_type == DXBC_PROGRAM_TYPE_VERTEX &&
                                   result_lane == 1 && first_in_result && third_in_input;
    const DXBCOperand *first_dot = &instructions[0].operands[1];
    const DXBCOperand *first_add = &instructions[1].operands[2];
    const int buffer = first_dot->register_index;
    const int dot_row = first_dot->rel_offset0;
    const int add_row = first_add->rel_offset0;
    if (scratch < 0 || input < 0 || result < 0 || scratch >= program->temp_count ||
        input >= program->temp_count || result >= program->temp_count || scratch == input ||
        input == result || third_scratch < 0 || third_scratch >= program->temp_count ||
        (!shared_vertex_scratch && !third_in_input &&
            (third_scratch == scratch || third_scratch == result)) ||
        (program->program_type == DXBC_PROGRAM_TYPE_VERTEX && !shared_vertex_scratch &&
            !packed_vertex_sum) ||
        (!packed_vertex_sum && result_lane != 0) ||
        (packed_vertex_sum && (first_lane < 0 || second_lane < 0 || third_lane < 0 ||
                                  second_lane == result_lane || second_lane == result_lane + 2)) ||
        (shared_vertex_scratch && (first_lane < 0 || third_lane < 0 || first_lane == third_lane)) ||
        buffer < 0 || dot_row < 0 || dot_row > INT_MAX - 2 || add_row < 0 ||
        add_row > INT_MAX - 2) {
        return false;
    }
    for (int item = 0; item < 6; ++item) {
        if ((shared_vertex_scratch || packed_vertex_sum) &&
            (instructions[item].condition_test != DXBC_INSTRUCTION_TEST_NONE ||
                instructions[item].has_texel_offset || instructions[item].resource_stride ||
                instructions[item].resource_dimension[0] || instructions[item].geometry_effect ||
                instructions[item].geometry_stream_id ||
                instructions[item].geometry_stream_explicit || instructions[item].sync_flags)) {
            return false;
        }
        if (packed_vertex_sum && (instructions[item].has_resource_dimension ||
                                     instructions[item].has_resource_return_types ||
                                     instructions[item].resource_info_return_type ||
                                     instructions[item].sample_info_return_type)) {
            return false;
        }
        for (int operand = 0; operand < 3; ++operand) {
            const DXBCOperand *value = &instructions[item].operands[operand];
            if ((shared_vertex_scratch || packed_vertex_sum) &&
                (value->extended_token_count || value->extended_tokens)) {
                return false;
            }
            if (value->type == OPERAND_TYPE_TEMP &&
                (value->register_index_dim != 1 || !value->index_has_immediate[0] ||
                    value->index_value_exceeds_int[0] || value->index_representations[0] != 0 ||
                    value->index_values[0] != (uint32_t)value->register_index ||
                    value->extended_token_count || value->extended_tokens)) {
                return false;
            }
        }
    }
    for (int item = 0; item < 3; ++item) {
        const USILInstruction *dot = instructions + dot_indices[item];
        const USILInstruction *add = instructions + add_indices[item];
        const DXBCOperand *row = &dot->operands[1];
        const DXBCOperand *offset = &add->operands[2];
        const int temporary = item == 2 ? third_scratch : scratch;
        int lane = (item == 2 && third_in_input) || (item == 0 && first_in_result) ? 0 : 3;
        if (packed_vertex_sum) {
            lane = item == 0 ? first_lane : item == 1 ? second_lane : third_lane;
        } else if (shared_vertex_scratch) {
            lane = item == 2 ? third_lane : first_lane;
        }
        if (!compiler_destination(&dot->operands[0], OPERAND_TYPE_TEMP, temporary, 16 << lane) ||
            !compiler_static_cbuffer_row4(row, buffer, dot_row + item, identity) ||
            row->index_representations[0] != 0 || row->index_representations[1] != 0 ||
            row->index_values[0] != (uint32_t)buffer ||
            row->index_values[1] != (uint32_t)(dot_row + item) || row->extended_token_count ||
            row->extended_tokens ||
            !compiler_vector4_source(&dot->operands[2], OPERAND_TYPE_TEMP, input, identity) ||
            !compiler_destination(
                &add->operands[0], OPERAND_TYPE_TEMP, result, 16 << (result_lane + item)) ||
            !compiler_scalar_source(&add->operands[1], OPERAND_TYPE_TEMP, temporary, lane) ||
            !compiler_static_screen_scalar(offset) || offset->register_index != buffer ||
            offset->rel_offset0 != add_row + item || offset->swizzle[0] != 3) {
            return false;
        }
    }
    if (packed_vertex_sum) {
        const unsigned result_lanes = 7u << result_lane;
        const unsigned removed_scratch = ((1u << first_lane) | (1u << second_lane)) & ~result_lanes;
        return (!removed_scratch || compiler_temp_value_is_dead_in_linear_tail(
                                        program, start + 6, scratch, removed_scratch)) &&
               compiler_temp_value_is_dead_in_linear_tail(
                   program, start + 6, third_scratch, 1u << third_lane);
    }
    if (shared_vertex_scratch) {
        return compiler_temp_value_is_dead_in_linear_tail(
            program, start + 6, scratch, (1u << first_lane) | (1u << third_lane));
    }
    return compiler_temp_value_is_dead_in_linear_tail(program, start + 6, scratch, 0x08u) &&
           compiler_temp_value_is_dead_in_linear_tail(
               program, start + 6, third_scratch, third_in_input ? 0x01u : 0x08u);
}

static void register_dot_sum_triplet_replacements(HLSLEmitterContext *ctx) {
    if (!ctx->has_int_temp || !ctx->has_ftoi_temp || !ctx->has_deferred_float ||
        !ctx->has_write_redirect) {
        return;
    }
    for (int start = 0; start < ctx->program->instruction_count; ++start) {
        if (!hlsl_compiler_dot_sum_triplet_matches(ctx->program, start)) {
            continue;
        }
        DXBCOperand destination = ctx->program->instructions[start + 1].operands[0];
        const int mask = destination.destination_mask * 7;
        destination.destination_mask = (uint8_t)mask;
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, &destination, mask, true);
        if (storage == HLSL_BACKING_STORAGE_MIXED || storage == HLSL_BACKING_STORAGE_INVALID) {
            continue;
        }
        int claimed[6];
        for (int item = 0; item < 6; ++item) {
            claimed[item] = start + item;
        }
        if (!replacement_instructions_available(ctx, claimed, 6) ||
            !claim_replacement(ctx, start, claimed, 6, true)) {
            continue;
        }
        ctx->compiler_model.dot_sum_triplets[start] = 1;
        start += 5;
    }
}

static bool compiler_graph_source_matches(const DXBCOperand *operand,
    const CompilerGraphSource *expected,
    const int *registers,
    int buffer,
    int coefficient_row,
    int offset_row) {
    if (!operand || operand->has_neg != expected->negate) {
        return false;
    }
    /* Parsed negation has one extended-operand modifier token. Admit only
     * that exact encoding; extra precision, chained extensions, and opaque
     * modifier bits cannot be discarded by the inverse. */
    if ((operand->extended_token_count || operand->extended_tokens) &&
        (!expected->negate || operand->extended_token_count != 1 || !operand->extended_tokens ||
            operand->extended_tokens[0] != 0x41u)) {
        return false;
    }
    DXBCOperand positive = *operand;
    positive.has_neg = false;
    if (!compiler_plain_operand(&positive)) {
        return false;
    }
    if (expected->kind == COMPILER_GRAPH_LITERAL) {
        if (expected->word_count == 4) {
            return compiler_screen_literal4(&positive, expected->words);
        }
        return positive.type == OPERAND_TYPE_IMMEDIATE32 && expected->word_count == 1 &&
               positive.imm_value_count == 1 && positive.immediate_word_count == 1 &&
               positive.imm_values[0] == expected->words[0] &&
               positive.immediate_words[0] == expected->words[0];
    }
    const bool scalar = expected->components[0] == expected->components[1] &&
                        expected->components[0] == expected->components[2] &&
                        expected->components[0] == expected->components[3];
    if (expected->kind == COMPILER_GRAPH_TEMP) {
        const int reg = registers[expected->role];
        if (positive.register_index_dim != 1 || !positive.index_has_immediate[0] ||
            positive.index_value_exceeds_int[0] || positive.index_representations[0] != 0 ||
            positive.index_values[0] != (uint32_t)reg) {
            return false;
        }
        return scalar ? compiler_scalar_source(
                            &positive, OPERAND_TYPE_TEMP, reg, expected->components[0])
                      : compiler_vector4_source(
                            &positive, OPERAND_TYPE_TEMP, reg, expected->components);
    }
    if (expected->kind != COMPILER_GRAPH_BUFFER_A && expected->kind != COMPILER_GRAPH_BUFFER_B) {
        return false;
    }
    const int row =
        (expected->kind == COMPILER_GRAPH_BUFFER_A ? coefficient_row : offset_row) + expected->role;
    if (positive.register_index != buffer || positive.rel_offset0 != row ||
        positive.register_index_dim != 2 || !positive.index_has_immediate[0] ||
        !positive.index_has_immediate[1] || positive.index_value_exceeds_int[0] ||
        positive.index_value_exceeds_int[1] || positive.index_representations[0] != 0 ||
        positive.index_representations[1] != 0 || positive.index_values[0] != (uint32_t)buffer ||
        positive.index_values[1] != (uint32_t)row) {
        return false;
    }
    return scalar ? compiler_static_screen_scalar(&positive) &&
                        positive.swizzle[0] == expected->components[0]
                  : compiler_static_cbuffer_row4(&positive, buffer, row, expected->components);
}

static bool compiler_named_temp_storage_ready(const HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->program->temp_count < 0 ||
        ctx->temp_state_count < ctx->program->temp_count || !ctx->has_int_temp ||
        !ctx->has_ftoi_temp || !ctx->has_deferred_float || !ctx->has_write_redirect) {
        return false;
    }
    for (int reg = 0; reg < ctx->program->temp_count; ++reg) {
        if (ctx->has_decomposition && ctx->has_decomposition[reg] && !ctx->decompositions) {
            return false;
        }
        for (int lane = 0; lane < 4; ++lane) {
            if ((ctx->has_ftoi_temp[reg][lane] && !ctx->ftoi_temps) ||
                (ctx->has_int_temp[reg][lane] && !ctx->int_temps) ||
                (ctx->has_write_redirect[reg][lane] &&
                    (!ctx->write_redirects || !ctx->write_redirect_storage)) ||
                (ctx->has_deferred_float[reg][lane] && !ctx->deferred_floats)) {
                return false;
            }
        }
    }
    return true;
}

typedef struct {
    int registers[COMPILER_TENT_REGISTER_COUNT];
    int buffer;
    int row;
    int texture;
    int sampler;
    char texture_fallback[32];
} CompilerTentBinding;

static bool compiler_tent_binding_source_matches(
    const DXBCOperand *operand, const CompilerGraphSource *expected, int reg) {
    const DXBCOperandType type =
        expected->kind == COMPILER_GRAPH_TEXTURE ? OPERAND_TYPE_RESOURCE : OPERAND_TYPE_SAMPLER;
    if (!compiler_plain_operand(operand) || operand->type != type ||
        operand->register_index != reg || operand->destination_mask ||
        operand->register_index_dim != 1 || !operand->index_has_immediate[0] ||
        operand->index_value_exceeds_int[0] || operand->index_representations[0] != 0 ||
        operand->index_values[0] != (uint32_t)reg || operand->extended_token_count ||
        operand->extended_tokens) {
        return false;
    }
    if (type == OPERAND_TYPE_RESOURCE) {
        return compiler_scalar_source(operand, type, reg, 0);
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (operand->swizzle[lane] != expected->components[lane]) {
            return false;
        }
    }
    return true;
}

/* A complete four-fetch comparison filter. The descriptor was generated from
 * the controlled source fixture; binding identities are independently rebased.
 * Resource reads stay explicit and ordered in the reconstructed function. */
static bool compiler_tent_filter_matches(
    const USILProgram *program, int start, CompilerTentBinding *out_binding) {
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        program->shader_model_major != 5 || program->shader_model_minor != 0 ||
        !program->has_stage_contract || !program->has_parsed_signature_authority ||
        !program->has_global_flags || program->global_flags != 1u ||
        program->instruction_count < COMPILER_TENT_INSTRUCTION_COUNT ||
        program->instruction_count > program->instruction_alloc || start < 0 ||
        start > program->instruction_count - COMPILER_TENT_INSTRUCTION_COUNT ||
        program->indexable_temp_count != 0 || !program->cbuffers || program->cbuffer_count < 1 ||
        program->cbuffer_count > program->cbuffer_alloc || !program->textures ||
        program->texture_count < 1 || program->texture_count > program->texture_alloc ||
        !program->samplers || program->sampler_count < 1 ||
        program->sampler_count > program->sampler_alloc) {
        return false;
    }
    const USILInstruction *instructions = program->instructions + start;
    CompilerTentBinding binding = {
        .registers = {instructions[0].operands[1].register_index,
            instructions[0].operands[0].register_index,
            instructions[3].operands[0].register_index,
            instructions[4].operands[0].register_index,
            instructions[7].operands[0].register_index,
            instructions[21].operands[0].register_index},
        .buffer = instructions[0].operands[2].register_index,
        .row = instructions[0].operands[2].rel_offset0,
        .texture = instructions[30].operands[2].register_index,
        .sampler = instructions[30].operands[3].register_index,
    };
    for (int role = 0; role < COMPILER_TENT_REGISTER_COUNT; ++role) {
        if (binding.registers[role] < 0 || binding.registers[role] >= program->temp_count) {
            return false;
        }
        for (int previous = 0; previous < role; ++previous) {
            if (binding.registers[role] == binding.registers[previous]) {
                return false;
            }
        }
    }
    if (binding.buffer < 0 || binding.buffer >= HLSL_SM5_CBUFFER_REGISTER_COUNT ||
        binding.row < 0 || binding.texture < 0 ||
        binding.texture >= HLSL_SM5_RESOURCE_REGISTER_COUNT || binding.sampler < 0 ||
        binding.sampler >= HLSL_SM5_SAMPLER_REGISTER_COUNT) {
        return false;
    }
    const int length = snprintf(
        binding.texture_fallback, sizeof(binding.texture_fallback), "t%d", binding.texture);
    if (length < 0 || (size_t)length >= sizeof(binding.texture_fallback)) {
        return false;
    }
    int buffers = 0;
    for (int index = 0; index < program->cbuffer_count; ++index) {
        const USILConstantBuffer *buffer = &program->cbuffers[index];
        if (buffer->reg_idx == binding.buffer) {
            if (buffer->size <= binding.row || buffer->dynamic_indexed) {
                return false;
            }
            ++buffers;
        }
    }
    int samplers = 0;
    for (int index = 0; index < program->sampler_count; ++index) {
        if (program->samplers[index].reg_idx == binding.sampler) {
            if (program->samplers[index].mode != 1u) {
                return false;
            }
            ++samplers;
        }
    }
    if (buffers != 1 || samplers != 1) {
        return false;
    }
    for (int index = 0; index < COMPILER_TENT_INSTRUCTION_COUNT; ++index) {
        const USILInstruction *instruction = instructions + index;
        const CompilerTentInstruction *expected = &COMPILER_TENT_GRAPH[index];
        const bool sample = expected->opcode == USIL_OP_SAMPLE_C_LZ;
        USILEffectFlags effects;
        const DXBCOperand *destination = &instruction->operands[0];
        const int result = binding.registers[expected->destination];
        if (!compiler_instruction_shape(
                instruction, expected->opcode, expected->source_count + 1) ||
            !usil_instruction_shape_valid(program, instruction) ||
            instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
            instruction->geometry_effect != USIL_GEOMETRY_EFFECT_NONE ||
            instruction->has_texel_offset || instruction->texel_offsets[0] ||
            instruction->texel_offsets[1] || instruction->texel_offsets[2] ||
            instruction->resource_stride || instruction->resource_info_return_type ||
            instruction->sample_info_return_type || instruction->sync_flags ||
            (!sample &&
                (instruction->has_resource_dimension || instruction->resource_dimension[0] ||
                    instruction->has_resource_return_types)) ||
            !usil_instruction_effects(program, instruction, &effects) ||
            effects != (sample ? USIL_EFFECT_RESOURCE_READ : USIL_EFFECT_NONE) ||
            !compiler_destination(destination, OPERAND_TYPE_TEMP, result, expected->mask) ||
            destination->register_index_dim != 1 || !destination->index_has_immediate[0] ||
            destination->index_value_exceeds_int[0] || destination->index_representations[0] != 0 ||
            destination->index_values[0] != (uint32_t)result || destination->extended_token_count ||
            destination->extended_tokens) {
            return false;
        }
        if (sample) {
            const USILTexture *texture = hlsl_instruction_texture(program, instruction, 2);
            if (!texture || strcmp(texture->dimension, "2d") || texture->sample_count ||
                texture->stride) {
                return false;
            }
            for (int lane = 0; lane < 4; ++lane) {
                if (texture->return_types[lane] != 5u) {
                    return false;
                }
            }
        }
        for (int operand = 0; operand < expected->source_count; ++operand) {
            const CompilerGraphSource *source = &expected->sources[operand];
            const DXBCOperand *actual = &instruction->operands[operand + 1];
            if (source->kind == COMPILER_GRAPH_TEXTURE || source->kind == COMPILER_GRAPH_SAMPLER) {
                const int reg =
                    source->kind == COMPILER_GRAPH_TEXTURE ? binding.texture : binding.sampler;
                if (!compiler_tent_binding_source_matches(actual, source, reg)) {
                    return false;
                }
            } else if (!compiler_graph_source_matches(actual,
                           source,
                           binding.registers,
                           binding.buffer,
                           binding.row,
                           binding.row)) {
                return false;
            }
        }
    }
    if (out_binding) {
        *out_binding = binding;
    }
    return true;
}

bool hlsl_compiler_tent_filter_matches(const USILProgram *program, int start) {
    return compiler_tent_filter_matches(program, start, NULL);
}

static bool compiler_tent_names_available(const HLSLEmitterContext *ctx,
    const CompilerTentBinding *binding,
    const char **texture,
    const char **sampler) {
    if (hlsl_local_identifier_conflicts(ctx, "dxbc_tent_weights") ||
        hlsl_local_identifier_conflicts(ctx, "dxbc_tent_filter") ||
        !resolve_srv_name_ctx(ctx, binding->texture, SERIALIZED_RESOURCE_TEXTURE, texture) ||
        !ctx->sampler_names[binding->sampler]) {
        return false;
    }
    if (!*texture) {
        *texture = binding->texture_fallback;
    }
    *sampler = ctx->sampler_names[binding->sampler];
    return true;
}

static void register_tent_filter_replacements(HLSLEmitterContext *ctx) {
    if (ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE || !ctx->skip_instruction || !ctx->loop_info ||
        !compiler_named_temp_storage_ready(ctx)) {
        return;
    }
    for (int start = 0; start <= ctx->program->instruction_count - COMPILER_TENT_INSTRUCTION_COUNT;
        ++start) {
        CompilerTentBinding binding;
        if (!compiler_tent_filter_matches(ctx->program, start, &binding)) {
            continue;
        }
        bool dead = true;
        for (int role = 0; dead && role < COMPILER_TENT_REGISTER_COUNT; ++role) {
            dead = hlsl_compiler_temp_lanes_dead_in_cfg(ctx,
                start + COMPILER_TENT_INSTRUCTION_COUNT,
                binding.registers[role],
                role == 0 ? 4u : 15u);
        }
        const char *texture = NULL;
        const char *sampler = NULL;
        if (!dead || !compiler_tent_names_available(ctx, &binding, &texture, &sampler)) {
            continue;
        }
        const DXBCOperand *destination = &ctx->program->instructions[start + 38].operands[0];
        const HLSLBackingStorage storage = hlsl_operand_backing_storage(ctx, destination, 32, true);
        if (storage == HLSL_BACKING_STORAGE_MIXED || storage == HLSL_BACKING_STORAGE_INVALID) {
            continue;
        }
        int claimed[COMPILER_TENT_INSTRUCTION_COUNT];
        for (int index = 0; index < COMPILER_TENT_INSTRUCTION_COUNT; ++index) {
            claimed[index] = start + index;
        }
        if (!replacement_instructions_available(ctx, claimed, COMPILER_TENT_INSTRUCTION_COUNT) ||
            !claim_replacement(ctx, start, claimed, COMPILER_TENT_INSTRUCTION_COUNT, true)) {
            continue;
        }
        ctx->compiler_model.tent_starts[start] = 1;
        start += COMPILER_TENT_INSTRUCTION_COUNT - 1;
    }
}

void emit_compiler_tent_helpers(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || !ctx->sb) {
        return;
    }
    bool needed = ctx->tent_filter_plan != NULL;
    for (int index = 0; ctx->compiler_model.tent_starts && index < ctx->program->instruction_count;
        ++index) {
        needed = needed || ctx->compiler_model.tent_starts[index] != 0;
    }
    if (!needed) {
        return;
    }
    sb_append(ctx->sb,
        "float4 dxbc_tent_weights(float offset) {\n"
        "    float square = (offset + 0.5f) * (offset + 0.5f);\n"
        "    float4 weights;\n"
        "    weights.x = 0.5f * square - offset;\n"
        "    weights.w = 0.5f * square;\n"
        "    weights.y = 1.0f - offset;\n"
        "    float left = min(offset, 0.0f);\n"
        "    weights.y -= left * left;\n"
        "    weights.z = 1.0f + offset;\n"
        "    float right = max(offset, 0.0f);\n"
        "    weights.z -= right * right;\n"
        "    return weights * 0.44444f;\n"
        "}\n"
        "float dxbc_tent_filter(float3 coordinate, float4 dimensions, Texture2D<float4> depth_texture, SamplerComparisonState depth_sampler) {\n"
        "    float2 texel = coordinate.xy * dimensions.zw;\n"
        "    float2 center = floor(texel + 0.5f);\n"
        "    float2 offset = texel - center;\n"
        "    float4 horizontal = dxbc_tent_weights(offset.x);\n"
        "    float4 vertical = dxbc_tent_weights(offset.y);\n"
        "    float2 horizontal_sum = horizontal.xz + horizontal.yw;\n"
        "    float2 vertical_sum = vertical.xz + vertical.yw;\n"
        "    float2 horizontal_offset = horizontal.yw / horizontal_sum + float2(-1.5f, 0.5f);\n"
        "    float2 vertical_offset = vertical.yw / vertical_sum + float2(-1.5f, 0.5f);\n"
        "    horizontal_offset *= dimensions.xx;\n"
        "    vertical_offset *= dimensions.yy;\n"
        "    float2 origin = center * dimensions.xy;\n"
        "    float result = horizontal_sum.x * vertical_sum.x * depth_texture.SampleCmpLevelZero(depth_sampler, origin + float2(horizontal_offset.x, vertical_offset.x), coordinate.z);\n"
        "    result += horizontal_sum.y * vertical_sum.x * depth_texture.SampleCmpLevelZero(depth_sampler, origin + float2(horizontal_offset.y, vertical_offset.x), coordinate.z);\n"
        "    result += horizontal_sum.x * vertical_sum.y * depth_texture.SampleCmpLevelZero(depth_sampler, origin + float2(horizontal_offset.x, vertical_offset.y), coordinate.z);\n"
        "    result += horizontal_sum.y * vertical_sum.y * depth_texture.SampleCmpLevelZero(depth_sampler, origin + float2(horizontal_offset.y, vertical_offset.y), coordinate.z);\n"
        "    return result;\n"
        "}\n"
        "\n");
}

bool emit_compiler_tent_filter(HLSLEmitterContext *ctx, int instruction) {
    if (!ctx || !ctx->program || !ctx->sb || instruction < 0 ||
        instruction >= ctx->program->instruction_count || !ctx->compiler_model.tent_starts ||
        !ctx->compiler_model.tent_starts[instruction]) {
        return false;
    }
    CompilerTentBinding binding;
    const char *texture = NULL;
    const char *sampler = NULL;
    if (!compiler_tent_filter_matches(ctx->program, instruction, &binding) ||
        !compiler_tent_names_available(ctx, &binding, &texture, &sampler)) {
        ctx->sb->failed = true;
        return true;
    }
    const USILInstruction *source = ctx->program->instructions + instruction;
    DXBCOperand coordinate = source[0].operands[1];
    coordinate.swizzle_mode = 1;
    static const uint8_t components[4] = {1, 2, 3, 1};
    memcpy(coordinate.swizzle, components, sizeof(components));
    DXBCOperand dimensions = source[0].operands[2];
    for (int lane = 0; lane < 4; ++lane) {
        dimensions.swizzle[lane] = (uint8_t)lane;
    }
    char coordinate_text[256];
    char dimensions_text[256];
    char destination[256];
    format_operand_hlsl(ctx,
        &coordinate,
        false,
        false,
        HLSL_XYZ_MASK,
        false,
        coordinate_text,
        sizeof(coordinate_text));
    format_operand_hlsl(ctx,
        &dimensions,
        false,
        false,
        HLSL_XYZW_MASK,
        false,
        dimensions_text,
        sizeof(dimensions_text));
    const DXBCOperand *result = &source[38].operands[0];
    format_native_dest_operand_hlsl(ctx, result, 32, false, destination, sizeof(destination));
    const HLSLBackingStorage storage = hlsl_operand_backing_storage(ctx, result, 32, true);
    if (storage == HLSL_BACKING_STORAGE_MIXED || storage == HLSL_BACKING_STORAGE_INVALID) {
        ctx->sb->failed = true;
    }
    if (ctx->sb->failed) {
        return true;
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                       : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                              : "";
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %sdxbc_tent_filter(%s, %s, %s, %s)%s;\n",
        destination,
        cast,
        coordinate_text,
        dimensions_text,
        texture,
        sampler,
        cast[0] ? ")" : "");
    return true;
}

/* Complete normal form of three channels, each evaluated with the common
 * direction and with zero direction. The twelve common setup operations stay
 * physical; only their consumers and overwritten scratch values are replaced.
 * Coefficient rows, register identities, and all literal bits come from the
 * decoded graph, without uniform-name or shader-identity heuristics. */
static bool compiler_lobe_response_matches(
    const USILProgram *program, int start, int out_registers[5]) {
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || start < 0 || program->instruction_count < 84 ||
        program->instruction_count > program->instruction_alloc ||
        start > program->instruction_count - 84) {
        return false;
    }
    const USILInstruction *instructions = program->instructions + start;
    const int registers[5] = {instructions[0].operands[0].register_index,
        instructions[2].operands[0].register_index,
        instructions[14].operands[0].register_index,
        instructions[17].operands[0].register_index,
        instructions[36].operands[0].register_index};
    for (int item = 0; item < 5; ++item) {
        if (registers[item] < 0 || registers[item] >= program->temp_count) {
            return false;
        }
        for (int previous = 0; previous < item; ++previous) {
            if (registers[item] == registers[previous]) {
                return false;
            }
        }
    }
    const int buffer = instructions[0].operands[1].register_index;
    const int coefficient_row = instructions[0].operands[1].rel_offset0;
    const int offset_row = instructions[14].operands[1].rel_offset0;
    if (buffer < 0 || coefficient_row < 0 || coefficient_row > INT_MAX - 2 || offset_row < 0 ||
        offset_row > INT_MAX - 2) {
        return false;
    }
    if (!program->cbuffers || program->cbuffer_count < 1 ||
        program->cbuffer_count > program->cbuffer_alloc) {
        return false;
    }
    const USILConstantBuffer *declaration = NULL;
    for (int item = 0; item < program->cbuffer_count; ++item) {
        if (program->cbuffers[item].reg_idx == buffer) {
            if (declaration) {
                return false;
            }
            declaration = &program->cbuffers[item];
        }
    }
    if (!declaration || declaration->size <= coefficient_row + 2 ||
        declaration->size <= offset_row + 2) {
        return false;
    }
    for (int item = 0; item < 84; ++item) {
        const CompilerLobeInstruction *expected = &COMPILER_LOBE_GRAPH[item];
        USILInstruction plain = instructions[item];
        plain.saturate = false;
        const DXBCOperand *destination = &plain.operands[0];
        const int reg = registers[expected->destination];
        if (instructions[item].saturate != expected->saturate ||
            !compiler_instruction_shape(&plain, expected->opcode, expected->source_count + 1) ||
            !compiler_destination(destination, OPERAND_TYPE_TEMP, reg, expected->mask) ||
            destination->register_index_dim != 1 || !destination->index_has_immediate[0] ||
            destination->index_value_exceeds_int[0] || destination->index_representations[0] != 0 ||
            destination->index_values[0] != (uint32_t)reg || destination->extended_token_count ||
            destination->extended_tokens) {
            return false;
        }
        for (int operand = 0; operand < expected->source_count; ++operand) {
            if (!compiler_graph_source_matches(&plain.operands[operand + 1],
                    &expected->sources[operand],
                    registers,
                    buffer,
                    coefficient_row,
                    offset_row)) {
                return false;
            }
        }
    }
    if (!compiler_temp_value_is_dead_in_linear_tail(
            program, start + 84, registers[COMPILER_LOBE_WORK], 0x08u) ||
        !compiler_temp_value_is_dead_in_linear_tail(
            program, start + 84, registers[COMPILER_LOBE_STRENGTH], 0x0fu) ||
        !compiler_temp_value_is_dead_in_linear_tail(
            program, start + 84, registers[COMPILER_LOBE_RESPONSES], 0x08u) ||
        !compiler_temp_value_is_dead_in_linear_tail(
            program, start + 84, registers[COMPILER_LOBE_SCRATCH], 0x0fu)) {
        return false;
    }
    if (out_registers) {
        memcpy(out_registers, registers, sizeof(registers));
    }
    return true;
}

bool hlsl_compiler_lobe_response_matches(const USILProgram *program, int instruction) {
    return compiler_lobe_response_matches(program, instruction, NULL);
}

static void register_lobe_response_replacements(HLSLEmitterContext *ctx) {
    static const char *names[] = {"dxbc_lobe_energy",
        "dxbc_lobe_half",
        "dxbc_lobe_length",
        "dxbc_lobe_angle",
        "dxbc_lobe_exponent",
        "dxbc_lobe_base"};
    if (ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE || !ctx->skip_instruction || !ctx->loop_info ||
        !ctx->has_int_temp || !ctx->has_ftoi_temp || !ctx->has_deferred_float ||
        !ctx->has_write_redirect) {
        return;
    }
    for (int start = 0; start < ctx->program->instruction_count; ++start) {
        if (!compiler_lobe_response_matches(ctx->program, start, NULL)) {
            continue;
        }
        bool names_available = compiler_named_temp_storage_ready(ctx);
        for (size_t item = 0; names_available && item < sizeof(names) / sizeof(names[0]); ++item) {
            if (hlsl_local_identifier_conflicts(ctx, names[item])) {
                names_available = false;
            }
        }
        if (!names_available) {
            continue;
        }
        static const int result_instructions[6] = {34, 35, 58, 59, 82, 83};
        bool storage_valid = true;
        for (int item = 0; item < 6; ++item) {
            const DXBCOperand *output =
                &ctx->program->instructions[start + result_instructions[item]].operands[0];
            const HLSLBackingStorage storage =
                hlsl_operand_backing_storage(ctx, output, output->destination_mask, true);
            if (storage == HLSL_BACKING_STORAGE_INVALID || storage == HLSL_BACKING_STORAGE_MIXED) {
                storage_valid = false;
            }
        }
        int claimed[84];
        for (int item = 0; item < 84; ++item) {
            claimed[item] = start + item;
        }
        const int trigger = start + 21;
        if (!storage_valid || !replacement_instructions_available(ctx, claimed, 84) ||
            !claim_replacement(ctx, trigger, claimed, 84, false)) {
            continue;
        }
        for (int item = 0; item < 84; ++item) {
            const bool common = (item >= 5 && item <= 9) || (item >= 14 && item <= 20);
            if (!common && item != 21) {
                ctx->skip_instruction[start + item] = true;
            }
        }
        ctx->compiler_model.lobe_starts[trigger] = start + 1;
        start += 83;
    }
}

static void register_screen_projection_replacements(HLSLEmitterContext *ctx) {
    const int count = ctx->program->instruction_count;
    for (int start = 0; start < count; ++start) {
        int instruction_count = 7;
        HLSLCompilerScreenProjection position = {0};
        const char *prefix = "dxbc_stereo_projection_";
        if (!hlsl_compiler_stereo_screen_position_matches(ctx->program, start)) {
            if (hlsl_compiler_scratch_stereo_screen_position_matches(ctx->program, start)) {
                position.kind = HLSL_COMPILER_SCREEN_PROJECTION_STEREO_SCRATCH;
                instruction_count = 8;
                prefix = "dxbc_stereo_scratch_projection_";
            } else if (hlsl_compiler_split_stereo_screen_position_matches(ctx->program, start)) {
                position.kind = HLSL_COMPILER_SCREEN_PROJECTION_STEREO_SPLIT;
                instruction_count = 7;
                prefix = "dxbc_stereo_split_projection_";
            } else if (hlsl_compiler_paired_screen_position_matches(ctx->program, start)) {
                position.kind = HLSL_COMPILER_SCREEN_PROJECTION_PAIRED;
                instruction_count = 5;
                prefix = "dxbc_paired_projection_";
            } else if (hlsl_compiler_paired_stereo_screen_position_matches(ctx->program, start)) {
                position.kind = HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO;
                instruction_count = 9;
                prefix = "dxbc_paired_stereo_projection_";
            } else if (hlsl_compiler_aliased_stereo_screen_position_matches(ctx->program, start)) {
                position.kind = HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO_ALIASED;
                instruction_count = 9;
                prefix = "dxbc_paired_stereo_alias_";
            } else if (hlsl_compiler_single_screen_position_matches(ctx, start)) {
                position.kind = HLSL_COMPILER_SCREEN_PROJECTION_SINGLE_HALF;
                instruction_count = 4;
                prefix = "dxbc_half_projection_";
            } else {
                continue;
            }
        }
        const int written =
            snprintf(position.local_name, sizeof(position.local_name), "%s%d", prefix, start);
        if (written < 0 || (size_t)written >= sizeof(position.local_name) ||
            hlsl_local_identifier_conflicts(ctx, position.local_name)) {
            continue;
        }
        int claimed[9];
        for (int item = 0; item < instruction_count; ++item) {
            claimed[item] = start + item;
        }
        if (!replacement_instructions_available(ctx, claimed, instruction_count) ||
            !claim_replacement(ctx, start, claimed, instruction_count, true)) {
            continue;
        }
        position.valid = true;
        ctx->compiler_model.screen_projections[start] = position;
        start += instruction_count - 1;
    }
}

static void register_interleaved_paired_screen_replacements(HLSLEmitterContext *ctx) {
    for (int start = 0; start < ctx->program->instruction_count; ++start) {
        int projection = -1;
        int prefix_count = 2;
        int projection_count = 3;
        const char *prefix = "dxbc_paired_projection_split_";
        HLSLCompilerScreenProjectionKind kind = HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_INTERLEAVED;
        if (!hlsl_compiler_interleaved_paired_screen_position_matches(
                ctx->program, start, &projection)) {
            if (!hlsl_compiler_interleaved_stereo_screen_position_matches(
                    ctx->program, start, &projection)) {
                continue;
            }
            prefix_count = 5;
            projection_count = 4;
            prefix = "dxbc_paired_stereo_split_";
            kind = HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO_INTERLEAVED;
        }
        HLSLCompilerScreenProjection position = {
            .kind = kind, .projection_instruction = projection};
        const int written =
            snprintf(position.local_name, sizeof(position.local_name), "%s%d", prefix, start);
        if (written < 0 || (size_t)written >= sizeof(position.local_name) ||
            hlsl_local_identifier_conflicts(ctx, position.local_name)) {
            continue;
        }
        int claimed[9];
        for (int item = 0; item < prefix_count; ++item) {
            claimed[item] = start + item;
        }
        for (int item = 0; item < projection_count; ++item) {
            claimed[prefix_count + item] = projection + item;
        }
        const int claimed_count = prefix_count + projection_count;
        if (!replacement_instructions_available(ctx, claimed, claimed_count) ||
            !claim_replacement(ctx, start, claimed, claimed_count, true)) {
            continue;
        }
        position.valid = true;
        ctx->compiler_model.screen_projections[start] = position;
        start = projection + projection_count - 1;
    }
}

static void register_interleaved_projection_pack_replacements(
    HLSLEmitterContext *ctx) {
    const int count = ctx->program->instruction_count;
    for (int start = 0; start + 3 < count; ++start) {
        HLSLCompilerInterleavedProjectionPack pack;
        if (!compiler_interleaved_projection_pack_matches(
                ctx->program, start, &pack)) {
            continue;
        }
        int claimed[3] = {pack.scale_instruction, pack.pack_instruction,
                          pack.add_instruction};
        if (!claim_replacement(ctx, start, claimed, 3, true)) continue;
        ctx->compiler_model.interleaved_projection_packs[start] = pack;
        pack.phase = 1;
        ctx->compiler_model.interleaved_projection_packs[
            pack.pack_instruction] = pack;
        ctx->compiler_model.interleaved_projection_packs[
            pack.add_instruction] = pack;
    }
}

static void register_instruction_replacements(HLSLEmitterContext *ctx) {
    int count = ctx->program->instruction_count;
    if (ctx->emit_mode == HLSL_EMIT_MODE_RECOMPILE && !ctx->use_uint_temps &&
        hlsl_compiler_sampled_color_output_matches(ctx->program)) {
        const int trigger = ctx->program->instruction_count - 3;
        const int claimed[2] = {trigger, trigger + 1};
        ctx->compiler_model.sampled_color_output =
            claim_replacement(ctx, trigger, claimed, 2, true);
    }
    register_tent_filter_replacements(ctx);
    register_lobe_response_replacements(ctx);
    register_dot_sum_triplet_replacements(ctx);
    register_split_matrix_transform_replacements(ctx);
    register_tangent_frame_replacements(ctx);
    register_screen_position_replacements(ctx);
    register_screen_projection_replacements(ctx);
    register_interleaved_paired_screen_replacements(ctx);
    register_interleaved_projection_pack_replacements(ctx);
    for (int index = 0; index < count; index++) {
        if (ctx->compiler_model.claim_owner[index] >= 0) continue;
        if (ctx->modulo_divisor && ctx->modulo_divisor[index] > 0) {
            int claimed[] = {index, index + 1, index + 2, index + 3,
                             index + 4};
            claim_replacement(ctx, index, claimed, 5, true);
        }
        const LoopOptimizationInfo *loop =
            ctx->loop_info ? &ctx->loop_info[index] : NULL;
        if (loop && loop->is_optimized) {
            int claimed[4] = {index, loop->comparison_inst_idx,
                              loop->breakc_inst_idx, loop->inc_inst_idx};
            int claim_count = loop->inc_inst_idx >= 0 ? 4 : 3;
            claim_replacement(ctx, index, claimed, claim_count, true);
        }
        if (ctx->cross_info && ctx->cross_info[index].is_cross_mad) {
            int claimed[] = {ctx->cross_info[index].source_instruction,
                             index};
            claim_replacement(ctx, index, claimed, 2, false);
        }
    }
}

static bool is_written_by_previous(const USILInstruction *previous,
                                   const DXBCOperand *operand) {
    if (!previous || !operand || previous->operand_count < 1 ||
        (previous->operands[0].type != OPERAND_TYPE_TEMP &&
         previous->operands[0].type != OPERAND_TYPE_INDEXABLE_TEMP) ||
        previous->operands[0].type != operand->type ||
        previous->operands[0].register_index != operand->register_index) {
        return false;
    }
    int write_mask = previous->operands[0].destination_mask;
    int read_mask = 0;
    if (operand->swizzle_mode == 2) {
        read_mask = 1 << operand->swizzle[0];
    } else if (operand->swizzle_mode == 1) {
        for (int component = 0; component < 4; component++)
            read_mask |= 1 << operand->swizzle[component];
    } else {
        read_mask = 15;
    }
    int write_bits = 0;
    for (int component = 0; component < 4; component++)
        if (write_mask & (16 << component)) write_bits |= 1 << component;
    return (write_bits & read_mask) != 0;
}

/* Normalizing the first cross operand and copying it to an output creates
 * another scheduling boundary. Keep the precise four-instruction prefix;
 * unrelated definitions or intervening work do not establish this inverse. */
static bool compiler_cross_normalization_copy_matches(
    const USILProgram *program, int index, int normal_register) {
    static const int xyz[3] = {0, 1, 2};
    if (program->program_type != DXBC_PROGRAM_TYPE_VERTEX ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || index < 4) {
        return false;
    }
    const USILInstruction *prefix = program->instructions + index - 4;
    const int output = prefix[3].operands[0].register_index;
    return output >= 0 && compiler_instruction_shape(&prefix[0], USIL_OP_DP3, 3) &&
           compiler_destination(&prefix[0].operands[0], OPERAND_TYPE_TEMP, normal_register, 128) &&
           compiler_vector_source(
               &prefix[0].operands[1], OPERAND_TYPE_TEMP, normal_register, xyz) &&
           compiler_vector_source(
               &prefix[0].operands[2], OPERAND_TYPE_TEMP, normal_register, xyz) &&
           compiler_instruction_shape(&prefix[1], USIL_OP_RSQ, 2) &&
           compiler_destination(&prefix[1].operands[0], OPERAND_TYPE_TEMP, normal_register, 128) &&
           compiler_scalar_source(&prefix[1].operands[1], OPERAND_TYPE_TEMP, normal_register, 3) &&
           compiler_instruction_shape(&prefix[2], USIL_OP_MUL, 3) &&
           compiler_destination(
               &prefix[2].operands[0], OPERAND_TYPE_TEMP, normal_register, HLSL_XYZ_MASK) &&
           compiler_scalar_source(&prefix[2].operands[1], OPERAND_TYPE_TEMP, normal_register, 3) &&
           compiler_vector_source(
               &prefix[2].operands[2], OPERAND_TYPE_TEMP, normal_register, xyz) &&
           compiler_instruction_shape(&prefix[3], USIL_OP_MOV, 2) &&
           compiler_destination(
               &prefix[3].operands[0], OPERAND_TYPE_OUTPUT, output, HLSL_XYZ_MASK) &&
           compiler_vector_source(&prefix[3].operands[1], OPERAND_TYPE_TEMP, normal_register, xyz);
}

/* Exact two-instruction cross-product lowering for the operand-order corner
 * where the immediately scheduled definition is the second MUL source.
 * D3DCompiler performs commutative canonicalization after scheduling that
 * dependent subtree, so spelling the dependent source first is required to
 * serialize the decoded source order. */
static bool compiler_cross_product_mul_reverses_source(
    const USILProgram *program, int index) {
    static const int yzx[3] = {1, 2, 0};
    static const int zxy[3] = {2, 0, 1};
    static const int identity[3] = {0, 1, 2};
    if (!program || !program->instructions || index < 1 || program->instruction_count < 2 ||
        index > program->instruction_count - 2) {
        return false;
    }
    const USILInstruction *previous = &program->instructions[index - 1];
    const USILInstruction *mul = &program->instructions[index];
    const USILInstruction *mad = &program->instructions[index + 1];
    if (!compiler_instruction_shape(mul, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(mad, USIL_OP_MAD, 4)) {
        return false;
    }
    const int scratch_reg = mul->operands[0].register_index;
    const int left_reg = mul->operands[1].register_index;
    const int dependent_reg = mul->operands[2].register_index;
    if (scratch_reg < 0 || left_reg < 0 || dependent_reg < 0 ||
        scratch_reg == left_reg || scratch_reg == dependent_reg ||
        left_reg == dependent_reg ||
        !compiler_destination(&mul->operands[0], OPERAND_TYPE_TEMP,
                              scratch_reg, HLSL_XYZ_MASK) ||
        !compiler_vector_source(&mul->operands[1], OPERAND_TYPE_TEMP,
                                left_reg, yzx) ||
        !compiler_vector_source(&mul->operands[2], OPERAND_TYPE_TEMP,
                                dependent_reg, zxy) ||
        !compiler_destination(&mad->operands[0], OPERAND_TYPE_TEMP,
                              left_reg, HLSL_XYZ_MASK) ||
        !compiler_vector_source(&mad->operands[1], OPERAND_TYPE_TEMP,
                                dependent_reg, yzx) ||
        !compiler_vector_source(&mad->operands[2], OPERAND_TYPE_TEMP,
                                left_reg, zxy) ||
        !compiler_negated_vector_source(&mad->operands[3],
                                        OPERAND_TYPE_TEMP, scratch_reg,
                                        identity)) {
        return false;
    }
    if (compiler_cross_normalization_copy_matches(program, index, left_reg)) {
        return true;
    }
    unsigned int dependent_reads = 0u;
    unsigned int dependent_writes = 0u;
    unsigned int left_reads = 0u;
    unsigned int left_writes = 0u;
    return compiler_instruction_temp_access_masks(
               program, previous, dependent_reg, &dependent_reads,
               &dependent_writes) &&
           compiler_instruction_temp_access_masks(
               program, previous, left_reg, &left_reads, &left_writes) &&
           dependent_writes == 0x07u && left_writes == 0u &&
           is_written_by_previous(previous, &mul->operands[2]) &&
           !is_written_by_previous(previous, &mul->operands[1]);
}

bool hlsl_compiler_cross_product_mul_reverses_source(
    const USILProgram *program, int instruction) {
    return compiler_cross_product_mul_reverses_source(program, instruction);
}

static bool is_commutative(USILOpcode opcode) {
    switch (opcode) {
        case USIL_OP_ADD:
        case USIL_OP_IADD:
        case USIL_OP_MUL:
        case USIL_OP_IMUL:
        case USIL_OP_MAX:
        case USIL_OP_MIN:
        case USIL_OP_IMAX:
        case USIL_OP_IMIN:
        case USIL_OP_UMAX:
        case USIL_OP_UMIN:
        case USIL_OP_AND:
        case USIL_OP_OR:
        case USIL_OP_XOR:
        case USIL_OP_EQ:
        case USIL_OP_NE:
        case USIL_OP_IEQ:
        case USIL_OP_INE:
            return true;
        default:
            return false;
    }
}

/* Selected-compiler candidate inverse for a full-width static patch-point
 * difference. Negation in the first decoded ADD source needs the positive
 * source first in HLSL. This preserves the two owned operands and sign bits;
 * the exact compiler transaction remains the acceptance authority. */
static bool compiler_domain_point_add_reverses_source(
    const USILProgram *program, const USILInstruction *instruction) {
    if (!program || !program->has_stage_contract ||
        !program->has_parsed_signature_authority ||
        !compiler_instruction_shape(instruction, USIL_OP_ADD, 3) ||
        instruction->operands[0].destination_mask != HLSL_XYZW_MASK ||
        (instruction->operands[0].type != OPERAND_TYPE_TEMP &&
         instruction->operands[0].type != OPERAND_TYPE_OUTPUT) ||
        program->tessellation.input_control_point_count < 1 ||
        program->tessellation.input_control_point_count > 32)
        return false;
    const DXBCOperand *negative = &instruction->operands[1];
    const DXBCOperand *positive = &instruction->operands[2];
    if (!negative->has_neg || negative->has_abs ||
        positive->has_neg || positive->has_abs ||
        negative->swizzle_mode != 1 || positive->swizzle_mode != 1 ||
        negative->register_index == positive->register_index)
        return false;
    for (unsigned lane = 0; lane < 4; ++lane)
        if (negative->swizzle[lane] != lane || positive->swizzle[lane] != lane)
            return false;
    const DXBCSignatureElement *left =
        hlsl_high_level_domain_point_signature(program, negative);
    const DXBCSignatureElement *right =
        hlsl_high_level_domain_point_signature(program, positive);
    return left && left == right && left->component_type == 3 &&
           left->mask == 15 && !left->min_precision;
}

static bool base_binary_order(const USILInstruction *inst,
                              const USILInstruction *previous) {
    if (!is_commutative(inst->opcode) || inst->operand_count < 3) return false;
    bool literal0 = inst->operands[1].type == OPERAND_TYPE_IMMEDIATE32;
    bool literal1 = inst->operands[2].type == OPERAND_TYPE_IMMEDIATE32;
    if (literal0 || literal1) {
        if (inst->opcode == USIL_OP_EQ || inst->opcode == USIL_OP_IEQ ||
            inst->opcode == USIL_OP_NE || inst->opcode == USIL_OP_INE)
            return literal0;
        return false;
    }
    bool scalar0 = is_replicate_swizzle(&inst->operands[1]);
    bool scalar1 = is_replicate_swizzle(&inst->operands[2]);
    if (scalar0 != scalar1) return true;
    bool temp0 = inst->operands[1].type == OPERAND_TYPE_TEMP ||
                 inst->operands[1].type == OPERAND_TYPE_INDEXABLE_TEMP;
    bool temp1 = inst->operands[2].type == OPERAND_TYPE_TEMP ||
                 inst->operands[2].type == OPERAND_TYPE_INDEXABLE_TEMP;
    if (inst->opcode == USIL_OP_MUL && temp0 && temp1 &&
        inst->operands[1].type == inst->operands[2].type &&
        inst->operands[1].register_index == inst->operands[2].register_index) {
        /* Component order alone is not authoritative when one lane was
         * produced by the immediately preceding instruction.  D3DCompiler's
         * expression scheduler treats that lane as the dependent subtree and
         * applies its commutative-source canonicalization after scheduling.
         * Preserve that exact local dependency before falling back to the
         * stable component-order rule. */
        bool dependency0 =
            is_written_by_previous(previous, &inst->operands[1]);
        bool dependency1 =
            is_written_by_previous(previous, &inst->operands[2]);
        if (dependency0 != dependency1) return true;
        return is_non_canonical_add(&inst->operands[1],
                                    &inst->operands[2]);
    }
    /* Controlled products and full-width extrema require component ordering
     * before the non-contiguous-lane fallback for one input register.
     * This compiler inverse is an empirical candidate spelling, not a proof
     * that arbitrary FP operations commute. Full-container equality is still
     * required before accepting any reconstructed production result. */
    if (inst->opcode == USIL_OP_MUL &&
        inst->operands[0].destination_mask == 0xf0 && !inst->precise_mask && !inst->saturate &&
        inst->operands[1].type == OPERAND_TYPE_INPUT &&
        inst->operands[2].type == OPERAND_TYPE_INPUT &&
        inst->operands[1].register_index == inst->operands[2].register_index &&
        !inst->operands[1].min_precision && !inst->operands[2].min_precision &&
        !inst->operands[1].rel_op0 && !inst->operands[2].rel_op0 &&
        !inst->operands[1].rel_op1 && !inst->operands[2].rel_op1 &&
        !inst->operands[1].rel_op2 && !inst->operands[2].rel_op2 &&
        ((inst->operands[1].has_abs || inst->operands[1].has_neg) !=
         (inst->operands[2].has_abs || inst->operands[2].has_neg)))
        return true;
    if ((inst->opcode == USIL_OP_MUL ||
         ((inst->opcode == USIL_OP_MIN || inst->opcode == USIL_OP_MAX) &&
          inst->operands[0].destination_mask == 0xf0)) &&
        inst->operands[1].type == OPERAND_TYPE_INPUT &&
        inst->operands[2].type == OPERAND_TYPE_INPUT &&
        inst->operands[1].register_index == inst->operands[2].register_index &&
        compiler_plain_operand(&inst->operands[1]) &&
        compiler_plain_operand(&inst->operands[2]) && !inst->precise_mask)
        return is_non_canonical_add(&inst->operands[1], &inst->operands[2]);
    int write_mask = inst->operands[0].destination_mask;
    if (has_non_contiguous_swizzle(&inst->operands[1], write_mask) ||
        has_non_contiguous_swizzle(&inst->operands[2], write_mask))
        return false;
    bool destination_temp = inst->operands[0].type == OPERAND_TYPE_TEMP ||
                            inst->operands[0].type == OPERAND_TYPE_INDEXABLE_TEMP;
    if (destination_temp && temp0 && temp1) {
        if (inst->operands[1].register_index ==
            inst->operands[0].register_index)
            return true;
        if (inst->operands[2].register_index ==
            inst->operands[0].register_index) {
            bool dependency0 =
                is_written_by_previous(previous, &inst->operands[1]);
            bool dependency1 =
                is_written_by_previous(previous, &inst->operands[2]);
            if (dependency0 != dependency1) return true;
            return inst->opcode == USIL_OP_ADD;
        }
    }
    bool dependency0 = is_written_by_previous(previous, &inst->operands[1]);
    bool dependency1 = is_written_by_previous(previous, &inst->operands[2]);
    if (dependency0 != dependency1) return true;
    return is_non_canonical_add(&inst->operands[1], &inst->operands[2]);
}

/* A scalar product feeding both coarse derivatives needs the reversed source
 * spelling before FXC assigns the shared product's value identity. Later MAD
 * uses of that product otherwise inherit the opposite serialized order. */
static bool compiler_derivative_product_order(
    const USILProgram *program, int index, int derivative_offset) {
    if (!program || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        program->shader_model_major != 5 || program->shader_model_minor != 0 || index < 0 ||
        derivative_offset < 1 || derivative_offset > 2 ||
        index > program->instruction_count - derivative_offset - 3) {
        return false;
    }
    const USILInstruction *product = &program->instructions[index];
    const USILInstruction *dx = product + derivative_offset;
    const USILInstruction *dy = dx + 1;
    const USILInstruction *sum = dy + 1;
    if (!compiler_instruction_shape(product, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(dx, USIL_OP_DERIV_RTX_COARSE, 2) ||
        !compiler_instruction_shape(dy, USIL_OP_DERIV_RTY_COARSE, 2) ||
        !compiler_instruction_shape(sum, USIL_OP_ADD, 3) ||
        !compiler_plain_operand(&product->operands[0]) ||
        product->operands[0].type != OPERAND_TYPE_TEMP ||
        get_mask_component_count(product->operands[0].destination_mask) != 1 ||
        !compiler_plain_operand(&product->operands[1]) ||
        !compiler_plain_operand(&product->operands[2]) ||
        product->operands[1].type != OPERAND_TYPE_TEMP ||
        product->operands[2].type != OPERAND_TYPE_TEMP ||
        !is_replicate_swizzle(&product->operands[1]) ||
        !is_replicate_swizzle(&product->operands[2])) {
        return false;
    }
    int product_lane = 0;
    while (!(product->operands[0].destination_mask & (16 << product_lane))) {
        ++product_lane;
    }
    const int product_reg = product->operands[0].register_index;
    for (int axis = 0; axis < 2; ++axis) {
        const USILInstruction *derivative = axis ? dy : dx;
        if (!compiler_plain_operand(&derivative->operands[0]) ||
            derivative->operands[0].type != OPERAND_TYPE_TEMP ||
            get_mask_component_count(derivative->operands[0].destination_mask) != 1 ||
            !compiler_scalar_source(
                &derivative->operands[1], OPERAND_TYPE_TEMP, product_reg, product_lane)) {
            return false;
        }
    }
    if (dx->operands[0].register_index == product_reg &&
        (dx->operands[0].destination_mask & (16 << product_lane))) {
        return false;
    }
    if (!compiler_plain_operand(&sum->operands[0]) || sum->operands[0].type != OPERAND_TYPE_TEMP ||
        get_mask_component_count(sum->operands[0].destination_mask) != 1) {
        return false;
    }
    bool sum_matches = false;
    /* Keep the adjacent-product inverse's established ordering restriction.
     * The threshold candidate preserves either decoded coarse-gradient sum. */
    const int sum_orders = derivative_offset == 2 ? 2 : 1;
    for (int order = 0; order < sum_orders; ++order) {
        bool matches = true;
        for (int axis = 0; axis < 2; ++axis) {
            const DXBCOperand *destination = &((axis ^ order) ? dx : dy)->operands[0];
            DXBCOperand source = sum->operands[axis + 1];
            if (!source.has_abs) {
                matches = false;
                break;
            }
            source.has_abs = false;
            if (!compiler_plain_operand(&source) || source.type != OPERAND_TYPE_TEMP ||
                source.register_index != destination->register_index ||
                !is_replicate_swizzle(&source) ||
                destination->destination_mask != (16 << source.swizzle[0])) {
                matches = false;
                break;
            }
        }
        sum_matches |= matches;
    }
    return sum_matches && (dx->operands[0].register_index != dy->operands[0].register_index ||
                              dx->operands[0].destination_mask != dy->operands[0].destination_mask);
}

static bool compiler_derivative_product_reverses_source(const USILProgram *program, int index) {
    return compiler_derivative_product_order(program, index, 1);
}

static int compiler_nearest_temp_write(const USILProgram *program, int before, int reg, int lane) {
    const int start = before > 16 ? before - 16 : 0;
    for (int index = before - 1; index >= start; --index) {
        const USILInstruction *instruction = &program->instructions[index];
        unsigned int reads = 0;
        unsigned int writes = 0;
        if (compiler_opcode_is_control_flow(instruction->opcode) ||
            !compiler_instruction_temp_access_masks(program, instruction, reg, &reads, &writes)) {
            return -1;
        }
        if (writes & (1u << lane)) {
            return index;
        }
    }
    return -1;
}

static bool compiler_static_register_operand(
    const USILProgram *program, const DXBCOperand *operand) {
    const int limit = operand->type == OPERAND_TYPE_TEMP ? program->temp_count : 32;
    return (operand->type == OPERAND_TYPE_TEMP || operand->type == OPERAND_TYPE_OUTPUT) &&
           operand->register_index >= 0 && operand->register_index < limit &&
           operand->register_index_dim == 1 && operand->index_has_immediate[0] &&
           !operand->index_value_exceeds_int[0] && operand->index_representations[0] == 0 &&
           operand->index_values[0] == (uint32_t)operand->register_index && !operand->rel_op0 &&
           !operand->rel_op1 && !operand->rel_op2 && !operand->min_precision;
}

/* A preserved displaced Y lane feeds a three-component position sum. FXC's
 * low-level expression spelling reverses this decoded source order; keep a
 * candidate inverse only for the complete parsed length/displacement graph.
 * Recompiling and comparing the full container remains mandatory. */
bool hlsl_compiler_displacement_add_reverses_source(const HLSLEmitterContext *ctx, int index) {
    if (!ctx || !ctx->program || !ctx->ssa.operand_ssa_vars || !ctx->ssa.ssa_var_defs ||
        !ctx->cfg.instruction_block) {
        return false;
    }
    const USILProgram *program = ctx->program;
    if ((ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE && ctx->emit_mode != HLSL_EMIT_MODE_READABLE) ||
        !program->instructions || !program->cbuffers || program->cbuffer_count <= 0 ||
        program->cbuffer_alloc < program->cbuffer_count ||
        program->instruction_alloc < program->instruction_count ||
        program->program_type != DXBC_PROGRAM_TYPE_VERTEX || !program->has_stage_contract ||
        !program->has_parsed_signature_authority || program->shader_model_minor ||
        ((program->shader_model_major != 4 || strcmp(program->shader_type_model, "vs_4_0")) &&
            (program->shader_model_major != 5 || strcmp(program->shader_type_model, "vs_5_0"))) ||
        index < 3 || index >= program->instruction_count ||
        ctx->cfg.instruction_count != program->instruction_count ||
        ctx->ssa.instruction_count != program->instruction_count) {
        return false;
    }
    const USILInstruction *code = &program->instructions[index - 3];
    if (!compiler_instruction_shape(code, USIL_OP_DP3, 3) ||
        !compiler_instruction_shape(code + 1, USIL_OP_SQRT, 2) ||
        !compiler_instruction_shape(code + 2, USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(code + 3, USIL_OP_ADD, 3)) {
        return false;
    }
    const int offset = code[3].operands[1].register_index;
    const int origin = code[3].operands[2].register_index;
    const int radial = code[0].operands[0].register_index;
    const int result = code[3].operands[0].register_index;
    const int radial_mask = code[0].operands[0].destination_mask;
    if (offset == origin || offset == radial || result == offset || result == origin ||
        radial_mask != 128 || ctx->cfg.instruction_block[index] >= ctx->cfg.block_count) {
        return false;
    }
    static const int identity[3] = {0, 1, 2};
    static const int displaced[3] = {0, 3, 2};
    for (int item = 0; item < 4; ++item) {
        if (ctx->cfg.instruction_block[index - 3 + item] != ctx->cfg.instruction_block[index] ||
            ctx->cfg.instruction_block[index] < 0) {
            return false;
        }
        for (int operand = 0; operand < code[item].operand_count; ++operand) {
            const DXBCOperand *value = &code[item].operands[operand];
            if (item == 2 && operand == 1) {
                continue;
            }
            if (!compiler_static_register_operand(program, value) ||
                !compiler_plain_operand(value) || value->extended_token_count ||
                value->extended_tokens) {
                return false;
            }
        }
    }
    const DXBCOperand *coefficient = &code[2].operands[1];
    if (coefficient->type != OPERAND_TYPE_CONSTANT_BUFFER || !coefficient->has_neg ||
        coefficient->has_abs || coefficient->min_precision || coefficient->rel_op0 ||
        coefficient->rel_op1 || coefficient->rel_op2 || coefficient->extended_token_count != 1 ||
        !coefficient->extended_tokens || coefficient->extended_tokens[0] != UINT32_C(0x41) ||
        coefficient->register_index_dim != 2 || !coefficient->index_has_immediate[0] ||
        !coefficient->index_has_immediate[1] || coefficient->index_representations[0] ||
        coefficient->index_representations[1] || coefficient->index_value_exceeds_int[0] ||
        coefficient->index_value_exceeds_int[1] || !is_replicate_swizzle(coefficient) ||
        coefficient->register_index < 0 ||
        coefficient->register_index >= HLSL_SM5_CBUFFER_REGISTER_COUNT ||
        coefficient->index_values[0] != (unsigned)coefficient->register_index ||
        coefficient->index_values[1] > INT_MAX ||
        coefficient->rel_offset0 != (int)coefficient->index_values[1]) {
        return false;
    }
    bool declared_coefficient = false;
    for (int buffer = 0; buffer < program->cbuffer_count; ++buffer) {
        const USILConstantBuffer *declaration = &program->cbuffers[buffer];
        if (declaration->reg_idx == coefficient->register_index) {
            if (declared_coefficient || declaration->size <= 0 ||
                coefficient->index_values[1] >= (unsigned)declaration->size) {
                return false;
            }
            declared_coefficient = true;
        }
    }
    if (!declared_coefficient) {
        return false;
    }
    return compiler_destination(&code[0].operands[0], OPERAND_TYPE_TEMP, radial, 128) &&
           compiler_vector_source(&code[0].operands[1], OPERAND_TYPE_TEMP, offset, identity) &&
           compiler_vector_source(&code[0].operands[2], OPERAND_TYPE_TEMP, offset, identity) &&
           compiler_destination(&code[1].operands[0], OPERAND_TYPE_TEMP, radial, 128) &&
           compiler_scalar_source(&code[1].operands[1], OPERAND_TYPE_TEMP, radial, 3) &&
           compiler_destination(&code[2].operands[0], OPERAND_TYPE_TEMP, offset, 128) &&
           compiler_scalar_source(&code[2].operands[2], OPERAND_TYPE_TEMP, radial, 3) &&
           compiler_scalar_source(&code[2].operands[3], OPERAND_TYPE_TEMP, offset, 1) &&
           compiler_destination(&code[3].operands[0],
               OPERAND_TYPE_TEMP,
               code[3].operands[0].register_index,
               HLSL_XYZ_MASK) &&
           compiler_vector_source(&code[3].operands[1], OPERAND_TYPE_TEMP, offset, displaced) &&
           compiler_vector_source(&code[3].operands[2], OPERAND_TYPE_TEMP, origin, identity) &&
           hlsl_operand_definition(ctx, index - 2, 1, 3) == index - 3 &&
           hlsl_operand_definition(ctx, index - 1, 2, 3) == index - 2 &&
           hlsl_operand_definition(ctx, index, 1, 1) == index - 1;
}

static bool compiler_finite_color_literal(const DXBCOperand *operand) {
    if (!compiler_screen_literal4(operand, operand->imm_values) || operand->imm_values[3] != 0) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        if ((operand->imm_values[lane] & 0x7f800000u) == 0x7f800000u) {
            return false;
        }
    }
    return true;
}

/* Keeping the complete color tuple in one expression prevents FXC from
 * folding sampled color contributions into a rounded coefficient.
 * Own both terminal writes: a later alpha overwrite would undo that boundary.
 * The contiguous sample tail defines every consumed color lane. Earlier work,
 * including conditional returns, stays outside the replacement's ownership. */
bool hlsl_compiler_sampled_color_output_matches(const USILProgram *program) {
    static const int xyzx[4] = {0, 1, 2, 0};
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || program->instruction_count < 4 ||
        program->instruction_alloc < program->instruction_count || program->output_count != 1 ||
        !program->outputs || program->outputs[0].component_type != 3 ||
        program->outputs[0].mask != 15 || program->outputs[0].stream_index != 0) {
        return false;
    }
    const int color_index = program->instruction_count - 3;
    const USILInstruction *color = program->instructions + color_index;
    int sample_index = color_index - 1;
    if (program->instructions[sample_index].opcode == USIL_OP_MUL) {
        --sample_index;
    }
    if (sample_index < 0) {
        return false;
    }
    const USILInstruction *sample = program->instructions + sample_index;
    const USILInstruction *alpha = color + 1;
    if (!compiler_instruction_shape(sample, USIL_OP_SAMPLE, 4) ||
        !compiler_instruction_shape(color, USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(alpha, USIL_OP_MOV, 2) ||
        !compiler_instruction_shape(color + 2, USIL_OP_RET, 0)) {
        return false;
    }
    const int reg = sample->operands[0].register_index;
    const int output = color->operands[0].register_index;
    const int bias = color->operands[3].register_index;
    if (color_index - sample_index == 2) {
        const USILInstruction *residual = sample + 1;
        if (!compiler_instruction_shape(residual, USIL_OP_MUL, 3) || reg == bias ||
            !compiler_destination(&residual->operands[0], OPERAND_TYPE_TEMP, bias, HLSL_XYZ_MASK) ||
            !compiler_vector4_source(&residual->operands[1], OPERAND_TYPE_TEMP, reg, xyzx) ||
            !compiler_finite_color_literal(&residual->operands[2])) {
            return false;
        }
    } else if (bias != reg) {
        return false;
    }
    if (output < 0 || (uint32_t)output != program->outputs[0].register_id ||
        !compiler_destination(&sample->operands[0], OPERAND_TYPE_TEMP, reg, HLSL_XYZ_MASK) ||
        !compiler_destination(&color->operands[0], OPERAND_TYPE_OUTPUT, output, HLSL_XYZ_MASK) ||
        !compiler_vector4_source(&color->operands[1], OPERAND_TYPE_TEMP, reg, xyzx) ||
        !compiler_vector4_source(&color->operands[3], OPERAND_TYPE_TEMP, bias, xyzx) ||
        !compiler_finite_color_literal(&color->operands[2]) ||
        !compiler_destination(&alpha->operands[0], OPERAND_TYPE_OUTPUT, output, 128) ||
        !compiler_plain_operand(&alpha->operands[1]) ||
        alpha->operands[1].type != OPERAND_TYPE_IMMEDIATE32 ||
        alpha->operands[1].imm_value_count != 1 || alpha->operands[1].immediate_word_count != 1 ||
        alpha->operands[1].imm_values[0] != 0x3f800000u ||
        alpha->operands[1].immediate_words[0] != 0x3f800000u ||
        alpha->operands[1].extended_token_count || alpha->operands[1].extended_tokens) {
        return false;
    }
    for (int index = sample_index; index < program->instruction_count - 1; ++index) {
        const USILInstruction *instruction = program->instructions + index;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            const DXBCOperand *value = &instruction->operands[operand];
            if (!compiler_plain_operand(value) || value->extended_token_count ||
                value->extended_tokens) {
                return false;
            }
            if ((value->type == OPERAND_TYPE_TEMP || value->type == OPERAND_TYPE_OUTPUT) &&
                !compiler_static_register_operand(program, value)) {
                return false;
            }
        }
    }
    return true;
}

bool emit_compiler_sampled_color_output(HLSLEmitterContext *ctx, int instruction) {
    if (!ctx || !ctx->compiler_model.sampled_color_output ||
        instruction != ctx->program->instruction_count - 3) {
        return false;
    }
    const USILInstruction *color = ctx->program->instructions + instruction;
    DXBCOperand destination = color->operands[0];
    destination.destination_mask = HLSL_XYZW_MASK;
    StringBuilder target;
    StringBuilder value;
    StringBuilder factor;
    StringBuilder bias;
    sb_init(&target);
    sb_init(&value);
    sb_init(&factor);
    sb_init(&bias);
    const bool formatted =
        format_dest_operand_hlsl_sb(
            ctx, &destination, false, false, HLSL_XYZW_MASK, false, &target) &&
        format_operand_hlsl_sb(
            ctx, &color->operands[1], false, false, HLSL_XYZ_MASK, false, &value) &&
        format_operand_hlsl_sb(
            ctx, &color->operands[2], false, false, HLSL_XYZ_MASK, false, &factor) &&
        format_operand_hlsl_sb(ctx, &color->operands[3], false, false, HLSL_XYZ_MASK, false, &bias);
    if (formatted) {
        sb_append_spaces(ctx->sb, ctx->indent);
        if (color->operands[1].register_index == color->operands[3].register_index) {
            sb_appendf(ctx->sb,
                "%s = float4(%s, 1.0f) + float4(%s * %s, 0.0f);\n",
                target.buf,
                bias.buf,
                value.buf,
                factor.buf);
        } else {
            /* The alpha-bearing product remains the MAD; putting alpha on
             * its residual instead would exchange the two color scales. */
            sb_appendf(ctx->sb,
                "%s = float4(%s * %s, 1.0f) + float4(%s, 0.0f);\n",
                target.buf,
                value.buf,
                factor.buf,
                bias.buf);
        }
    } else {
        ctx->sb->failed = true;
        hlsl_emit_fail_instruction(
            ctx, HLSL_EMIT_STATUS_UNSUPPORTED, HLSL_EMIT_REASON_LOWERING_FAILED, instruction, -1);
    }
    sb_free(&bias);
    sb_free(&factor);
    sb_free(&value);
    sb_free(&target);
    return true;
}

/* A scalar source type boundary can keep the half scale ahead of a shared
 * coarse-gradient product. Retain every decoded operation and destination;
 * this spelling is a candidate, not evidence of the original source precision. */
bool hlsl_compiler_half_gradient_boundary_matches(const USILProgram *program, int index) {
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        program->shader_model_major != 5 || program->shader_model_minor != 0 ||
        program->instruction_count < 5 || program->instruction_count > program->instruction_alloc ||
        index < 0 || index > program->instruction_count - 5) {
        return false;
    }
    const USILInstruction *scale = &program->instructions[index];
    const DXBCOperand *destination = &scale->operands[0];
    if (!compiler_instruction_shape(scale, USIL_OP_MUL, 3) ||
        !compiler_static_register_operand(program, destination) ||
        destination->type != OPERAND_TYPE_TEMP || !compiler_plain_operand(destination) ||
        (destination->destination_mask & ~HLSL_XYZW_MASK) ||
        get_mask_component_count(destination->destination_mask) != 1 ||
        !compiler_half_scalar(&scale->operands[2]) ||
        scale->operands[2].imm_values[0] != 0x3f000000u ||
        scale->operands[2].extended_token_count || scale->operands[2].extended_tokens) {
        return false;
    }
    const int reg = destination->register_index;
    int lane = 0;
    while (!(destination->destination_mask & (16 << lane))) {
        ++lane;
    }
    if (!compiler_scalar_source(&scale->operands[1], OPERAND_TYPE_TEMP, reg, lane)) {
        return false;
    }
    for (int operand = 0; operand < 2; ++operand) {
        const DXBCOperand *value = &scale->operands[operand];
        if (!compiler_static_register_operand(program, value) || value->extended_token_count ||
            value->extended_tokens) {
            return false;
        }
    }
    int product_index = index + 1;
    if (!compiler_derivative_product_reverses_source(program, product_index)) {
        /* Permit one independent, effect-free color multiplication between the
         * scale and gradient. Its inputs may share the register's other lanes. */
        const USILInstruction *gap = &program->instructions[product_index];
        unsigned int reads = 0;
        unsigned int writes = 0;
        if (product_index > program->instruction_count - 5 ||
            !compiler_instruction_shape(gap, USIL_OP_MUL, 3) ||
            !compiler_instruction_temp_access_masks(program, gap, reg, &reads, &writes) ||
            ((reads | writes) & (1u << lane))) {
            return false;
        }
        for (int operand = 0; operand < 3; ++operand) {
            const DXBCOperand *value = &gap->operands[operand];
            if (operand && compiler_screen_literal4(value, value->imm_values) &&
                !value->extended_token_count && !value->extended_tokens) {
                continue;
            }
            if (!compiler_plain_operand(value) || value->type != OPERAND_TYPE_TEMP ||
                !compiler_static_register_operand(program, value) || value->extended_token_count ||
                value->extended_tokens) {
                return false;
            }
        }
        ++product_index;
        if (!compiler_derivative_product_reverses_source(program, product_index)) {
            return false;
        }
    }
    const USILInstruction *product = &program->instructions[product_index];
    bool consumes_scale = false;
    for (int operand = 1; operand < 3; ++operand) {
        consumes_scale |=
            compiler_scalar_source(&product->operands[operand], OPERAND_TYPE_TEMP, reg, lane);
    }
    if (!consumes_scale ||
        compiler_nearest_temp_write(program, product_index, reg, lane) != index) {
        return false;
    }
    for (int item = 0; item < 4; ++item) {
        for (int operand = 0; operand < product[item].operand_count; ++operand) {
            const DXBCOperand *value = &product[item].operands[operand];
            const bool absolute = item == 3 && operand > 0;
            if (value->type != OPERAND_TYPE_TEMP ||
                !compiler_static_register_operand(program, value) || value->has_abs != absolute ||
                value->has_neg ||
                (!operand &&
                    ((value->destination_mask & ~HLSL_XYZW_MASK) || !value->destination_mask))) {
                return false;
            }
            if ((value->extended_token_count || value->extended_tokens) &&
                (!absolute || value->extended_token_count != 1 || !value->extended_tokens ||
                    value->extended_tokens[0] != 0x81u)) {
                return false;
            }
        }
    }
    return true;
}

/* Packed smoothstep tails can have independent arithmetic scheduled between
 * their square, linear factor and product. Prove each selected lane's nearest
 * definitions, including that both factors consume the same pre-square value. */
static bool compiler_vector_cubic_reverses_source(const USILProgram *program, int index) {
    if (!program || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || index < 0 || index >= program->instruction_count) {
        return false;
    }
    const USILInstruction *product = &program->instructions[index];
    if (!compiler_instruction_shape(product, USIL_OP_MUL, 3) ||
        get_mask_component_count(product->operands[0].destination_mask) < 2 ||
        !compiler_plain_operand(&product->operands[0]) ||
        !compiler_plain_operand(&product->operands[1]) ||
        !compiler_plain_operand(&product->operands[2]) ||
        product->operands[0].type != OPERAND_TYPE_TEMP ||
        product->operands[1].type != OPERAND_TYPE_TEMP ||
        product->operands[2].type != OPERAND_TYPE_TEMP) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (!(product->operands[0].destination_mask & (16 << lane))) {
            continue;
        }
        const int square_lane = usil_operand_source_component(&product->operands[1], lane);
        const int linear_lane = usil_operand_source_component(&product->operands[2], lane);
        if (square_lane < 0 || linear_lane < 0) {
            return false;
        }
        const int square_index = compiler_nearest_temp_write(
            program, index, product->operands[1].register_index, square_lane);
        const int linear_index = compiler_nearest_temp_write(
            program, index, product->operands[2].register_index, linear_lane);
        if (linear_index < 0 || square_index <= linear_index) {
            return false;
        }
        const USILInstruction *square = &program->instructions[square_index];
        const USILInstruction *linear = &program->instructions[linear_index];
        if (!compiler_instruction_shape(square, USIL_OP_MUL, 3) ||
            !compiler_instruction_shape(linear, USIL_OP_MAD, 4) ||
            !compiler_plain_operand(&square->operands[1]) ||
            square->operands[1].type != OPERAND_TYPE_TEMP ||
            !compiler_plain_operand(&linear->operands[1]) ||
            linear->operands[1].type != OPERAND_TYPE_TEMP) {
            return false;
        }
        const int value_reg = square->operands[1].register_index;
        const int value_lane = usil_operand_source_component(&square->operands[1], square_lane);
        if (value_lane < 0 || !compiler_plain_operand(&square->operands[2]) ||
            square->operands[2].type != OPERAND_TYPE_TEMP ||
            square->operands[2].register_index != value_reg ||
            usil_operand_source_component(&square->operands[2], square_lane) != value_lane ||
            linear->operands[1].register_index != value_reg ||
            usil_operand_source_component(&linear->operands[1], linear_lane) != value_lane ||
            compiler_nearest_temp_write(program, square_index, value_reg, value_lane) !=
                compiler_nearest_temp_write(program, linear_index, value_reg, value_lane)) {
            return false;
        }
        for (int operand = 2; operand < 4; ++operand) {
            const DXBCOperand *literal = &linear->operands[operand];
            if (!compiler_plain_operand(literal) || literal->type != OPERAND_TYPE_IMMEDIATE32 ||
                literal->imm_value_count != 4 || literal->immediate_word_count != 4 ||
                literal->imm_values[linear_lane] != (operand == 2 ? 0xc0000000u : 0x40400000u) ||
                literal->immediate_words[linear_lane] != literal->imm_values[linear_lane]) {
                return false;
            }
        }
    }
    return true;
}

/* The shared product can also feed an intervening threshold MAD. Its scalar
 * result stays live for the derivatives while the MAD overwrites an input.
 * Preserve this local source spelling without moving or eliminating any op. */
bool hlsl_compiler_threshold_derivative_product_preserves_source(
    const USILProgram *program, int index) {
    if (!program || !program->instructions || !program->has_stage_contract ||
        !program->has_parsed_signature_authority ||
        program->instruction_count > program->instruction_alloc ||
        program->instruction_count < 5 || index < 0 || index > program->instruction_count - 5) {
        return false;
    }
    const USILInstruction *product = &program->instructions[index];
    const USILInstruction *threshold = product + 1;
    if (!compiler_instruction_shape(product, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(threshold, USIL_OP_MAD, 4) ||
        product->operands[1].register_index == product->operands[2].register_index ||
        (threshold->operands[0].destination_mask & ~HLSL_XYZW_MASK) ||
        get_mask_component_count(threshold->operands[0].destination_mask) != 1) {
        return false;
    }
    for (int item = 0; item < 5; ++item) {
        if (!usil_instruction_shape_valid(program, product + item)) {
            return false;
        }
    }
    if (!compiler_derivative_product_order(program, index, 2)) {
        return false;
    }
    const DXBCOperand *destination = &threshold->operands[0];
    if (destination->register_index == product->operands[0].register_index &&
        (destination->destination_mask & product->operands[0].destination_mask)) {
        return false;
    }
    bool overwrites_input = false;
    for (int operand = 0; operand < 3; ++operand) {
        const DXBCOperand *value = &threshold->operands[operand];
        if (value->type != OPERAND_TYPE_TEMP || !compiler_static_register_operand(program, value) ||
            !hlsl_scalar_modifier(value, 0)) {
            return false;
        }
        if (operand) {
            const DXBCOperand *factor = &product->operands[operand];
            const int component = usil_operand_source_component(factor, 0);
            if (!compiler_static_register_operand(program, factor) ||
                !hlsl_scalar_modifier(factor, 0) ||
                !compiler_scalar_source(
                    value, OPERAND_TYPE_TEMP, factor->register_index, component)) {
                return false;
            }
            overwrites_input |= destination->register_index == factor->register_index &&
                                destination->destination_mask == (16 << component);
        }
    }
    const DXBCOperand *literal = &threshold->operands[3];
    return overwrites_input && literal->type == OPERAND_TYPE_IMMEDIATE32 &&
           literal->register_index_dim == 0 && literal->imm_value_count == 1 &&
           literal->immediate_word_count == 1 && hlsl_scalar_modifier(literal, 0) &&
           literal->imm_values[0] == literal->immediate_words[0] &&
           (literal->imm_values[0] & UINT32_C(0x7f800000)) != UINT32_C(0x7f800000);
}

/* A scalar and its three-channel carrier can share one packed register.
 * For the closed subtract/blend/product sequence, FXC schedules the blended
 * operand first before canonicalizing MUL. Preserve that candidate spelling
 * even when the other operand has a gap in its physical component tuple. */
static bool compiler_packed_blend_product_reverses_source(const USILProgram *program, int index) {
    static const int xyz[3] = {0, 1, 2};
    if (!program || !program->instructions || !program->has_stage_contract ||
        !program->has_parsed_signature_authority ||
        program->program_type != DXBC_PROGRAM_TYPE_PIXEL || program->shader_model_major != 5 ||
        program->shader_model_minor != 0 ||
        program->instruction_count > program->instruction_alloc || index < 2 ||
        index >= program->instruction_count) {
        return false;
    }
    const USILInstruction *difference = &program->instructions[index - 2];
    const USILInstruction *blend = difference + 1;
    const USILInstruction *product = difference + 2;
    if (!compiler_instruction_shape(difference, USIL_OP_ADD, 3) ||
        !compiler_instruction_shape(blend, USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(product, USIL_OP_MUL, 3)) {
        return false;
    }
    for (int item = 0; item < 3; ++item) {
        const USILInstruction *instruction = difference + item;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            const DXBCOperand *value = &instruction->operands[operand];
            const unsigned modifier = item == 0 && operand == 1 ? 1u : 0u;
            if (value->type != OPERAND_TYPE_TEMP ||
                !compiler_static_register_operand(program, value) ||
                !hlsl_scalar_modifier(value, modifier)) {
                return false;
            }
        }
    }
    const int result = product->operands[0].register_index;
    const int carrier = product->operands[1].register_index;
    const int scalar = usil_operand_source_component(&blend->operands[3], 0);
    if (result == carrier || (scalar != 1 && scalar != 2) ||
        !compiler_scalar_source(&blend->operands[1], OPERAND_TYPE_TEMP, result, 3) ||
        !compiler_scalar_source(&blend->operands[3], OPERAND_TYPE_TEMP, carrier, scalar) ||
        !difference->operands[1].has_neg || !is_replicate_swizzle(&difference->operands[1]) ||
        difference->operands[1].register_index != carrier ||
        usil_operand_source_component(&difference->operands[1], 0) != scalar) {
        return false;
    }
    const int packed[3] = {0, scalar == 1 ? 2 : 1, 3};
    return compiler_vector_source(&product->operands[1], OPERAND_TYPE_TEMP, carrier, packed) &&
           compiler_vector_source(&product->operands[2], OPERAND_TYPE_TEMP, result, xyz) &&
           compiler_vector_source(&blend->operands[2], OPERAND_TYPE_TEMP, result, xyz) &&
           compiler_vector_source(&difference->operands[2], OPERAND_TYPE_TEMP, result, xyz) &&
           compiler_destination(&product->operands[0], OPERAND_TYPE_TEMP, result, HLSL_XYZ_MASK) &&
           compiler_destination(&blend->operands[0], OPERAND_TYPE_TEMP, result, HLSL_XYZ_MASK) &&
           compiler_destination(&difference->operands[0], OPERAND_TYPE_TEMP, result, HLSL_XYZ_MASK);
}

bool hlsl_compiler_product_reverses_source(const USILProgram *program, int index) {
    return compiler_derivative_product_reverses_source(program, index) ||
           compiler_vector_cubic_reverses_source(program, index) ||
           compiler_packed_blend_product_reverses_source(program, index);
}

static bool compiler_ones_vector(const DXBCOperand *operand) {
    if (!compiler_plain_operand(operand) || operand->type != OPERAND_TYPE_IMMEDIATE32 ||
        operand->imm_value_count != 4 || operand->immediate_word_count != 4) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (operand->imm_values[lane] != 0x3f800000u ||
            operand->immediate_words[lane] != 0x3f800000u) {
            return false;
        }
    }
    return true;
}

/* A shared full-width product establishes FXC's value identity before a
 * separate MAD and reciprocal consume it. Reversing the first MUL's source
 * spelling also reverses the later MAD's serialized sources, even though its
 * own spelling is unchanged. Preserve the decoded order for this exact graph;
 * the complete recompiled container remains the acceptance boundary. */
bool hlsl_compiler_shared_cbuffer_product_preserves_source(const USILProgram *program, int index) {
    static const int identity[4] = {0, 1, 2, 3};
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        program->shader_model_major != 5 || program->shader_model_minor != 0 || index < 0 ||
        program->instruction_count < 3 || index > program->instruction_count - 3) {
        return false;
    }
    const USILInstruction *instruction = program->instructions + index;
    if (!compiler_instruction_shape(&instruction[0], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[1], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&instruction[2], USIL_OP_DIV, 3)) {
        return false;
    }
    const int product = instruction[0].operands[0].register_index;
    const int value = instruction[0].operands[1].register_index;
    const int buffer = instruction[0].operands[2].register_index;
    const int row = instruction[0].operands[2].rel_offset0;
    if (product < 0 || value < 0 || product == value || buffer < 0 || row < 0 ||
        !compiler_destination(
            &instruction[0].operands[0], OPERAND_TYPE_TEMP, product, HLSL_XYZW_MASK) ||
        !compiler_vector4_source(&instruction[0].operands[1], OPERAND_TYPE_TEMP, value, identity) ||
        !compiler_destination(
            &instruction[1].operands[0], OPERAND_TYPE_TEMP, value, HLSL_XYZW_MASK) ||
        !compiler_vector4_source(&instruction[1].operands[1], OPERAND_TYPE_TEMP, value, identity) ||
        !compiler_ones_vector(&instruction[1].operands[3]) ||
        !compiler_destination(
            &instruction[2].operands[0], OPERAND_TYPE_TEMP, value, HLSL_XYZW_MASK) ||
        !compiler_ones_vector(&instruction[2].operands[1]) ||
        !compiler_vector4_source(&instruction[2].operands[2], OPERAND_TYPE_TEMP, value, identity)) {
        return false;
    }
    for (int item = 0; item < 3; ++item) {
        for (int operand = 0; operand < instruction[item].operand_count; ++operand) {
            const DXBCOperand *source = &instruction[item].operands[operand];
            if (source->extended_token_count || source->extended_tokens) {
                return false;
            }
        }
    }
    for (int item = 0; item < 2; ++item) {
        const DXBCOperand *source = &instruction[item].operands[2];
        if (!compiler_static_cbuffer_row4(source, buffer, row, identity) ||
            source->index_values[0] != (uint32_t)buffer ||
            source->index_values[1] != (uint32_t)row || source->index_representations[0] != 0 ||
            source->index_representations[1] != 0) {
            return false;
        }
    }
    return true;
}

static bool is_saturated_cubic_mul(const USILProgram *program, int index) {
    const USILInstruction *inst = &program->instructions[index];
    if (!inst->saturate || index < 1 || inst->operand_count < 3 ||
        inst->operands[0].type != OPERAND_TYPE_TEMP ||
        inst->operands[1].type != OPERAND_TYPE_TEMP ||
        inst->operands[2].type != OPERAND_TYPE_TEMP ||
        inst->operands[0].register_index != inst->operands[1].register_index ||
        inst->operands[1].register_index != inst->operands[2].register_index ||
        inst->operands[1].swizzle_mode != 2 ||
        inst->operands[2].swizzle_mode != 2)
        return false;
    const USILInstruction *square = &program->instructions[index - 1];
    if (square->opcode != USIL_OP_MUL || square->operand_count < 3 ||
        square->operands[0].type != OPERAND_TYPE_TEMP ||
        square->operands[1].type != OPERAND_TYPE_TEMP ||
        square->operands[2].type != OPERAND_TYPE_TEMP ||
        square->operands[0].register_index != inst->operands[0].register_index ||
        square->operands[1].register_index != inst->operands[0].register_index ||
        square->operands[2].register_index != inst->operands[0].register_index ||
        square->operands[1].swizzle_mode != 2 ||
        square->operands[2].swizzle_mode != 2)
        return false;
    int component = 0;
    while (component < 4 &&
           !(square->operands[0].destination_mask & (16 << component)))
        component++;
    return component == inst->operands[2].swizzle[0] &&
           square->operands[1].swizzle[0] == inst->operands[1].swizzle[0] &&
           square->operands[2].swizzle[0] == inst->operands[1].swizzle[0];
}

/* Retain the source type boundary between C*s and (C*0.5)*s-P. The selected
 * SM5 compiler otherwise identifies the two products and folds the difference
 * into -0.5*P. This is a candidate source spelling, not inferred source precision;
 * acceptance still requires literal equality of the complete released container.
 * All three decoded instructions and their physical destinations stay in place. */
bool hlsl_compiler_half_color_boundary_matches(const USILProgram *program, int index) {
    static const int xyzx[4] = {0, 1, 2, 0};
    static const int yzwy[4] = {1, 2, 3, 1};
    static const int yyzw[4] = {1, 1, 2, 3};
    static const int xxyz[4] = {0, 0, 1, 2};
    const int yzw_mask = 32 | 64 | 128;
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        program->shader_model_major != 5 || program->shader_model_minor != 0 ||
        program->instruction_count < 3 || program->instruction_count > program->instruction_alloc ||
        index < 1 || index > program->instruction_count - 2) {
        return false;
    }
    const USILInstruction *product = &program->instructions[index - 1];
    const USILInstruction *half_color = product + 1;
    const USILInstruction *difference = product + 2;
    if (!compiler_instruction_shape(product, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(half_color, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(difference, USIL_OP_MAD, 4)) {
        return false;
    }
    const int color_mask = half_color->operands[0].destination_mask;
    if (color_mask != HLSL_XYZ_MASK && color_mask != yzw_mask) {
        return false;
    }
    const bool packed = color_mask == yzw_mask;
    const int color = half_color->operands[0].register_index;
    const int full_product = product->operands[0].register_index;
    const int strength = product->operands[1].register_index;
    const int strength_lane = usil_operand_source_component(&product->operands[1], 0);
    const int result = difference->operands[0].register_index;
    if (color == full_product || full_product == strength ||
        (result != color && result != strength) || strength_lane < 0 || strength_lane > 3 ||
        (color == strength && (color_mask & (16 << strength_lane)))) {
        return false;
    }
    for (int item = 0; item < 3; ++item) {
        for (int operand = 0; operand < product[item].operand_count; ++operand) {
            const DXBCOperand *value = &product[item].operands[operand];
            if (item == 1 && operand == 2) {
                if (!compiler_plain_operand(value) || value->type != OPERAND_TYPE_IMMEDIATE32 ||
                    value->extended_token_count || value->extended_tokens ||
                    value->imm_value_count != 4 || value->immediate_word_count != 4) {
                    return false;
                }
                for (int lane = 0; lane < 4; ++lane) {
                    const uint32_t expected = color_mask & (16 << lane) ? 0x3f000000u : 0u;
                    if (value->imm_values[lane] != expected ||
                        value->immediate_words[lane] != expected) {
                        return false;
                    }
                }
                continue;
            }
            const bool negative = item == 2 && operand == 3;
            if (value->type != OPERAND_TYPE_TEMP || value->register_index < 0 ||
                value->register_index >= program->temp_count || value->register_index_dim != 1 ||
                !value->index_has_immediate[0] || value->index_value_exceeds_int[0] ||
                value->index_representations[0] != 0 ||
                value->index_values[0] != (uint32_t)value->register_index ||
                value->has_neg != negative || value->has_abs || value->min_precision ||
                value->rel_op0 || value->rel_op1 || value->rel_op2) {
                return false;
            }
            if ((value->extended_token_count || value->extended_tokens) &&
                (!negative || value->extended_token_count != 1 || !value->extended_tokens ||
                    value->extended_tokens[0] != 0x41u)) {
                return false;
            }
        }
    }
    DXBCOperand positive = difference->operands[3];
    positive.has_neg = false;
    return compiler_destination(
               &product->operands[0], OPERAND_TYPE_TEMP, full_product, HLSL_XYZ_MASK) &&
           compiler_scalar_source(
               &product->operands[1], OPERAND_TYPE_TEMP, strength, strength_lane) &&
           compiler_vector4_source(
               &product->operands[2], OPERAND_TYPE_TEMP, color, packed ? yzwy : xyzx) &&
           compiler_destination(&half_color->operands[0], OPERAND_TYPE_TEMP, color, color_mask) &&
           compiler_vector4_source(
               &half_color->operands[1], OPERAND_TYPE_TEMP, color, packed ? yyzw : xyzx) &&
           compiler_destination(&difference->operands[0], OPERAND_TYPE_TEMP, result, color_mask) &&
           compiler_vector4_source(
               &difference->operands[1], OPERAND_TYPE_TEMP, color, packed ? yyzw : xyzx) &&
           compiler_scalar_source(
               &difference->operands[2], OPERAND_TYPE_TEMP, strength, strength_lane) &&
           compiler_vector4_source(
               &positive, OPERAND_TYPE_TEMP, full_product, packed ? xxyz : xyzx);
}

/* In the three-channel blend a*b + weight*(b-a*b), subtraction
 * spelling of the middle MAD can move its negate onto b. Keep that decoded
 * negative product explicit. All three physical instructions remain in place;
 * this selects a source expression without claiming or suppressing lanes. */
bool hlsl_compiler_blend_difference_preserves_product(const USILProgram *program, int index) {
    static const int xyzx[4] = {0, 1, 2, 0};
    static const int yzwy[4] = {1, 2, 3, 1};
    static const int yyzw[4] = {1, 1, 2, 3};
    static const int xxyz[4] = {0, 0, 1, 2};
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || program->instruction_count < 3 ||
        program->instruction_count > program->instruction_alloc || index < 1 ||
        index > program->instruction_count - 2) {
        return false;
    }
    const USILInstruction *mul = &program->instructions[index - 1];
    const USILInstruction *difference = mul + 1;
    const USILInstruction *blend = mul + 2;
    if (!compiler_instruction_shape(mul, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(difference, USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(blend, USIL_OP_MAD, 4)) {
        return false;
    }
    for (int item = 0; item < 3; ++item) {
        for (int operand = 0; operand < mul[item].operand_count; ++operand) {
            const DXBCOperand *value = &mul[item].operands[operand];
            const bool negative = item == 1 && operand == 1;
            if (value->type != OPERAND_TYPE_TEMP || value->register_index < 0 ||
                value->register_index >= program->temp_count || value->register_index_dim != 1 ||
                !value->index_has_immediate[0] || value->index_value_exceeds_int[0] ||
                value->index_representations[0] != 0 ||
                value->index_values[0] != (uint32_t)value->register_index ||
                value->has_neg != negative || value->has_abs || value->min_precision ||
                value->rel_op0 || value->rel_op1 || value->rel_op2) {
                return false;
            }
            if ((value->extended_token_count || value->extended_tokens) &&
                (!negative || value->extended_token_count != 1 || !value->extended_tokens ||
                    value->extended_tokens[0] != 0x41u)) {
                return false;
            }
        }
    }
    const int product = mul->operands[0].register_index;
    const int color = mul->operands[1].register_index;
    const int scale = mul->operands[2].register_index;
    DXBCOperand positive = difference->operands[1];
    positive.has_neg = false;
    const bool packed = difference->operands[0].destination_mask == (32 | 64 | 128);
    const int color_mask = packed ? (32 | 64 | 128) : HLSL_XYZ_MASK;
    const int weight = blend->operands[1].register_index;
    const int weight_lane = blend->operands[1].swizzle[0];
    return product != color && product != scale && color != scale &&
           (packed ? weight == color && weight_lane == 0
                   : weight != color && weight != product && weight != scale && weight_lane >= 0 &&
                         weight_lane < 4) &&
           compiler_destination(&mul->operands[0], OPERAND_TYPE_TEMP, product, HLSL_XYZ_MASK) &&
           compiler_vector4_source(
               &mul->operands[1], OPERAND_TYPE_TEMP, color, packed ? yzwy : xyzx) &&
           compiler_vector4_source(&mul->operands[2], OPERAND_TYPE_TEMP, scale, xyzx) &&
           compiler_destination(&difference->operands[0], OPERAND_TYPE_TEMP, color, color_mask) &&
           compiler_vector4_source(&positive, OPERAND_TYPE_TEMP, color, packed ? yyzw : xyzx) &&
           compiler_vector4_source(
               &difference->operands[2], OPERAND_TYPE_TEMP, scale, packed ? xxyz : xyzx) &&
           compiler_vector4_source(
               &difference->operands[3], OPERAND_TYPE_TEMP, scale, packed ? xxyz : xyzx) &&
           compiler_destination(&blend->operands[0], OPERAND_TYPE_TEMP, color, HLSL_XYZ_MASK) &&
           compiler_scalar_source(&blend->operands[1], OPERAND_TYPE_TEMP, weight, weight_lane) &&
           compiler_vector4_source(
               &blend->operands[2], OPERAND_TYPE_TEMP, color, packed ? yzwy : xyzx) &&
           compiler_vector4_source(&blend->operands[3], OPERAND_TYPE_TEMP, product, xyzx);
}

/* D3DCompiler keeps this decoded three-lane MAD as one vector expression.
 * Splitting it into scalar HLSL assignments prevents the compiler from
 * recreating the original vector MAD.  This is a compiler-lowering contract,
 * not a Unity variable-name semantic: the complete decision is carried by
 * the decoded destination mask, operand classes, and source swizzles. */
static bool is_vector_output_mad_lowering(const USILInstruction *inst) {
    if (!inst || inst->opcode != USIL_OP_MAD || inst->operand_count != 4 ||
        inst->operands[0].type != OPERAND_TYPE_OUTPUT ||
        inst->operands[0].destination_mask != (16 | 32 | 64) ||
        inst->operands[1].type != OPERAND_TYPE_CONSTANT_BUFFER ||
        inst->operands[2].type != OPERAND_TYPE_TEMP ||
        inst->operands[3].type != OPERAND_TYPE_TEMP ||
        inst->operands[2].register_index !=
            inst->operands[3].register_index ||
        !is_replicate_swizzle(&inst->operands[2]) ||
        inst->operands[2].swizzle[0] != 3 ||
        inst->operands[3].swizzle_mode != 1) {
        return false;
    }
    return inst->operands[1].swizzle_mode == 1 &&
           inst->operands[1].swizzle[0] == 0 &&
           inst->operands[1].swizzle[1] == 1 &&
           inst->operands[1].swizzle[2] == 2 &&
           inst->operands[3].swizzle[0] == 0 &&
           inst->operands[3].swizzle[1] == 1 &&
           inst->operands[3].swizzle[2] == 2;
}

/* A terminal clamped color plus a separate literal-scaled residual keeps one
 * vector output assignment. This changes source grouping, without combining
 * operations, changing operands or suppressing physical writes. */
static bool compiler_clamped_literal_output(const USILProgram *program, int index) {
    static const int xyzx[4] = {0, 1, 2, 0};
    static const uint32_t zero[4] = {0, 0, 0, 0};
    if (index < 1 || index > program->instruction_count - 3) {
        return false;
    }
    const USILInstruction *code = &program->instructions[index - 1];
    if (!compiler_instruction_shape(&code[0], USIL_OP_MAX, 3) ||
        !compiler_instruction_shape(&code[1], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&code[2], USIL_OP_MOV, 2) ||
        !compiler_instruction_shape(&code[3], USIL_OP_RET, 0)) {
        return false;
    }
    for (int item = 0; item < 3; ++item) {
        for (int operand = 0; operand < code[item].operand_count; ++operand) {
            const DXBCOperand *value = &code[item].operands[operand];
            if ((value->type != OPERAND_TYPE_IMMEDIATE32 &&
                    !compiler_static_register_operand(program, value)) ||
                value->extended_token_count || value->extended_tokens) {
                return false;
            }
        }
    }
    const int color = code[0].operands[0].register_index;
    const int residual = code[1].operands[1].register_index;
    const int output = code[1].operands[0].register_index;
    return color != residual &&
           compiler_destination(&code[0].operands[0], OPERAND_TYPE_TEMP, color, HLSL_XYZ_MASK) &&
           compiler_vector4_source(&code[0].operands[1], OPERAND_TYPE_TEMP, color, xyzx) &&
           compiler_screen_literal4(&code[0].operands[2], zero) &&
           compiler_destination(&code[1].operands[0], OPERAND_TYPE_OUTPUT, output, HLSL_XYZ_MASK) &&
           compiler_vector4_source(&code[1].operands[1], OPERAND_TYPE_TEMP, residual, xyzx) &&
           compiler_screen_literal4(&code[1].operands[2], code[1].operands[2].imm_values) &&
           compiler_vector4_source(&code[1].operands[3], OPERAND_TYPE_TEMP, color, xyzx) &&
           compiler_destination(&code[2].operands[0], OPERAND_TYPE_OUTPUT, output, 128) &&
           compiler_plain_operand(&code[2].operands[1]) &&
           code[2].operands[1].type == OPERAND_TYPE_IMMEDIATE32 &&
           code[2].operands[1].imm_value_count == 1 &&
           code[2].operands[1].immediate_word_count == 1 &&
           code[2].operands[1].imm_values[0] == UINT32_C(0x3f800000) &&
           code[2].operands[1].immediate_words[0] == UINT32_C(0x3f800000);
}

/* A three-lane accumulation followed by a distinct source residual must
 * remain a vector output expression. Scalar assignments give FXC separate
 * channel value identities and can also change earlier sample scheduling.
 * No arithmetic or temporary ownership changes; complete recompilation remains
 * the authority for this candidate spelling. */
bool hlsl_compiler_literal_vector_output_matches(const USILProgram *program, int index) {
    static const int xyzx[4] = {0, 1, 2, 0};
    static const int yzwy[4] = {1, 2, 3, 1};
    if (!program || !program->instructions || program->program_type != DXBC_PROGRAM_TYPE_PIXEL ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 || index < 2 || program->instruction_count < 4 ||
        program->instruction_count > program->instruction_alloc ||
        index > program->instruction_count - 2) {
        return false;
    }
    if (compiler_clamped_literal_output(program, index)) {
        return true;
    }
    const USILInstruction *mul = &program->instructions[index - 2];
    const USILInstruction *accumulation = mul + 1;
    const USILInstruction *output = mul + 2;
    const USILInstruction *alpha = mul + 3;
    USILInstruction plain_mad = *accumulation;
    plain_mad.saturate = false;
    if (!compiler_instruction_shape(mul, USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&plain_mad, USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(output, USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(alpha, USIL_OP_MOV, 2)) {
        return false;
    }
    const int scratch = mul->operands[0].register_index;
    const int bias = accumulation->operands[0].register_index;
    const int base = mul->operands[2].register_index;
    const int color = output->operands[1].register_index;
    const int mask = mul->operands[1].register_index;
    const int result = output->operands[0].register_index;
    const bool shifted_base = !accumulation->saturate && scratch != bias && bias == base &&
                              bias == mask && color != scratch && color != bias;
    if (accumulation->saturate) {
        if (base != bias || scratch == bias || scratch == color || scratch == mask ||
            bias == color || bias == mask || color == mask) {
            return false;
        }
    } else {
        const bool inplace_mask = scratch == bias && scratch == mask && scratch != base &&
                                  scratch != color && base != color;
        if (program->shader_model_major != 5 || (!inplace_mask && !shifted_base) ||
            index > program->instruction_count - 3 ||
            !compiler_instruction_shape(alpha + 1, USIL_OP_RET, 0)) {
            return false;
        }
    }
    /* The shifted form packs the mask in x and the base in yzw, then writes
     * its three-channel accumulation into xyz. Both nonsaturated forms are
     * confined to a complete terminal color/alpha tail. */
    const int *base_components = shifted_base ? yzwy : xyzx;
    for (int item = 0; item < 4; ++item) {
        for (int operand = 0; operand < mul[item].operand_count; ++operand) {
            const DXBCOperand *value = &mul[item].operands[operand];
            if (value->type != OPERAND_TYPE_IMMEDIATE32 &&
                !compiler_static_register_operand(program, value)) {
                return false;
            }
            if (value->extended_token_count || value->extended_tokens) {
                return false;
            }
        }
    }
    if (scratch < 0 || bias < 0 || color < 0 || mask < 0 || result < 0 ||
        !compiler_destination(&mul->operands[0], OPERAND_TYPE_TEMP, scratch, HLSL_XYZ_MASK) ||
        !compiler_scalar_source(&mul->operands[1], OPERAND_TYPE_TEMP, mask, 0) ||
        !compiler_vector4_source(&mul->operands[2], OPERAND_TYPE_TEMP, base, base_components) ||
        !compiler_destination(&accumulation->operands[0], OPERAND_TYPE_TEMP, bias, HLSL_XYZ_MASK) ||
        !compiler_vector4_source(&accumulation->operands[1], OPERAND_TYPE_TEMP, scratch, xyzx) ||
        !compiler_screen_literal4(
            &accumulation->operands[2], accumulation->operands[2].imm_values) ||
        !compiler_vector4_source(&accumulation->operands[3], OPERAND_TYPE_TEMP, base, base_components) ||
        !compiler_destination(&output->operands[0], OPERAND_TYPE_OUTPUT, result, HLSL_XYZ_MASK) ||
        !compiler_vector4_source(&output->operands[1], OPERAND_TYPE_TEMP, color, xyzx) ||
        !compiler_screen_literal4(&output->operands[2], output->operands[2].imm_values) ||
        !compiler_vector4_source(&output->operands[3], OPERAND_TYPE_TEMP, bias, xyzx) ||
        !compiler_destination(&alpha->operands[0], OPERAND_TYPE_OUTPUT, result, 128) ||
        !compiler_plain_operand(&alpha->operands[1]) ||
        alpha->operands[1].type != OPERAND_TYPE_IMMEDIATE32 ||
        alpha->operands[1].imm_value_count != 1 || alpha->operands[1].immediate_word_count != 1 ||
        alpha->operands[1].imm_values[0] != 0x3f800000u ||
        alpha->operands[1].immediate_words[0] != 0x3f800000u ||
        alpha->operands[1].extended_token_count || alpha->operands[1].extended_tokens) {
        return false;
    }
    return true;
}

/* Exact inverse of the seven-instruction quadratic SH tail emitted by
 * D3DCompiler.  The final three-lane MAD must remain one HLSL vector
 * expression or the compiler schedules its three components independently.
 * This proof does not use cbuffer or output names: it requires the complete
 * x^2-y^2 / xy,yz,zz,zx construction, three consecutive coefficient rows,
 * accumulator lanes, and final coefficient row/data-flow topology. */
static bool is_quadratic_sh_vector_output_mad_lowering(
    const USILProgram *program, int index) {
    static const int identity3[3] = {0, 1, 2};
    static const int identity4[4] = {0, 1, 2, 3};
    static const int yzzx[4] = {1, 2, 2, 0};
    static const int xyzz[4] = {0, 1, 2, 2};
    static const int xyzx[4] = {0, 1, 2, 0};
    if (!program || index < 6 || index >= program->instruction_count)
        return false;
    const USILInstruction *instruction = &program->instructions[index - 6];
    if (!compiler_instruction_shape(&instruction[0], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[1], USIL_OP_MAD, 4) ||
        !compiler_instruction_shape(&instruction[2], USIL_OP_MUL, 3) ||
        !compiler_instruction_shape(&instruction[3], USIL_OP_DP4, 3) ||
        !compiler_instruction_shape(&instruction[4], USIL_OP_DP4, 3) ||
        !compiler_instruction_shape(&instruction[5], USIL_OP_DP4, 3) ||
        !compiler_instruction_shape(&instruction[6], USIL_OP_MAD, 4))
        return false;

    const int scalar_reg = instruction[0].operands[0].register_index;
    int scalar_lane = -1;
    for (int lane = 0; lane < 4; lane++) {
        if (instruction[0].operands[0].destination_mask == (16 << lane)) {
            scalar_lane = lane;
            break;
        }
    }
    const int normal_reg = instruction[0].operands[1].register_index;
    if (scalar_reg < 0 || scalar_lane < 0 || normal_reg < 0 ||
        !compiler_destination(&instruction[0].operands[0],
                              OPERAND_TYPE_TEMP, scalar_reg,
                              16 << scalar_lane) ||
        !compiler_scalar_source(&instruction[0].operands[1],
                                OPERAND_TYPE_TEMP, normal_reg, 1) ||
        !compiler_scalar_source(&instruction[0].operands[2],
                                OPERAND_TYPE_TEMP, normal_reg, 1) ||
        !compiler_destination(&instruction[1].operands[0],
                              OPERAND_TYPE_TEMP, scalar_reg,
                              16 << scalar_lane) ||
        !compiler_scalar_source(&instruction[1].operands[1],
                                OPERAND_TYPE_TEMP, normal_reg, 0) ||
        !compiler_scalar_source(&instruction[1].operands[2],
                                OPERAND_TYPE_TEMP, normal_reg, 0))
        return false;
    DXBCOperand positive_scalar = instruction[1].operands[3];
    if (!positive_scalar.has_neg || positive_scalar.has_abs) return false;
    positive_scalar.has_neg = false;
    if (!compiler_scalar_source(&positive_scalar, OPERAND_TYPE_TEMP,
                                scalar_reg, scalar_lane) ||
        (scalar_reg == normal_reg && scalar_lane != 3))
        return false;

    const int product_reg = instruction[2].operands[0].register_index;
    if (product_reg < 0 ||
        !compiler_destination(&instruction[2].operands[0],
                              OPERAND_TYPE_TEMP, product_reg,
                              16 | 32 | 64 | 128) ||
        !compiler_vector4_source(&instruction[2].operands[1],
                                 OPERAND_TYPE_TEMP, normal_reg, yzzx) ||
        !compiler_vector4_source(&instruction[2].operands[2],
                                 OPERAND_TYPE_TEMP, normal_reg, xyzz))
        return false;

    const int accumulator_reg = instruction[3].operands[0].register_index;
    const int coefficient_buffer =
        instruction[3].operands[1].register_index;
    const int first_row = instruction[3].operands[1].rel_offset0;
    if (accumulator_reg < 0 || coefficient_buffer < 0 || first_row < 0)
        return false;
    for (int component = 0; component < 3; component++) {
        const USILInstruction *dot = &instruction[3 + component];
        if (!compiler_destination(&dot->operands[0], OPERAND_TYPE_TEMP,
                                  accumulator_reg, 16 << component) ||
            !compiler_static_cbuffer_row4(&dot->operands[1],
                                          coefficient_buffer,
                                          first_row + component,
                                          identity4) ||
            !compiler_vector4_source(&dot->operands[2], OPERAND_TYPE_TEMP,
                                     product_reg, identity4))
            return false;
    }

    const USILInstruction *output = &instruction[6];
    if (!compiler_destination(&output->operands[0], OPERAND_TYPE_OUTPUT,
                              output->operands[0].register_index,
                              HLSL_XYZ_MASK) ||
        !compiler_static_cbuffer_row4(&output->operands[1],
                                     coefficient_buffer, first_row + 3,
                                     xyzx) ||
        !compiler_scalar_source(&output->operands[2], OPERAND_TYPE_TEMP,
                                scalar_reg, scalar_lane) ||
        !compiler_vector_source(&output->operands[3], OPERAND_TYPE_TEMP,
                                accumulator_reg, identity3))
        return false;
    return true;
}

bool analyze_d3dcompiler_model(HLSLEmitterContext *ctx) {
    int count = ctx->program->instruction_count;
    ctx->compiler_model.swap_binary_operands =
        (signed char *)malloc((size_t)count * sizeof(signed char));
    ctx->compiler_model.preserve_vector_output =
        (unsigned char *)calloc((size_t)count, sizeof(unsigned char));
    ctx->compiler_model.tangent_frames =
        (HLSLCompilerTangentFrame *)calloc(
            (size_t)count, sizeof(HLSLCompilerTangentFrame));
    ctx->compiler_model.screen_positions =
        (HLSLCompilerScreenPosition *)calloc(
            (size_t)count, sizeof(HLSLCompilerScreenPosition));
    ctx->compiler_model.screen_projections =
        calloc((size_t)count, sizeof(*ctx->compiler_model.screen_projections));
    ctx->compiler_model.interleaved_projection_packs =
        (HLSLCompilerInterleavedProjectionPack *)calloc(
            (size_t)count,
            sizeof(HLSLCompilerInterleavedProjectionPack));
    ctx->compiler_model.split_matrix_transforms =
        (HLSLCompilerSplitMatrixTransform *)calloc(
            (size_t)count, sizeof(HLSLCompilerSplitMatrixTransform));
    ctx->compiler_model.dot_sum_triplets = calloc((size_t)count, sizeof(unsigned char));
    ctx->compiler_model.lobe_starts = calloc((size_t)count, sizeof(int));
    ctx->compiler_model.tent_starts = calloc((size_t)count, sizeof(unsigned char));
    ctx->compiler_model.claim_owner =
        (int *)malloc((size_t)count * sizeof(int));
    if (!ctx->compiler_model.swap_binary_operands || !ctx->compiler_model.preserve_vector_output ||
        !ctx->compiler_model.tangent_frames || !ctx->compiler_model.screen_positions ||
        !ctx->compiler_model.screen_projections ||
        !ctx->compiler_model.interleaved_projection_packs ||
        !ctx->compiler_model.split_matrix_transforms || !ctx->compiler_model.dot_sum_triplets ||
        !ctx->compiler_model.lobe_starts || !ctx->compiler_model.tent_starts ||
        !ctx->compiler_model.claim_owner) {
        free_d3dcompiler_model(ctx);
        return false;
    }
    for (int index = 0; index < count; index++)
        ctx->compiler_model.claim_owner[index] = -1;
    register_instruction_replacements(ctx);
    for (int index = 0; index < count; index++) {
        const USILInstruction *inst = &ctx->program->instructions[index];
        const USILInstruction *previous =
            index > 0 ? &ctx->program->instructions[index - 1] : NULL;
        bool swap = base_binary_order(inst, previous);
        if (hlsl_compiler_displacement_add_reverses_source(ctx, index) ||
            compiler_domain_point_add_reverses_source(ctx->program, inst) ||
            compiler_cross_product_mul_reverses_source(ctx->program,
                                                       index) ||
            hlsl_compiler_product_reverses_source(ctx->program, index) ||
            is_saturated_cubic_mul(ctx->program, index) ||
            semantic_binary_operand_order(ctx, index) == 1)
            swap = true;
        int alpha_order = semantic_alpha_clip_first_operand(ctx, index);
        if (alpha_order >= 0) {
            bool operand1_is_cb =
                inst->operand_count >= 2 &&
                inst->operands[1].type == OPERAND_TYPE_CONSTANT_BUFFER;
            swap = alpha_order ? !operand1_is_cb : operand1_is_cb;
        }
        if (hlsl_compiler_shared_cbuffer_product_preserves_source(ctx->program, index) ||
            hlsl_compiler_threshold_derivative_product_preserves_source(ctx->program, index)) {
            swap = false;
        }
        ctx->compiler_model.swap_binary_operands[index] = swap ? 1 : 0;
        ctx->compiler_model.preserve_vector_output[index] =
            (is_vector_output_mad_lowering(inst) ||
                (hlsl_compiler_literal_vector_output_matches(ctx->program, index) &&
                    (ctx->emit_mode == HLSL_EMIT_MODE_RECOMPILE ||
                        ctx->program->instructions[index - 1].saturate)) ||
                is_quadratic_sh_vector_output_mad_lowering(ctx->program, index))
                ? 1u
                : 0u;
    }
    return ctx->compiler_model.conflict_count == 0;
}

bool build_d3dcompiler_model(HLSLEmitterContext *ctx) {
    /* Recompile mode permits two complete compiler inverses: the one-lane
     * comparison/BREAKC loop prefix and the fixed-cbuffer recurrent product
     * family.  Each recognizer proves its control/data-flow contract before
     * emission.  The remaining fragment-derived recognizers stay
     * readability-only. */
    if (ctx->modulo_divisor) detect_signed_modulo_pattern(ctx);
    if (ctx->loop_info) {
        detect_loop_patterns(ctx);
        detect_typed_integer_loop_bounds(ctx);
    }
    if (ctx->cross_info) detect_cross_product_patterns(ctx);
    if (ctx->saved_mul_id && ctx->saved_mul_is_definition &&
        ctx->saved_mul_reverse_definition)
        detect_reused_multiply_expressions(ctx);
    if (!analyze_d3dcompiler_model(ctx)) {
        return false;
    }
    hlsl_detect_shared_fragment_products(ctx);
    hlsl_detect_response_operand_order(ctx);
    return true;
}

/* Unity's selected D3D compiler can reorder ADD of two lanes of the same
 * temporary. Its mad(x, 1, y) inverse spelling retains the decoded order.
 * Callers must still compile and compare the complete candidate container. */
bool compiler_add_uses_mad(const USILInstruction *instruction) {
    return instruction && instruction->opcode == USIL_OP_ADD &&
           instruction->operand_count >= 3 &&
           instruction->operands[1].type == OPERAND_TYPE_TEMP &&
           instruction->operands[2].type == OPERAND_TYPE_TEMP &&
           instruction->operands[1].register_index == instruction->operands[2].register_index &&
           instruction->operands[1].swizzle[0] != instruction->operands[2].swizzle[0];
}

/* A scalar implicit float-to-bool conversion lowers to NE with
 * a four-word +0 literal on the left. Explicit `value != 0.0f` instead
 * produces a scalar literal on the right. Keep this exact decoded form and
 * leave other comparison widths and modifiers on their old route. The
 * vertex inverse additionally requires parsed stage/signature authority. */
bool compiler_float_truthiness_comparison(
    const USILProgram *program, const USILInstruction *instruction) {
    const bool vertex =
        program && program->program_type == DXBC_PROGRAM_TYPE_VERTEX &&
        program->has_stage_contract && program->has_parsed_signature_authority &&
        ((program->shader_model_major == 4 && !strcmp(program->shader_type_model, "vs_4_0")) ||
            (program->shader_model_major == 5 && !strcmp(program->shader_type_model, "vs_5_0")));
    if (!program || (program->program_type != DXBC_PROGRAM_TYPE_PIXEL && !vertex) ||
        (program->shader_model_major != 4 && program->shader_model_major != 5) ||
        program->shader_model_minor != 0 ||
        !compiler_instruction_shape(instruction, USIL_OP_NE, 3) ||
        get_mask_component_count(instruction->operands[0].destination_mask) != 1) {
        return false;
    }
    const DXBCOperand *zero = &instruction->operands[1];
    const DXBCOperand *value = &instruction->operands[2];
    if (!compiler_plain_operand(zero) || zero->type != OPERAND_TYPE_IMMEDIATE32 ||
        zero->register_index_dim != 0 || zero->imm_value_count != 4 ||
        zero->immediate_word_count != 4 || zero->extended_token_count != 0 ||
        zero->extended_tokens || !compiler_plain_operand(value) ||
        (value->type != OPERAND_TYPE_TEMP && value->type != OPERAND_TYPE_INPUT &&
            value->type != OPERAND_TYPE_CONSTANT_BUFFER)) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (zero->imm_values[lane] != 0 || zero->immediate_words[lane] != 0) {
            return false;
        }
    }
    return true;
}

bool compiler_model_swaps_binary_operands(const HLSLEmitterContext *ctx,
                                          int instruction) {
    return ctx->compiler_model.swap_binary_operands && instruction >= 0 &&
           instruction < ctx->program->instruction_count &&
           ctx->compiler_model.swap_binary_operands[instruction] == 1;
}

bool compiler_model_preserves_vector_output(const HLSLEmitterContext *ctx,
                                            int instruction) {
    return ctx->compiler_model.preserve_vector_output && instruction >= 0 &&
           instruction < ctx->program->instruction_count &&
           ctx->compiler_model.preserve_vector_output[instruction] != 0u;
}

static DXBCOperand compiler_canonical_xyz_operand(
    const DXBCOperand *operand) {
    DXBCOperand canonical = *operand;
    canonical.swizzle_mode = 1;
    canonical.swizzle[0] = 0;
    canonical.swizzle[1] = 1;
    canonical.swizzle[2] = 2;
    canonical.swizzle[3] = 3;
    return canonical;
}

bool emit_compiler_split_matrix_transform(HLSLEmitterContext *ctx,
                                          int instruction_index) {
    if (!ctx || !ctx->compiler_model.split_matrix_transforms ||
        instruction_index < 0 ||
        instruction_index >= ctx->program->instruction_count) {
        return false;
    }
    const HLSLCompilerSplitMatrixTransform *transform =
        &ctx->compiler_model.split_matrix_transforms[instruction_index];
    if (!transform->valid) return false;

    const char *object_matrix =
        compiler_column_major_float4x4_identifier(
            ctx, transform->object_matrix_buffer,
            transform->object_matrix_first_row);
    const char *clip_matrix =
        compiler_column_major_float4x4_identifier(
            ctx, transform->clip_matrix_buffer,
            transform->clip_matrix_first_row);
    if (!object_matrix || !clip_matrix) {
        ctx->sb->failed = true;
        return true;
    }

    if (transform->phase == 0) {
        const USILInstruction *clip =
            ctx->program->instructions + transform->clip_instruction;
        DXBCOperand input = clip[0].operands[1];
        input.swizzle_mode = 1;
        for (int component = 0; component < 4; component++)
            input.swizzle[component] = (uint8_t)component;
        char input_name[128];
        char clip_output[128];
        format_operand_hlsl(ctx, &input, false, false, HLSL_XYZW_MASK,
                            false, input_name, sizeof(input_name));
        format_dest_operand_hlsl(ctx, &clip[7].operands[0], false, false,
                                 HLSL_XYZW_MASK, false, clip_output,
                                 sizeof(clip_output));
        if (ctx->sb->failed) return true;

        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
                   "float4 dxbc_compiler_world_%d = mul(%s, %s);\n",
                   transform->clip_instruction, object_matrix, input_name);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
                   "%s = mul(%s, mul(%s, float4(%s.xyz, 1.0f)));\n",
                   clip_output, clip_matrix, object_matrix, input_name);
        return true;
    }

    if (transform->phase == 1) {
        const USILInstruction *world =
            &ctx->program->instructions[transform->world_instruction];
        char world_output[128];
        format_dest_operand_hlsl(ctx, &world->operands[0], false, false,
                                 HLSL_XYZ_MASK, false, world_output,
                                 sizeof(world_output));
        if (ctx->sb->failed) return true;
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = dxbc_compiler_world_%d.xyz;\n",
                   world_output, transform->clip_instruction);
        return true;
    }

    ctx->sb->failed = true;
    return true;
}

bool emit_compiler_tangent_frame_lowering(HLSLEmitterContext *ctx,
                                          int instruction_index) {
    if (!ctx || !ctx->compiler_model.tangent_frames ||
        instruction_index < 0 ||
        instruction_index >= ctx->program->instruction_count)
        return false;
    const HLSLCompilerTangentFrame *frame =
        &ctx->compiler_model.tangent_frames[instruction_index];
    if (!frame->valid) return false;

    const USILInstruction *instruction =
        ctx->program->instructions + instruction_index;
    DXBCOperand normal_operand =
        compiler_canonical_xyz_operand(&instruction[11].operands[1]);
    DXBCOperand matrix_operands[3] = {
        compiler_canonical_xyz_operand(&instruction[0].operands[2]),
        compiler_canonical_xyz_operand(&instruction[1].operands[1]),
        compiler_canonical_xyz_operand(&instruction[2].operands[1])};
    DXBCOperand output_operands[3] = {
        instruction[10].operands[0], instruction[13].operands[0],
        instruction[14].operands[0]};
    for (int output = 0; output < 3; output++)
        output_operands[output].destination_mask = HLSL_XYZ_MASK;

    char normal[128];
    char matrix_rows[3][256];
    char input_components[3][128];
    char sign_input[128];
    char sign_factor[256];
    char outputs[3][128];
    format_operand_hlsl(ctx, &normal_operand, false, false,
                        HLSL_XYZ_MASK, false, normal, sizeof(normal));
    const int input_operands[3] = {1, 2, 2};
    for (int item = 0; item < 3; item++) {
        format_operand_hlsl(ctx, &matrix_operands[item], false, false,
                            HLSL_XYZ_MASK, false, matrix_rows[item],
                            sizeof(matrix_rows[item]));
        format_operand_hlsl(ctx,
                            &instruction[item].operands[input_operands[item]],
                            false, false, 16, false,
                            input_components[item],
                            sizeof(input_components[item]));
        format_dest_operand_hlsl(ctx, &output_operands[item], false, false,
                                 HLSL_XYZ_MASK, false, outputs[item],
                                 sizeof(outputs[item]));
    }
    format_operand_hlsl(ctx, &instruction[8].operands[1], false, false, 16,
                        false, sign_input, sizeof(sign_input));
    format_operand_hlsl(ctx, &instruction[8].operands[2], false, false, 16,
                        false, sign_factor, sizeof(sign_factor));
    if (ctx->sb->failed) return true;

    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
               "float3 dxbc_compiler_frame_%d_normal = %s;\n",
               instruction_index, normal);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
               "float3 dxbc_compiler_frame_%d_tangent = %s * %s;\n",
               instruction_index, matrix_rows[0], input_components[0]);
    for (int item = 1; item < 3; item++) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
                   "dxbc_compiler_frame_%d_tangent = %s * %s + "
                   "dxbc_compiler_frame_%d_tangent;\n",
                   instruction_index, matrix_rows[item],
                   input_components[item], instruction_index);
    }
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
               "dxbc_compiler_frame_%d_tangent = "
               "normalize(dxbc_compiler_frame_%d_tangent);\n",
               instruction_index, instruction_index);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
               "float dxbc_compiler_frame_%d_sign = %s * %s;\n",
               instruction_index, sign_input, sign_factor);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
               "float3 dxbc_compiler_frame_%d_binormal = "
               "cross(dxbc_compiler_frame_%d_normal, "
               "dxbc_compiler_frame_%d_tangent) * "
               "dxbc_compiler_frame_%d_sign;\n",
               instruction_index, instruction_index, instruction_index,
               instruction_index);
    for (int component = 0; component < 3; component++) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
                   "%s = float3(dxbc_compiler_frame_%d_tangent.%c, "
                   "dxbc_compiler_frame_%d_binormal.%c, "
                   "dxbc_compiler_frame_%d_normal.%c);\n",
                   outputs[component], instruction_index,
                   "xyz"[component], instruction_index,
                   "xyz"[component], instruction_index,
                   "xyz"[component]);
    }
    return true;
}

bool emit_compiler_lobe_response(HLSLEmitterContext *ctx, int instruction) {
    if (!ctx || !ctx->program || instruction < 0 ||
        instruction >= ctx->program->instruction_count || !ctx->compiler_model.lobe_starts ||
        !ctx->compiler_model.lobe_starts[instruction]) {
        return false;
    }
    const int start = ctx->compiler_model.lobe_starts[instruction] - 1;
    if (!compiler_lobe_response_matches(ctx->program, start, NULL)) {
        ctx->sb->failed = true;
        return true;
    }
    const USILInstruction *source = ctx->program->instructions + start;
    static const int coefficient_instructions[3] = {0, 36, 60};
    static const int result_instructions[6] = {34, 35, 58, 59, 82, 83};
    DXBCOperand normal_operand = source[10].operands[2];
    char normal[512];
    format_operand_hlsl(
        ctx, &normal_operand, false, false, HLSL_XYZ_MASK, false, normal, sizeof(normal));
    for (int channel = 0; channel < 3; ++channel) {
        DXBCOperand coefficient_operand = source[coefficient_instructions[channel]].operands[1];
        coefficient_operand.swizzle_mode = 1;
        for (int lane = 0; lane < 4; ++lane) {
            coefficient_operand.swizzle[lane] = (uint8_t)(lane == 3 ? 0 : lane);
        }
        DXBCOperand strength_operand = source[14 + channel].operands[0];
        strength_operand.swizzle_mode = 2;
        for (int lane = 0; lane < 4; ++lane) {
            strength_operand.swizzle[lane] = (uint8_t)channel;
        }
        char coefficient[512];
        char strength[512];
        format_operand_hlsl(ctx,
            &coefficient_operand,
            false,
            false,
            HLSL_XYZ_MASK,
            false,
            coefficient,
            sizeof(coefficient));
        format_operand_hlsl(
            ctx, &strength_operand, false, false, 16, false, strength, sizeof(strength));
        for (int neutral = 0; neutral < 2; ++neutral) {
            const DXBCOperand *destination =
                &source[result_instructions[2 * channel + neutral]].operands[0];
            char result[256];
            format_native_dest_operand_hlsl(
                ctx, destination, destination->destination_mask, false, result, sizeof(result));
            const HLSLBackingStorage storage =
                hlsl_operand_backing_storage(ctx, destination, destination->destination_mask, true);
            if (storage == HLSL_BACKING_STORAGE_MIXED || storage == HLSL_BACKING_STORAGE_INVALID) {
                ctx->sb->failed = true;
            }
            if (ctx->sb->failed) {
                return true;
            }
            const char *cast = storage == HLSL_BACKING_STORAGE_UINT
                                   ? "asuint("
                                   : (storage == HLSL_BACKING_STORAGE_SINT ? "asint(" : "");
            const char *direction = neutral ? "float3(0.0f, 0.0f, 0.0f)" : normal;
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_append(ctx->sb, "{\n");
            ctx->indent += 4;
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb, "float dxbc_lobe_energy = max(0.0f, %s);\n", strength);
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb, "float3 dxbc_lobe_half = 0.5f * %s;\n", coefficient);
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_append(ctx->sb, "float dxbc_lobe_length = length(dxbc_lobe_half);\n");
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                "float dxbc_lobe_angle = saturate(dot(normalize(dxbc_lobe_half), %s) * 0.5f + 0.5f);\n",
                direction);
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_append(ctx->sb,
                "float dxbc_lobe_exponent = 1.0f + 2.0f * dxbc_lobe_length / dxbc_lobe_energy;\n");
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_append(ctx->sb,
                "float dxbc_lobe_base = (1.0f - dxbc_lobe_length / dxbc_lobe_energy) / "
                "(1.0f + dxbc_lobe_length / dxbc_lobe_energy);\n");
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                "%s = %sdxbc_lobe_energy * (dxbc_lobe_base + (1.0f - dxbc_lobe_base) * "
                "(dxbc_lobe_exponent + 1.0f) * pow(dxbc_lobe_angle, dxbc_lobe_exponent))%s;\n",
                result,
                cast,
                cast[0] ? ")" : "");
            ctx->indent -= 4;
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_append(ctx->sb, "}\n");
        }
    }
    return true;
}

bool emit_compiler_dot_sum_triplet(HLSLEmitterContext *ctx, int instruction) {
    if (!ctx || !ctx->program || instruction < 0 ||
        instruction >= ctx->program->instruction_count || !ctx->compiler_model.dot_sum_triplets ||
        !ctx->compiler_model.dot_sum_triplets[instruction]) {
        return false;
    }
    const USILInstruction *source = ctx->program->instructions + instruction;
    static const int dot_indices[3] = {0, 2, 3};
    static const int add_indices[3] = {1, 5, 4};
    char input[256];
    char rows[3][256];
    char offsets[3][256];
    char result[256];
    format_operand_hlsl(
        ctx, &source[0].operands[2], false, false, HLSL_XYZW_MASK, false, input, sizeof(input));
    for (int item = 0; item < 3; ++item) {
        format_operand_hlsl(ctx,
            &source[dot_indices[item]].operands[1],
            false,
            false,
            HLSL_XYZW_MASK,
            false,
            rows[item],
            sizeof(rows[item]));
        format_operand_hlsl(ctx,
            &source[add_indices[item]].operands[2],
            false,
            false,
            16,
            false,
            offsets[item],
            sizeof(offsets[item]));
    }
    DXBCOperand destination = source[1].operands[0];
    const int mask = destination.destination_mask * 7;
    destination.destination_mask = (uint8_t)mask;
    format_native_dest_operand_hlsl(ctx, &destination, mask, false, result, sizeof(result));
    const HLSLBackingStorage storage = hlsl_operand_backing_storage(ctx, &destination, mask, true);
    if (storage == HLSL_BACKING_STORAGE_MIXED || storage == HLSL_BACKING_STORAGE_INVALID) {
        ctx->sb->failed = true;
    }
    if (ctx->sb->failed) {
        return true;
    }
    const char *cast = storage == HLSL_BACKING_STORAGE_UINT
                           ? "asuint("
                           : (storage == HLSL_BACKING_STORAGE_SINT ? "asint(" : "");
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = %sfloat3(dot(%s, %s), dot(%s, %s), dot(%s, %s)) + float3(%s, %s, %s)%s;\n",
        result,
        cast,
        rows[0],
        input,
        rows[1],
        input,
        rows[2],
        input,
        offsets[0],
        offsets[1],
        offsets[2],
        cast[0] ? ")" : "");
    return true;
}

static void emit_stereo_screen_position(
    HLSLEmitterContext *ctx, int start, const HLSLCompilerScreenProjection *position) {
    const USILInstruction *instruction = ctx->program->instructions + start;
    const int tail = position->kind == HLSL_COMPILER_SCREEN_PROJECTION_STEREO_SCRATCH ? 4 : 3;
    DXBCOperand clip_operand = instruction[tail + 3].operands[1];
    DXBCOperand scale_operand = instruction[tail + 2].operands[2];
    DXBCOperand output_operand = instruction[tail + 2].operands[0];
    for (int lane = 0; lane < 4; ++lane) {
        clip_operand.swizzle[lane] = (uint8_t)lane;
        scale_operand.swizzle[lane] = (uint8_t)lane;
    }
    /* The removed MOV copies raw index bits. Reuse the ordinary operand
     * formatter so integer and float cbuffer shells retain that distinction. */
    DXBCOperand eye_operand = {0};
    if (position->kind != HLSL_COMPILER_SCREEN_PROJECTION_STEREO_SPLIT) {
        eye_operand = instruction[tail].operands[1];
        scale_operand.rel_op1 = &eye_operand;
    }
    output_operand.destination_mask = HLSL_XYZW_MASK;
    char clip[128];
    char projection[256];
    char scale[512];
    char output[128];
    format_operand_hlsl(
        ctx, &clip_operand, false, false, HLSL_XYZW_MASK, false, clip, sizeof(clip));
    format_operand_hlsl(
        ctx, &instruction[0].operands[2], false, false, 16, false, projection, sizeof(projection));
    format_operand_hlsl(
        ctx, &scale_operand, false, false, HLSL_XYZW_MASK, false, scale, sizeof(scale));
    format_dest_operand_hlsl(
        ctx, &output_operand, false, false, HLSL_XYZW_MASK, false, output, sizeof(output));
    if (ctx->sb->failed) {
        return;
    }
    const char *name = position->local_name;
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float4 %s = %s * 0.5f;\n", name, clip);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(
        ctx->sb, "%s.xy = float2(%s.x, %s.y * %s) + %s.w;\n", name, name, name, projection, name);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s.zw = (%s).zw;\n", name, clip);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(
        ctx->sb, "%s.xy = %s.xy * (%s).xy + (%s).zw * %s.w;\n", name, name, scale, scale, name);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s = %s;\n", output, name);
}

static void emit_paired_screen_position(
    HLSLEmitterContext *ctx, int start, const HLSLCompilerScreenProjection *position) {
    const USILInstruction *instruction = ctx->program->instructions + start;
    const bool single = position->kind == HLSL_COMPILER_SCREEN_PROJECTION_SINGLE_HALF;
    const USILInstruction *projection_instruction =
        single ? instruction + 1
        : position->kind == HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_INTERLEAVED
            ? ctx->program->instructions + position->projection_instruction
            : instruction + 2;
    DXBCOperand clip_operand = instruction[0].operands[1];
    for (int lane = 0; lane < 4; ++lane) {
        clip_operand.swizzle[lane] = (uint8_t)lane;
    }
    char clip[128];
    char projection[256];
    char shadow[128];
    char screen[128];
    format_operand_hlsl(
        ctx, &clip_operand, false, false, HLSL_XYZW_MASK, false, clip, sizeof(clip));
    format_operand_hlsl(ctx,
        &projection_instruction[0].operands[2],
        false,
        false,
        16,
        false,
        projection,
        sizeof(projection));
    if (!single) {
        format_dest_operand_hlsl(
            ctx, &instruction[1].operands[0], false, false, 16 | 32, false, shadow, sizeof(shadow));
    }
    format_native_dest_operand_hlsl(
        ctx, &projection_instruction[2].operands[0], 16 | 32, false, screen, sizeof(screen));
    if (ctx->sb->failed) {
        return;
    }
    const char *name = position->local_name;
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float4 %s = %s * 0.5f;\n", name, clip);
    if (!single) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = (%s).xy * float2(0.5f, -0.5f) + %s.w;\n", shadow, clip, name);
    }
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s.y *= %s;\n", name, projection);
    if (single) {
        const HLSLBackingStorage storage = hlsl_operand_backing_storage(
            ctx, &projection_instruction[2].operands[0], 16 | 32, true);
        const char *cast = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                           : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                                  : "";
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(
            ctx->sb, "%s = %s%s.xy + %s.ww%s;\n", screen, cast, name, name, cast[0] ? ")" : "");
        return;
    }
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s.xy += %s.w;\n", name, name);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s = %s.xy;\n", screen, name);
}

static void emit_paired_stereo_screen_position(
    HLSLEmitterContext *ctx, int start, const HLSLCompilerScreenProjection *position) {
    const USILInstruction *instruction = ctx->program->instructions + start;
    const bool aliased = position->kind == HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO_ALIASED;
    const int scale_instruction = aliased ? 7 : 4;
    const bool interleaved =
        position->kind == HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO_INTERLEAVED;
    const int projection_instruction =
        interleaved ? position->projection_instruction - start : (aliased ? 4 : 5);
    const int shadow_instruction = aliased ? 8 : 4;
    const int screen_instruction = interleaved ? projection_instruction + 3 : (aliased ? 7 : 8);
    DXBCOperand clip_operand = instruction[0].operands[1];
    DXBCOperand scale_operand = instruction[scale_instruction].operands[2];
    DXBCOperand eye_operand = instruction[2].operands[1];
    for (int lane = 0; lane < 4; ++lane) {
        clip_operand.swizzle[lane] = (uint8_t)lane;
        scale_operand.swizzle[lane] = (uint8_t)lane;
    }
    scale_operand.rel_op1 = &eye_operand;
    char clip[128];
    char scale[512];
    char projection[256];
    char shadow[128];
    char screen[128];
    char homogeneous[160];
    format_operand_hlsl(
        ctx, &clip_operand, false, false, HLSL_XYZW_MASK, false, clip, sizeof(clip));
    format_operand_hlsl(
        ctx, &scale_operand, false, false, HLSL_XYZW_MASK, false, scale, sizeof(scale));
    format_operand_hlsl(ctx,
        &instruction[projection_instruction].operands[2],
        false,
        false,
        16,
        false,
        projection,
        sizeof(projection));
    format_dest_operand_hlsl(ctx,
        &instruction[shadow_instruction].operands[0],
        false,
        false,
        16 | 32,
        false,
        shadow,
        sizeof(shadow));
    format_dest_operand_hlsl(ctx,
        &instruction[screen_instruction].operands[0],
        false,
        false,
        16 | 32,
        false,
        screen,
        sizeof(screen));
    if (aliased) {
        format_operand_hlsl(ctx,
            &instruction[3].operands[1],
            false,
            false,
            16,
            false,
            homogeneous,
            sizeof(homogeneous));
    } else {
        hlsl_format_checked(ctx, homogeneous, sizeof(homogeneous), "(%s).w", clip);
    }
    if (ctx->sb->failed) {
        return;
    }
    const char *name = position->local_name;
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "float4 %s = %s * 0.5f;\n", name, clip);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb,
        "%s = ((%s).xy * float2(0.5f, -0.5f) + %s.w) * (%s).xy + (%s).zw * %s;\n",
        shadow,
        clip,
        name,
        scale,
        scale,
        homogeneous);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s.y *= %s;\n", name, projection);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(ctx->sb, "%s.xy += %s.w;\n", name, name);
    sb_append_spaces(ctx->sb, ctx->indent);
    sb_appendf(
        ctx->sb, "%s = %s.xy * (%s).xy + (%s).zw * %s;\n", screen, name, scale, scale, homogeneous);
}

bool emit_compiler_screen_position_lowering(HLSLEmitterContext *ctx,
                                            int instruction_index) {
    if (!ctx ||
        instruction_index < 0 ||
        instruction_index >= ctx->program->instruction_count)
        return false;
    if (ctx->compiler_model.screen_projections) {
        const HLSLCompilerScreenProjection *position =
            &ctx->compiler_model.screen_projections[instruction_index];
        if (position->valid) {
            if (position->kind == HLSL_COMPILER_SCREEN_PROJECTION_SINGLE_HALF ||
                position->kind == HLSL_COMPILER_SCREEN_PROJECTION_PAIRED ||
                position->kind == HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_INTERLEAVED) {
                emit_paired_screen_position(ctx, instruction_index, position);
            } else if (position->kind == HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO ||
                       position->kind == HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO_ALIASED ||
                       position->kind ==
                           HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO_INTERLEAVED) {
                emit_paired_stereo_screen_position(ctx, instruction_index, position);
            } else {
                emit_stereo_screen_position(ctx, instruction_index, position);
            }
            return true;
        }
    }
    if (ctx->compiler_model.interleaved_projection_packs) {
        const HLSLCompilerInterleavedProjectionPack *pack =
            &ctx->compiler_model.interleaved_projection_packs[
                instruction_index];
        if (pack->valid) {
            if (pack->phase == 0) {
                const USILInstruction *scale =
                    &ctx->program->instructions[pack->scale_instruction];
                const USILInstruction *add =
                    &ctx->program->instructions[pack->add_instruction];
                const int full_mask = 16 | 32 | 64 | 128;
                char clip[128];
                char projection[256];
                char output[128];
                format_dest_operand_hlsl(
                    ctx, &scale->operands[0], false, false, full_mask,
                    false, clip, sizeof(clip));
                format_operand_hlsl(
                    ctx, &scale->operands[2], false, false, 16, false,
                    projection, sizeof(projection));
                format_dest_operand_hlsl(
                    ctx, &add->operands[0], false, false, 64 | 128,
                    false, output, sizeof(output));
                if (ctx->sb->failed) return true;
                sb_append_spaces(ctx->sb, ctx->indent);
                sb_appendf(ctx->sb,
                           "float4 dxbc_compiler_projection_pack_%d = "
                           "%s * 0.5f;\n",
                           pack->scale_instruction, clip);
                sb_append_spaces(ctx->sb, ctx->indent);
                sb_appendf(ctx->sb,
                           "dxbc_compiler_projection_pack_%d.y *= %s;\n",
                           pack->scale_instruction, projection);
                sb_append_spaces(ctx->sb, ctx->indent);
                sb_appendf(ctx->sb,
                           "dxbc_compiler_projection_pack_%d.xy += "
                           "dxbc_compiler_projection_pack_%d.w;\n",
                           pack->scale_instruction,
                           pack->scale_instruction);
                sb_append_spaces(ctx->sb, ctx->indent);
                sb_appendf(ctx->sb,
                           "%s = dxbc_compiler_projection_pack_%d.xy;\n",
                           output, pack->scale_instruction);
                sb_append_spaces(ctx->sb, ctx->indent);
                sb_appendf(ctx->sb, "%s.y *= %s;\n", clip,
                           projection);
            }
            return true;
        }
    }
    if (!ctx->compiler_model.screen_positions) return false;
    const HLSLCompilerScreenPosition *position =
        &ctx->compiler_model.screen_positions[instruction_index];
    if (!position->valid) return false;

    const USILInstruction *clip =
        &ctx->program->instructions[position->clip_instruction];
    const USILInstruction *copy = clip + 1;
    const USILInstruction *screen =
        &ctx->program->instructions[position->screen_instruction];
    const int full_mask = 16 | 32 | 64 | 128;

    if (position->phase == 0) {
        const bool clip_add = clip->opcode == USIL_OP_ADD;
        char matrix_row[256];
        char homogeneous_weight[128];
        char accumulator[128];
        char output[128];
        format_operand_hlsl(ctx,
            &clip->operands[clip_add ? 2 : 1],
            false,
            false,
            full_mask,
            false,
            matrix_row,
            sizeof(matrix_row));
        if (!clip_add) {
            format_operand_hlsl(ctx,
                &clip->operands[2],
                false,
                false,
                16,
                false,
                homogeneous_weight,
                sizeof(homogeneous_weight));
        }
        format_operand_hlsl(ctx,
            &clip->operands[clip_add ? 1 : 3],
            false,
            false,
            full_mask,
            false,
            accumulator,
            sizeof(accumulator));
        format_dest_operand_hlsl(ctx, &copy->operands[0], false, false,
                                 full_mask, false, output,
                                 sizeof(output));
        if (ctx->sb->failed) return true;

        sb_append_spaces(ctx->sb, ctx->indent);
        if (clip_add) {
            sb_appendf(ctx->sb,
                "float4 dxbc_compiler_clip_%d = %s + %s;\n",
                position->clip_instruction,
                accumulator,
                matrix_row);
        } else {
            sb_appendf(ctx->sb,
                "float4 dxbc_compiler_clip_%d = %s * %s + %s;\n",
                position->clip_instruction,
                matrix_row,
                homogeneous_weight,
                accumulator);
        }
        if (position->preserve_clip_storage) {
            const HLSLBackingStorage storage =
                compiler_screen_clip_storage(ctx, &clip->operands[0]);
            if (storage != HLSL_BACKING_STORAGE_FLOAT && storage != HLSL_BACKING_STORAGE_UINT) {
                ctx->sb->failed = true;
                return true;
            }
            char physical[256];
            format_native_dest_operand_hlsl(
                ctx, &clip->operands[0], full_mask, false, physical, sizeof(physical));
            if (ctx->sb->failed) {
                return true;
            }
            const char *cast = storage == HLSL_BACKING_STORAGE_UINT ? "asuint(" : "";
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                "%s = %sdxbc_compiler_clip_%d%s;\n",
                physical,
                cast,
                position->clip_instruction,
                cast[0] ? ")" : "");
        }
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = dxbc_compiler_clip_%d;\n", output,
                   position->clip_instruction);
        return true;
    }

    if (position->phase == 2) {
        const USILInstruction *copy_instruction =
            &ctx->program->instructions[instruction_index];
        char output[128];
        char swizzle[8];
        int output_mask = copy_instruction->operands[0].destination_mask;
        format_dest_operand_hlsl(ctx, &copy_instruction->operands[0],
                                 false, false, output_mask, false,
                                 output, sizeof(output));
        if (!format_swizzle_hlsl(&copy_instruction->operands[1],
                                 output_mask, false, swizzle,
                                 sizeof(swizzle))) {
            ctx->sb->failed = true;
            return true;
        }
        if (ctx->sb->failed) return true;
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = dxbc_compiler_clip_%d%s;\n", output,
                   position->clip_instruction, swizzle);
        return true;
    }

    if (position->phase == 1) {
        char projection_sign[256];
        int output_offset =
            compiler_screen_pattern_is_inplace(position->pattern)
                ? position->screen_instruction_count - 1
                : position->screen_instruction_count - 2;
        DXBCOperand output_operand = screen[output_offset].operands[0];
        int output_mask = output_operand.destination_mask;
        if (!compiler_screen_pattern_is_inplace(position->pattern)) {
            output_operand.destination_mask = (uint8_t)full_mask;
            output_mask = full_mask;
        }
        char output[128];
        format_operand_hlsl(ctx, &screen[0].operands[2], false, false,
                            16, false, projection_sign,
                            sizeof(projection_sign));
        format_dest_operand_hlsl(ctx, &output_operand, false, false,
                                 output_mask, false, output,
                                 sizeof(output));
        if (ctx->sb->failed) return true;

        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
                   "float4 dxbc_compiler_screen_%d = "
                   "dxbc_compiler_clip_%d * 0.5f;\n",
                   position->clip_instruction,
                   position->clip_instruction);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
                   "dxbc_compiler_screen_%d.y *= %s;\n",
                   position->clip_instruction, projection_sign);
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb,
                   "dxbc_compiler_screen_%d.xy += "
                   "dxbc_compiler_screen_%d.w;\n",
                   position->clip_instruction,
                   position->clip_instruction);
        if (!compiler_screen_pattern_is_inplace(position->pattern)) {
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                       "dxbc_compiler_screen_%d.zw = "
                       "dxbc_compiler_clip_%d.zw;\n",
                       position->clip_instruction,
                       position->clip_instruction);
        }
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = dxbc_compiler_screen_%d%s;\n", output,
                   position->clip_instruction,
                   compiler_screen_pattern_is_inplace(position->pattern)
                       ? ".xy"
                       : "");
        return true;
    }

    return false;
}

void free_d3dcompiler_model(HLSLEmitterContext *ctx) {
    free(ctx->compiler_model.swap_binary_operands);
    free(ctx->compiler_model.preserve_vector_output);
    free(ctx->compiler_model.tangent_frames);
    free(ctx->compiler_model.screen_positions);
    free(ctx->compiler_model.screen_projections);
    free(ctx->compiler_model.interleaved_projection_packs);
    free(ctx->compiler_model.split_matrix_transforms);
    free(ctx->compiler_model.lobe_starts);
    free(ctx->compiler_model.tent_starts);
    free(ctx->compiler_model.dot_sum_triplets);
    free(ctx->compiler_model.claim_owner);
    ctx->compiler_model.swap_binary_operands = NULL;
    ctx->compiler_model.preserve_vector_output = NULL;
    ctx->compiler_model.tangent_frames = NULL;
    ctx->compiler_model.screen_positions = NULL;
    ctx->compiler_model.screen_projections = NULL;
    ctx->compiler_model.interleaved_projection_packs = NULL;
    ctx->compiler_model.split_matrix_transforms = NULL;
    ctx->compiler_model.lobe_starts = NULL;
    ctx->compiler_model.tent_starts = NULL;
    ctx->compiler_model.dot_sum_triplets = NULL;
    ctx->compiler_model.claim_owner = NULL;
    ctx->compiler_model.replacement_count = 0;
    ctx->compiler_model.conflict_count = 0;
    ctx->compiler_model.sampled_color_output = false;
}
