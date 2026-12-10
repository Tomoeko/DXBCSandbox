#include "translation/hlsl_emitter_internal.h"
#include "translation/hlsl_emitter_ops_internal.h"
#include "fixtures/compiler_lobe_fixture.h"
#include "fixtures/compiler_tent_fixture.h"
#include "fixtures/compiler_gradient_fixture.h"
#include "fixtures/compiler_sampled_color_fixture.h"
#include "dxbc/dxbc_document.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
                __FILE__, __LINE__, #condition); \
        return 1; \
    } \
} while (0)

enum {
    MASK_X = 0x10,
    MASK_Y = 0x20,
    MASK_Z = 0x40,
    MASK_W = 0x80,
    MASK_XY = 0x30,
    MASK_XYZ = 0x70,
    MASK_XYZW = 0xf0,
};

static void init_register_operand(DXBCOperand *operand,
                                  DXBCOperandType type,
                                  int register_index) {
    memset(operand, 0, sizeof(*operand));
    operand->type = type;
    operand->register_index = register_index;
    operand->swizzle_mode = 1;
    operand->swizzle[0] = 0;
    operand->swizzle[1] = 1;
    operand->swizzle[2] = 2;
    operand->swizzle[3] = 3;
    operand->register_index_dim = 1;
    operand->index_has_immediate[0] = true;
    operand->index_values[0] = (uint32_t)register_index;
}

static void init_cbuffer_operand(DXBCOperand *operand, int buffer, int row) {
    init_register_operand(operand, OPERAND_TYPE_CONSTANT_BUFFER, buffer);
    operand->register_index_dim = 2;
    operand->index_has_immediate[1] = true;
    operand->index_values[1] = (uint32_t)row;
    operand->rel_offset0 = row;
}

static void init_half_scalar(DXBCOperand *operand) {
    memset(operand, 0, sizeof(*operand));
    operand->type = OPERAND_TYPE_IMMEDIATE32;
    operand->swizzle_mode = 2;
    operand->imm_value_count = 1;
    operand->immediate_word_count = 1;
    operand->imm_values[0] = 0x3f000000u;
    operand->immediate_words[0] = 0x3f000000u;
}

static void init_half_vector(DXBCOperand *operand, bool include_w) {
    memset(operand, 0, sizeof(*operand));
    operand->type = OPERAND_TYPE_IMMEDIATE32;
    operand->imm_value_count = 4;
    operand->immediate_word_count = 4;
    operand->imm_values[0] = 0x3f000000u;
    operand->imm_values[2] = 0x3f000000u;
    operand->imm_values[3] = include_w ? 0x3f000000u : 0u;
    memcpy(operand->immediate_words, operand->imm_values,
           sizeof(operand->imm_values));
}

static void set_swizzle(DXBCOperand *operand, int x, int y, int z, int w) {
    operand->swizzle_mode = 1;
    operand->swizzle[0] = (uint8_t)x;
    operand->swizzle[1] = (uint8_t)y;
    operand->swizzle[2] = (uint8_t)z;
    operand->swizzle[3] = (uint8_t)w;
}

static void set_replicate(DXBCOperand *operand, int component) {
    operand->swizzle_mode = 2;
    operand->swizzle[0] = (uint8_t)component;
    operand->swizzle[1] = (uint8_t)component;
    operand->swizzle[2] = (uint8_t)component;
    operand->swizzle[3] = (uint8_t)component;
}

static void init_instruction(USILInstruction *instruction,
                             USILOpcode opcode, int operand_count) {
    memset(instruction, 0, sizeof(*instruction));
    instruction->opcode = opcode;
    instruction->operand_count = operand_count;
}

static void init_program(USILProgram *program,
                         USILInstruction *instructions, int count,
                         int temp_count) {
    memset(program, 0, sizeof(*program));
    snprintf(program->shader_type_model, sizeof(program->shader_type_model),
             "vs_4_0");
    program->program_type = DXBC_PROGRAM_TYPE_VERTEX;
    program->temp_count = temp_count;
    program->instructions = instructions;
    program->instruction_count = count;
    program->instruction_alloc = count;
}

static int model_swaps_binary(const USILProgram *program, int instruction,
                              bool expected);

static void init_tangent_frame_program(USILProgram *program,
                                       USILInstruction instructions[20]) {
    memset(instructions, 0, sizeof(*instructions) * 20u);

    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[0].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_INPUT, 1);
    set_replicate(&instructions[0].operands[1], 1);
    init_cbuffer_operand(&instructions[0].operands[2], 1, 1);
    set_swizzle(&instructions[0].operands[2], 1, 2, 0, 0);

    init_instruction(&instructions[1], USIL_OP_MAD, 4);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[1].operands[0].destination_mask = MASK_XYZ;
    init_cbuffer_operand(&instructions[1].operands[1], 1, 0);
    set_swizzle(&instructions[1].operands[1], 1, 2, 0, 0);
    init_register_operand(&instructions[1].operands[2], OPERAND_TYPE_INPUT, 1);
    set_replicate(&instructions[1].operands[2], 0);
    init_register_operand(&instructions[1].operands[3], OPERAND_TYPE_TEMP, 1);

    init_instruction(&instructions[2], USIL_OP_MAD, 4);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[2].operands[0].destination_mask = MASK_XYZ;
    init_cbuffer_operand(&instructions[2].operands[1], 1, 2);
    set_swizzle(&instructions[2].operands[1], 1, 2, 0, 0);
    init_register_operand(&instructions[2].operands[2], OPERAND_TYPE_INPUT, 1);
    set_replicate(&instructions[2].operands[2], 2);
    init_register_operand(&instructions[2].operands[3], OPERAND_TYPE_TEMP, 1);

    init_instruction(&instructions[3], USIL_OP_DP3, 3);
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[3].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[3].operands[1], OPERAND_TYPE_TEMP, 1);
    init_register_operand(&instructions[3].operands[2], OPERAND_TYPE_TEMP, 1);

    init_instruction(&instructions[4], USIL_OP_RSQ, 2);
    init_register_operand(&instructions[4].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[4].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[4].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[4].operands[1], 3);

    init_instruction(&instructions[5], USIL_OP_MUL, 3);
    init_register_operand(&instructions[5].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[5].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[5].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[5].operands[1], 3);
    init_register_operand(&instructions[5].operands[2], OPERAND_TYPE_TEMP, 1);

    init_instruction(&instructions[6], USIL_OP_MUL, 3);
    init_register_operand(&instructions[6].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[6].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[6].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[6].operands[1], 2, 0, 1, 0);
    init_register_operand(&instructions[6].operands[2], OPERAND_TYPE_TEMP, 1);

    init_instruction(&instructions[7], USIL_OP_MAD, 4);
    init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[7].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[7].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[7].operands[1], 1, 2, 0, 0);
    init_register_operand(&instructions[7].operands[2], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[7].operands[2], 1, 2, 0, 0);
    init_register_operand(&instructions[7].operands[3], OPERAND_TYPE_TEMP, 2);
    instructions[7].operands[3].has_neg = true;

    init_instruction(&instructions[8], USIL_OP_MUL, 3);
    init_register_operand(&instructions[8].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[8].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[8].operands[1], OPERAND_TYPE_INPUT, 1);
    set_replicate(&instructions[8].operands[1], 3);
    init_cbuffer_operand(&instructions[8].operands[2], 1, 9);
    set_replicate(&instructions[8].operands[2], 3);

    init_instruction(&instructions[9], USIL_OP_MUL, 3);
    init_register_operand(&instructions[9].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[9].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[9].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[9].operands[1], 3);
    init_register_operand(&instructions[9].operands[2], OPERAND_TYPE_TEMP, 2);

    static const int output_registers[9] = {6, 6, 6, 7, 8, 7, 8, 7, 8};
    static const int output_lanes[9] = {1, 2, 0, 0, 0, 2, 2, 1, 1};
    static const int source_registers[9] = {2, 0, 1, 1, 1, 0, 0, 2, 2};
    static const int source_lanes[9] = {0, 0, 2, 0, 1, 1, 2, 1, 2};
    for (int item = 0; item < 9; item++) {
        USILInstruction *move = &instructions[10 + item];
        init_instruction(move, USIL_OP_MOV, 2);
        init_register_operand(&move->operands[0], OPERAND_TYPE_OUTPUT,
                              output_registers[item]);
        move->operands[0].destination_mask = (uint8_t)(16 << output_lanes[item]);
        init_register_operand(&move->operands[1], OPERAND_TYPE_TEMP,
                              source_registers[item]);
        set_replicate(&move->operands[1], source_lanes[item]);
    }
    init_instruction(&instructions[19], USIL_OP_RET, 0);
    init_program(program, instructions, 20, 3);
}

static int verify_tangent_frame_inverse_is_mutation_safe(void) {
    USILInstruction instructions[20];
    USILProgram program;
    init_tangent_frame_program(&program, instructions);
    CHECK(hlsl_compiler_tangent_frame_matches(&program, 0));

    instructions[1].operands[1].rel_offset0 = 2;
    instructions[1].operands[1].index_values[1] = 2u;
    CHECK(!hlsl_compiler_tangent_frame_matches(&program, 0));
    instructions[1].operands[1].rel_offset0 = 0;
    instructions[1].operands[1].index_values[1] = 0u;
    CHECK(hlsl_compiler_tangent_frame_matches(&program, 0));

    instructions[4].opcode = USIL_OP_RCP;
    CHECK(!hlsl_compiler_tangent_frame_matches(&program, 0));
    instructions[4].opcode = USIL_OP_RSQ;
    CHECK(hlsl_compiler_tangent_frame_matches(&program, 0));

    instructions[7].operands[3].has_neg = false;
    CHECK(!hlsl_compiler_tangent_frame_matches(&program, 0));
    instructions[7].operands[3].has_neg = true;
    instructions[6].operands[1].swizzle[0] = 1;
    CHECK(!hlsl_compiler_tangent_frame_matches(&program, 0));
    instructions[6].operands[1].swizzle[0] = 2;
    CHECK(hlsl_compiler_tangent_frame_matches(&program, 0));

    instructions[18].operands[0].destination_mask = MASK_Z;
    CHECK(!hlsl_compiler_tangent_frame_matches(&program, 0));
    instructions[18].operands[0].destination_mask = MASK_Y;
    CHECK(hlsl_compiler_tangent_frame_matches(&program, 0));
    return 0;
}

typedef enum ScreenPattern {
    SCREEN_COMBINED,
    SCREEN_SPLIT,
    SCREEN_INPLACE,
    SCREEN_INPLACE_SCRATCH,
} ScreenPattern;

static int init_screen_program(USILProgram *program,
                               USILInstruction instructions[10],
                               ScreenPattern pattern, bool intermediate_copy,
                               bool post_read) {
    memset(instructions, 0, sizeof(*instructions) * 10u);
    init_instruction(&instructions[0], USIL_OP_MAD, 4);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_XYZW;
    init_cbuffer_operand(&instructions[0].operands[1], 3, 20);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[0].operands[2], 3);
    init_register_operand(&instructions[0].operands[3], OPERAND_TYPE_TEMP, 2);

    init_instruction(&instructions[1], USIL_OP_MOV, 2);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_OUTPUT, 0);
    instructions[1].operands[0].destination_mask = MASK_XYZW;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 0);

    int start = 2;
    if (intermediate_copy) {
        init_instruction(&instructions[start], USIL_OP_MOV, 2);
        init_register_operand(&instructions[start].operands[0],
                              OPERAND_TYPE_OUTPUT, 7);
        instructions[start].operands[0].destination_mask = MASK_X;
        init_register_operand(&instructions[start].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[start].operands[1], 0);
        start++;
    }

    int cursor = start;
    if (pattern == SCREEN_COMBINED) {
        init_instruction(&instructions[cursor], USIL_OP_MUL, 3);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, 0);
        instructions[cursor].operands[0].destination_mask = MASK_Y;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[cursor].operands[1], 1);
        init_cbuffer_operand(&instructions[cursor].operands[2], 4, 0);
        set_replicate(&instructions[cursor].operands[2], 0);
        cursor++;

        init_instruction(&instructions[cursor], USIL_OP_MUL, 3);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, 3);
        instructions[cursor].operands[0].destination_mask =
            MASK_X | MASK_Z | MASK_W;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        set_swizzle(&instructions[cursor].operands[1], 0, 0, 3, 1);
        init_half_vector(&instructions[cursor].operands[2], true);
        cursor++;
    } else if (pattern == SCREEN_SPLIT) {
        init_instruction(&instructions[cursor], USIL_OP_MUL, 3);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, 3);
        instructions[cursor].operands[0].destination_mask = MASK_X;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[cursor].operands[1], 1);
        init_cbuffer_operand(&instructions[cursor].operands[2], 4, 0);
        set_replicate(&instructions[cursor].operands[2], 0);
        cursor++;

        init_instruction(&instructions[cursor], USIL_OP_MUL, 3);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, 3);
        instructions[cursor].operands[0].destination_mask = MASK_W;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 3);
        set_replicate(&instructions[cursor].operands[1], 0);
        init_half_scalar(&instructions[cursor].operands[2]);
        cursor++;

        init_instruction(&instructions[cursor], USIL_OP_MUL, 3);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, 3);
        instructions[cursor].operands[0].destination_mask = MASK_X | MASK_Z;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        set_swizzle(&instructions[cursor].operands[1], 0, 0, 3, 0);
        init_half_vector(&instructions[cursor].operands[2], false);
        cursor++;
    } else {
        const bool scratch = pattern == SCREEN_INPLACE_SCRATCH;
        init_instruction(&instructions[cursor], USIL_OP_MUL, 3);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, scratch ? 3 : 0);
        instructions[cursor].operands[0].destination_mask =
            scratch ? MASK_X : MASK_Y;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[cursor].operands[1], 1);
        init_cbuffer_operand(&instructions[cursor].operands[2], 4, 0);
        set_replicate(&instructions[cursor].operands[2], 0);
        cursor++;

        init_instruction(&instructions[cursor], USIL_OP_MUL, 3);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, 0);
        instructions[cursor].operands[0].destination_mask = MASK_X | MASK_Z;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        set_swizzle(&instructions[cursor].operands[1], 0, 0, 3, 0);
        init_half_vector(&instructions[cursor].operands[2], false);
        cursor++;

        init_instruction(&instructions[cursor], USIL_OP_MUL, 3);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, 0);
        instructions[cursor].operands[0].destination_mask = MASK_W;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, scratch ? 3 : 0);
        set_replicate(&instructions[cursor].operands[1], scratch ? 0 : 1);
        init_half_scalar(&instructions[cursor].operands[2]);
        cursor++;
    }

    if (pattern == SCREEN_COMBINED || pattern == SCREEN_SPLIT) {
        init_instruction(&instructions[cursor], USIL_OP_MOV, 2);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_OUTPUT, 4);
        instructions[cursor].operands[0].destination_mask = MASK_Z | MASK_W;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        cursor++;
    }

    init_instruction(&instructions[cursor], USIL_OP_ADD, 3);
    init_register_operand(&instructions[cursor].operands[0],
                          OPERAND_TYPE_OUTPUT, 4);
    instructions[cursor].operands[0].destination_mask = MASK_XY;
    init_register_operand(&instructions[cursor].operands[1],
                          OPERAND_TYPE_TEMP,
                          (pattern == SCREEN_COMBINED ||
                           pattern == SCREEN_SPLIT) ? 3 : 0);
    set_replicate(&instructions[cursor].operands[1], 2);
    init_register_operand(&instructions[cursor].operands[2],
                          OPERAND_TYPE_TEMP,
                          (pattern == SCREEN_COMBINED ||
                           pattern == SCREEN_SPLIT) ? 3 : 0);
    set_swizzle(&instructions[cursor].operands[2], 0, 3, 0, 0);
    cursor++;

    if (post_read) {
        init_instruction(&instructions[cursor], USIL_OP_MOV, 2);
        init_register_operand(&instructions[cursor].operands[0],
                              OPERAND_TYPE_TEMP, 5);
        instructions[cursor].operands[0].destination_mask = MASK_X;
        init_register_operand(&instructions[cursor].operands[1],
                              OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[cursor].operands[1], 0);
        cursor++;
    }
    init_instruction(&instructions[cursor++], USIL_OP_RET, 0);
    init_program(program, instructions, cursor, 6);
    return start;
}

static int verify_screen_position_inverses_are_mutation_safe(void) {
    USILInstruction instructions[10];
    USILProgram program;
    int screen = -1;
    for (int pattern = SCREEN_COMBINED;
         pattern <= SCREEN_INPLACE_SCRATCH; pattern++) {
        int expected = init_screen_program(&program, instructions,
                                           (ScreenPattern)pattern,
                                           true, false);
        CHECK(hlsl_compiler_screen_position_matches(&program, 0, &screen));
        CHECK(screen == expected);
    }

    int start = init_screen_program(&program, instructions,
                                    SCREEN_COMBINED, true, false);
    instructions[start + 1].operands[2].immediate_words[0] ^= 1u;
    CHECK(!hlsl_compiler_screen_position_matches(&program, 0, &screen));
    instructions[start + 1].operands[2].immediate_words[0] ^= 1u;
    CHECK(hlsl_compiler_screen_position_matches(&program, 0, &screen));

    instructions[start + 3].operands[0].destination_mask = MASK_X;
    CHECK(!hlsl_compiler_screen_position_matches(&program, 0, &screen));
    instructions[start + 3].operands[0].destination_mask = MASK_XY;
    CHECK(hlsl_compiler_screen_position_matches(&program, 0, &screen));

    /* The intervening copy is admitted only while it is a pure consumer of
     * the still-live clip value.  Turning it into arithmetic or overwriting
     * a required clip lane invalidates the proof. */
    instructions[2].opcode = USIL_OP_ADD;
    instructions[2].operand_count = 3;
    init_register_operand(&instructions[2].operands[2], OPERAND_TYPE_TEMP, 5);
    CHECK(!hlsl_compiler_screen_position_matches(&program, 0, &screen));
    init_screen_program(&program, instructions, SCREEN_COMBINED, true, false);
    instructions[2].operands[0].type = OPERAND_TYPE_TEMP;
    instructions[2].operands[0].register_index = 0;
    instructions[2].operands[0].index_values[0] = 0u;
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 5);
    CHECK(!hlsl_compiler_screen_position_matches(&program, 0, &screen));

    init_screen_program(&program, instructions, SCREEN_INPLACE_SCRATCH,
                        false, true);
    CHECK(!hlsl_compiler_screen_position_matches(&program, 0, &screen));
    return 0;
}

static int verify_add_screen_position_inverse(void) {
    for (int pattern = SCREEN_COMBINED; pattern <= SCREEN_INPLACE_SCRATCH; ++pattern) {
        for (unsigned mutation = 0; mutation < 22; ++mutation) {
            USILInstruction instructions[10];
            USILProgram program;
            const int expected = init_screen_program(
                &program, instructions, (ScreenPattern)pattern, true, mutation == 15);
            USILInstruction *clip = &instructions[0];
            const DXBCOperand uniform = clip->operands[1];
            clip->opcode = USIL_OP_ADD;
            clip->operand_count = 3;
            clip->operands[1] = clip->operands[3];
            clip->operands[2] = uniform;
            switch (mutation) {
                case 1:
                    clip->saturate = true;
                    break;
                case 2:
                    clip->precise_mask = 1;
                    break;
                case 3:
                    clip->operands[1].has_neg = true;
                    break;
                case 4:
                    clip->operands[2].has_abs = true;
                    break;
                case 5:
                    clip->operands[2].min_precision = 1;
                    break;
                case 6:
                    clip->operands[1].swizzle[2] = 0;
                    break;
                case 7:
                    clip->operands[2].swizzle[3] = 1;
                    break;
                case 8:
                    clip->operands[0].destination_mask = MASK_XY;
                    break;
                case 9:
                    clip->operands[1].index_values[0] += 1;
                    break;
                case 10:
                    clip->operands[2].index_values[0] += 1;
                    break;
                case 11:
                    clip->operands[2].index_representations[1] = 2;
                    break;
                case 12:
                    program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
                    break;
                case 13:
                    instructions[2].operands[0].type = OPERAND_TYPE_TEMP;
                    break;
                case 14:
                    instructions[1].operands[1].swizzle[1] = 2;
                    break;
                case 16:
                    clip->operands[0].index_values[0] += 1;
                    break;
                case 17:
                    instructions[1].operands[0].index_values[0] += 1;
                    break;
                case 18:
                    instructions[1].operands[1].index_representations[0] = 2;
                    break;
                case 19:
                    clip->sync_flags = 1;
                    break;
                case 20:
                    clip->has_resource_dimension = true;
                    break;
                case 21:
                    clip->operands[2].extended_token_count = 1;
                    break;
            }
            int screen = -71;
            const bool matched = hlsl_compiler_screen_position_matches(&program, 0, &screen);
            if (matched != (mutation == 0)) {
                fprintf(stderr,
                    "screen pattern %d mutation %u matched %d\n",
                    pattern,
                    mutation,
                    matched);
            }
            CHECK(matched == (mutation == 0));
            CHECK(screen == (matched ? expected : -71));
        }
    }
    return 0;
}

static int verify_screen_position_depth_consumer(void) {
    for (int pattern = SCREEN_COMBINED; pattern <= SCREEN_INPLACE_SCRATCH; ++pattern) {
        for (unsigned mutation = 0; mutation < 8; ++mutation) {
            USILInstruction instructions[10];
            USILProgram program;
            const int expected = init_screen_program(
                &program, instructions, (ScreenPattern)pattern, true, mutation == 5);
            const DXBCOperand uniform = instructions[0].operands[1];
            instructions[0].opcode = USIL_OP_ADD;
            instructions[0].operand_count = 3;
            instructions[0].operands[1] = instructions[0].operands[3];
            instructions[0].operands[2] = uniform;
            init_instruction(&instructions[2], USIL_OP_DIV, 3);
            init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 5);
            instructions[2].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 0);
            set_replicate(&instructions[2].operands[1], 2);
            init_cbuffer_operand(&instructions[2].operands[2], 4, 0);
            set_replicate(&instructions[2].operands[2], 1);
            if (mutation == 1) {
                instructions[0].opcode = USIL_OP_MAD;
                instructions[0].operand_count = 4;
                instructions[0].operands[3] = instructions[0].operands[1];
                instructions[0].operands[1] = uniform;
                init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, 1);
                set_replicate(&instructions[0].operands[2], 3);
            }
            if (mutation == 2) {
                init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 0);
            }
            if (mutation == 3) {
                instructions[2].opcode = USIL_OP_IF;
            }
            if (mutation == 4) {
                instructions[2].opcode = USIL_OP_STORE_RAW;
            }
            if (mutation == 6) {
                init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 9);
            }
            const bool accepted = mutation == 0 || mutation == 7;
            int screen = -31;
            CHECK(hlsl_compiler_screen_position_matches(&program, 0, &screen) == accepted);
            CHECK(screen == (accepted ? expected : -31));
            if (accepted) {
                for (unsigned raw = 0; raw < 4; ++raw) {
                    HLSLEmitterContext *ctx = calloc(1, sizeof(*ctx));
                    CHECK(ctx);
                    bool skipped[10] = {0};
                    ctx->program = &program;
                    ctx->skip_instruction = skipped;
                    ctx->temp_state_count = mutation == 7 ? 0 : program.temp_count;
                    HLSLTempLaneFlags flags[4][6] = {0};
                    HLSLTempLaneNames names[6] = {0};
                    ctx->has_int_temp = flags[0];
                    ctx->has_ftoi_temp = flags[1];
                    ctx->has_deferred_float = flags[2];
                    ctx->has_write_redirect = flags[3];
                    ctx->int_temps = names;
                    if (raw >= 2) {
                        for (int lane = 0; lane < (raw == 2 ? 1 : 4); ++lane) {
                            flags[0][0][lane] = true;
                            snprintf(
                                names[0][lane], sizeof(names[0][lane]), "controlled_lane_%d", lane);
                        }
                    }
                    ctx->use_uint_temps = raw == 1;
                    CHECK(analyze_d3dcompiler_model(ctx));
                    CHECK(ctx->compiler_model.screen_positions[0].valid ==
                          (mutation == 0 && raw < 2));
                    if (mutation == 0 && raw < 2) {
                        CHECK(ctx->compiler_model.screen_positions[0].preserve_clip_storage);
                        CHECK(ctx->compiler_model.claim_owner[0] >= 0 && skipped[1]);
                        CHECK(ctx->compiler_model.claim_owner[2] == -1 && !skipped[2]);
                    }
                    free_d3dcompiler_model(ctx);
                    free(ctx);
                }
            }
        }
    }
    return 0;
}

static int verify_dynamic_screen_position_inverse(bool additive) {
    for (int mutation = 0; mutation < (additive ? 14 : 8); ++mutation) {
        USILProgram program;
        USILInstruction instructions[16];
        init_screen_program(&program, instructions, SCREEN_COMBINED, false, false);
        if (additive) {
            const DXBCOperand row = instructions[0].operands[1];
            instructions[0].opcode = USIL_OP_ADD;
            instructions[0].operand_count = 3;
            instructions[0].operands[1] = instructions[0].operands[3];
            instructions[0].operands[2] = row;
        }
        DXBCOperand *matrix = &instructions[0].operands[additive ? 2 : 1];
        DXBCOperand relative;
        init_register_operand(&relative, OPERAND_TYPE_TEMP, 0);
        set_replicate(&relative, 0);
        matrix->rel_op1 = &relative;
        matrix->index_representations[1] = 3;
        if (mutation == 1) {
            relative.has_neg = true;
        }
        if (mutation == 2) {
            relative.register_index_dim = 2;
        }
        if (mutation == 3) {
            relative.type = OPERAND_TYPE_INPUT;
        }
        if (mutation == 4) {
            relative.swizzle_mode = 1;
            relative.swizzle[1] = 1;
        }
        if (mutation == 5) {
            relative.min_precision = 1;
        }
        if (mutation == 6) {
            matrix->rel_op0 = &relative;
        }
        if (mutation == 7) {
            matrix->index_representations[1] = 0;
        }
        if (mutation == 8) {
            init_register_operand(&relative, OPERAND_TYPE_TEMP, program.temp_count);
            set_replicate(&relative, 0);
        }
        if (mutation == 9) {
            relative.extended_token_count = 1;
        }
        if (mutation == 10) {
            matrix->index_values[1] += 1;
        }
        if (mutation == 11) {
            matrix->index_representations[0] = 1;
        }
        if (mutation == 12) {
            relative.index_has_immediate[0] = false;
        }
        if (mutation == 13) {
            matrix->rel_op2 = &relative;
        }
        int screen = -1;
        CHECK(hlsl_compiler_screen_position_matches(&program, 0, &screen) == (mutation == 0));
    }
    if (additive) {
        for (int reg = 0; reg < 6; ++reg) {
            for (int lane = 0; lane < 4; ++lane) {
                USILProgram program;
                USILInstruction instructions[16];
                init_screen_program(&program, instructions, SCREEN_COMBINED, false, false);
                const DXBCOperand row = instructions[0].operands[1];
                instructions[0].opcode = USIL_OP_ADD;
                instructions[0].operand_count = 3;
                instructions[0].operands[1] = instructions[0].operands[3];
                instructions[0].operands[2] = row;
                DXBCOperand relative;
                init_register_operand(&relative, OPERAND_TYPE_TEMP, reg);
                set_replicate(&relative, lane);
                instructions[0].operands[2].rel_op1 = &relative;
                instructions[0].operands[2].index_representations[1] = 3;
                CHECK(hlsl_compiler_screen_position_matches(&program, 0, NULL));
            }
        }
    }
    return 0;
}

static void init_stereo_screen_program(
    USILProgram *program, USILInstruction instructions[9], DXBCOperand *relative) {
    memset(instructions, 0, 9 * sizeof(*instructions));
    const USILOpcode opcodes[7] = {
        USIL_OP_MUL, USIL_OP_MUL, USIL_OP_ADD, USIL_OP_MOV, USIL_OP_MUL, USIL_OP_MAD, USIL_OP_MOV};
    const int operand_counts[7] = {3, 3, 3, 2, 3, 4, 2};
    for (int item = 0; item < 7; ++item) {
        init_instruction(&instructions[item], opcodes[item], operand_counts[item]);
    }
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_Y;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[0].operands[1], 1);
    init_cbuffer_operand(&instructions[0].operands[2], 0, 4);
    set_replicate(&instructions[0].operands[2], 0);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[1].operands[0].destination_mask = MASK_X | MASK_Z | MASK_W;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[1].operands[1], 0, 0, 3, 1);
    init_half_vector(&instructions[1].operands[2], true);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[2].operands[0].destination_mask = MASK_XY;
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[2].operands[1], 2);
    init_register_operand(&instructions[2].operands[2], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[2].operands[2], 0, 3, 0, 0);
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[3].operands[0].destination_mask = MASK_X;
    init_cbuffer_operand(&instructions[3].operands[1], 3, 0);
    set_replicate(&instructions[3].operands[1], 0);
    init_register_operand(relative, OPERAND_TYPE_TEMP, 1);
    set_replicate(relative, 0);
    init_register_operand(&instructions[4].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[4].operands[0].destination_mask = MASK_Y | MASK_Z;
    init_register_operand(&instructions[4].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[4].operands[1], 3);
    init_cbuffer_operand(&instructions[4].operands[2], 2, 66);
    instructions[4].operands[2].rel_op1 = relative;
    instructions[4].operands[2].index_representations[1] = 3;
    set_swizzle(&instructions[4].operands[2], 2, 2, 3, 2);
    init_register_operand(&instructions[5].operands[0], OPERAND_TYPE_OUTPUT, 10);
    instructions[5].operands[0].destination_mask = MASK_XY;
    init_register_operand(&instructions[5].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[5].operands[1], 0, 1, 0, 0);
    init_cbuffer_operand(&instructions[5].operands[2], 2, 66);
    instructions[5].operands[2].rel_op1 = relative;
    instructions[5].operands[2].index_representations[1] = 3;
    set_swizzle(&instructions[5].operands[2], 0, 1, 0, 0);
    init_register_operand(&instructions[5].operands[3], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[5].operands[3], 1, 2, 1, 1);
    init_register_operand(&instructions[6].operands[0], OPERAND_TYPE_OUTPUT, 10);
    instructions[6].operands[0].destination_mask = MASK_Z | MASK_W;
    init_register_operand(&instructions[6].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[6].operands[1], 2, 2, 2, 3);
    init_instruction(&instructions[7], USIL_OP_RET, 0);
    init_program(program, instructions, 8, 3);
    program->shader_model_major = 5;
}

static void init_scratch_stereo_screen_program(
    USILProgram *program, USILInstruction instructions[11], DXBCOperand *relative) {
    USILInstruction original[9];
    init_stereo_screen_program(program, original, relative);
    memset(instructions, 0, 11 * sizeof(*instructions));
    instructions[0] = original[0];
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[0].operands[0].destination_mask = MASK_X;
    init_instruction(&instructions[1], USIL_OP_MUL, 3);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[1].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[1].operands[1], 0);
    init_half_scalar(&instructions[1].operands[2]);
    instructions[2] = original[1];
    instructions[2].operands[0].destination_mask = MASK_X | MASK_Z;
    set_swizzle(&instructions[2].operands[1], 0, 0, 3, 0);
    init_half_vector(&instructions[2].operands[2], false);
    instructions[3] = original[2];
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[3].operands[0].destination_mask = MASK_XY;
    for (int item = 3; item < 7; ++item) {
        instructions[item + 1] = original[item];
    }
    instructions[4].operands[0].destination_mask = MASK_Z;
    set_replicate(relative, 2);
    init_register_operand(&instructions[5].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[5].operands[0].destination_mask = MASK_XY;
    set_swizzle(&instructions[5].operands[2], 2, 3, 2, 2);
    init_register_operand(&instructions[6].operands[1], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[6].operands[1], 0, 1, 0, 0);
    init_register_operand(&instructions[6].operands[3], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[6].operands[3], 0, 1, 0, 0);
    init_instruction(&instructions[8], USIL_OP_RET, 0);
    init_program(program, instructions, 9, 3);
    program->shader_model_major = 5;
}

static int verify_scratch_stereo_screen_inverse(void) {
    for (int mutation = 0; mutation < 19; ++mutation) {
        USILProgram program;
        USILInstruction instructions[11];
        DXBCOperand relative;
        init_scratch_stereo_screen_program(&program, instructions, &relative);
        if (mutation == 1) {
            instructions[0].operands[0].destination_mask = MASK_Y;
        }
        if (mutation == 2) {
            instructions[1].operands[1].swizzle[0] = 1;
        }
        if (mutation == 3) {
            instructions[1].operands[2].imm_values[0] ^= 1u;
        }
        if (mutation == 4) {
            instructions[2].operands[2].immediate_words[2] ^= 1u;
        }
        if (mutation == 5) {
            instructions[3].operands[0].register_index = 0;
        }
        if (mutation == 6) {
            instructions[3].operands[2].swizzle[1] = 2;
        }
        if (mutation == 7) {
            instructions[4].operands[0].destination_mask = MASK_X;
        }
        if (mutation == 8) {
            relative.swizzle[0] = 0;
        }
        if (mutation == 9) {
            instructions[5].operands[2].swizzle[1] = 2;
        }
        if (mutation == 10) {
            instructions[6].operands[2].rel_offset0++;
            instructions[6].operands[2].index_values[1]++;
        }
        if (mutation == 11) {
            instructions[6].operands[3].swizzle[1] = 2;
        }
        if (mutation == 12) {
            instructions[7].operands[0].register_index++;
            instructions[7].operands[0].index_values[0]++;
        }
        if (mutation == 13 || mutation == 14) {
            init_instruction(&instructions[8], USIL_OP_MOV, 2);
            init_register_operand(&instructions[8].operands[0], OPERAND_TYPE_OUTPUT, 11);
            instructions[8].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[8].operands[1], OPERAND_TYPE_TEMP, mutation - 13);
            set_replicate(&instructions[8].operands[1], 0);
            init_instruction(&instructions[9], USIL_OP_RET, 0);
            program.instruction_count = 10;
        }
        if (mutation == 15) {
            program.instruction_count = 7;
        }
        if (mutation == 16) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 17) {
            program.shader_model_major = 3;
        }
        if (mutation == 18) {
            program.shader_model_minor = 1;
        }
        CHECK(hlsl_compiler_scratch_stereo_screen_position_matches(&program, 0) == (mutation == 0));
        CHECK(!hlsl_compiler_stereo_screen_position_matches(&program, 0));
    }
    for (int item = 0; item < 8; ++item) {
        USILProgram program;
        USILInstruction instructions[11];
        DXBCOperand relative;
        init_scratch_stereo_screen_program(&program, instructions, &relative);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_scratch_stereo_screen_position_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_scratch_stereo_screen_position_matches(&program, 0));
        instructions[item].precise_mask = 0;
        for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
            instructions[item].operands[operand].has_neg = true;
            CHECK(!hlsl_compiler_scratch_stereo_screen_position_matches(&program, 0));
            instructions[item].operands[operand].has_neg = false;
        }
    }
    for (int collision = 0; collision < 3; ++collision) {
        USILProgram program;
        USILInstruction instructions[11];
        DXBCOperand relative;
        init_scratch_stereo_screen_program(&program, instructions, &relative);
        HLSLEmitterContext context = {0};
        bool skipped[11] = {false};
        LoopOptimizationInfo loops[11] = {0};
        int semantic_claims[11];
        for (int item = 0; item < 11; ++item) {
            semantic_claims[item] = -1;
        }
        if (collision == 1) {
            semantic_claims[7] = 0;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.loop_info = loops;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = semantic_claims;
        context.readable_screen_pos_helper =
            collision == 2 ? "dxbc_stereo_scratch_projection_0" : NULL;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(context.compiler_model.screen_projections[0].valid == (collision == 0));
        if (collision == 0) {
            CHECK(context.compiler_model.screen_projections[0].kind ==
                  HLSL_COMPILER_SCREEN_PROJECTION_STEREO_SCRATCH);
        }
        for (int item = 0; item < 9; ++item) {
            CHECK(skipped[item] == (collision == 0 && item > 0 && item < 8));
        }
        free_d3dcompiler_model(&context);
    }
    USILProgram program;
    USILInstruction instructions[11];
    DXBCOperand relative;
    init_scratch_stereo_screen_program(&program, instructions, &relative);
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_scratch_stereo_screen_position_matches(&program, 0));
    CHECK(!hlsl_compiler_scratch_stereo_screen_position_matches(NULL, 0));
    CHECK(!hlsl_compiler_scratch_stereo_screen_position_matches(&program, -1));
    CHECK(!hlsl_compiler_scratch_stereo_screen_position_matches(&program, INT_MAX));
    /* Both unchanged homogeneous/depth lanes remain physical after the inverse. */
    init_instruction(&instructions[8], USIL_OP_MOV, 2);
    init_register_operand(&instructions[8].operands[0], OPERAND_TYPE_OUTPUT, 11);
    instructions[8].operands[0].destination_mask = MASK_Z | MASK_W;
    init_register_operand(&instructions[8].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[8].operands[1], 2, 2, 2, 3);
    init_instruction(&instructions[9], USIL_OP_RET, 0);
    program.instruction_count = 10;
    CHECK(hlsl_compiler_scratch_stereo_screen_position_matches(&program, 0));
    return 0;
}

static void init_split_stereo_screen_program(
    USILProgram *program, USILInstruction instructions[11], DXBCOperand *relative) {
    USILInstruction original[11];
    init_scratch_stereo_screen_program(program, original, relative);
    memset(instructions, 0, 11 * sizeof(*instructions));
    memcpy(instructions, original, 4 * sizeof(*instructions));
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_X;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 2);
    set_replicate(&instructions[0].operands[1], 1);
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[1].operands[1], 0);
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 2);
    set_swizzle(&instructions[2].operands[1], 0, 0, 3, 0);
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[3].operands[0].destination_mask = MASK_XY;
    instructions[4] = original[5];
    init_register_operand(&instructions[4].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[4].operands[0].destination_mask = MASK_XY;
    init_register_operand(&instructions[4].operands[1], OPERAND_TYPE_TEMP, 2);
    set_replicate(&instructions[4].operands[1], 3);
    instructions[5] = original[6];
    init_register_operand(&instructions[5].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[5].operands[1], 0, 1, 0, 0);
    init_register_operand(&instructions[5].operands[3], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[5].operands[3], 0, 1, 0, 0);
    instructions[6] = original[7];
    init_register_operand(&instructions[6].operands[1], OPERAND_TYPE_TEMP, 2);
    set_swizzle(&instructions[6].operands[1], 2, 2, 2, 3);
    init_register_operand(relative, OPERAND_TYPE_TEMP, 0);
    set_replicate(relative, 3);
    init_instruction(&instructions[7], USIL_OP_RET, 0);
    init_program(program, instructions, 8, 3);
    program->shader_model_major = 5;
}

static int verify_split_stereo_screen_inverse(void) {
    for (int mutation = 0; mutation < 18; ++mutation) {
        USILProgram program;
        USILInstruction instructions[11];
        DXBCOperand relative;
        init_split_stereo_screen_program(&program, instructions, &relative);
        if (mutation == 1) {
            instructions[0].operands[0].register_index = 1;
        }
        if (mutation == 2) {
            instructions[1].operands[1].register_index = 1;
        }
        if (mutation == 3) {
            instructions[2].operands[2].immediate_words[0] ^= 1u;
        }
        if (mutation == 4) {
            instructions[3].operands[0].register_index = 1;
        }
        if (mutation == 5) {
            relative.swizzle[0] = 0;
        }
        if (mutation == 6) {
            relative.register_index = 1;
            relative.index_values[0] = 1;
        }
        if (mutation == 7) {
            instructions[4].operands[0].destination_mask = MASK_Y | MASK_Z;
        }
        if (mutation == 8) {
            instructions[5].operands[2].rel_offset0++;
            instructions[5].operands[2].index_values[1]++;
        }
        if (mutation == 9) {
            instructions[5].operands[3].swizzle[1] = 2;
        }
        if (mutation == 10) {
            instructions[6].operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 11 || mutation == 12) {
            init_instruction(&instructions[7], USIL_OP_MOV, 2);
            init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_OUTPUT, 11);
            instructions[7].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[7].operands[1], OPERAND_TYPE_TEMP, mutation - 11);
            set_replicate(&instructions[7].operands[1], 0);
            init_instruction(&instructions[8], USIL_OP_RET, 0);
            program.instruction_count = 9;
        }
        if (mutation == 13) {
            program.instruction_count = 6;
        }
        if (mutation == 14) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 15) {
            program.shader_model_major = 3;
        }
        if (mutation == 16) {
            program.shader_model_minor = 1;
        }
        if (mutation == 17) {
            relative.has_abs = true;
        }
        CHECK(hlsl_compiler_split_stereo_screen_position_matches(&program, 0) == (mutation == 0));
    }
    for (int item = 0; item < 7; ++item) {
        USILProgram program;
        USILInstruction instructions[11];
        DXBCOperand relative;
        init_split_stereo_screen_program(&program, instructions, &relative);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_split_stereo_screen_position_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_split_stereo_screen_position_matches(&program, 0));
        instructions[item].precise_mask = 0;
        for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
            instructions[item].operands[operand].has_neg = true;
            CHECK(!hlsl_compiler_split_stereo_screen_position_matches(&program, 0));
            instructions[item].operands[operand].has_neg = false;
        }
    }
    for (int collision = 0; collision < 3; ++collision) {
        USILProgram program;
        USILInstruction instructions[11];
        DXBCOperand relative;
        init_split_stereo_screen_program(&program, instructions, &relative);
        HLSLEmitterContext context = {0};
        bool skipped[11] = {false};
        LoopOptimizationInfo loops[11] = {0};
        int semantic_claims[11];
        for (int item = 0; item < 11; ++item) {
            semantic_claims[item] = -1;
        }
        if (collision == 1) {
            semantic_claims[6] = 0;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.loop_info = loops;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = semantic_claims;
        context.readable_screen_pos_helper =
            collision == 2 ? "dxbc_stereo_split_projection_0" : NULL;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(context.compiler_model.screen_projections[0].valid == (collision == 0));
        if (collision == 0) {
            CHECK(context.compiler_model.screen_projections[0].kind ==
                  HLSL_COMPILER_SCREEN_PROJECTION_STEREO_SPLIT);
        }
        for (int item = 0; item < 8; ++item) {
            CHECK(skipped[item] == (collision == 0 && item > 0 && item < 7));
        }
        free_d3dcompiler_model(&context);
    }
    USILProgram program;
    USILInstruction instructions[11];
    DXBCOperand relative;
    init_split_stereo_screen_program(&program, instructions, &relative);
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_split_stereo_screen_position_matches(&program, 0));
    CHECK(!hlsl_compiler_split_stereo_screen_position_matches(NULL, 0));
    CHECK(!hlsl_compiler_split_stereo_screen_position_matches(&program, -1));
    CHECK(!hlsl_compiler_split_stereo_screen_position_matches(&program, INT_MAX));
    /* The clip input and the result register's pre-existing eye-index W survive. */
    for (int value = 0; value < 2; ++value) {
        init_instruction(&instructions[7], USIL_OP_MOV, 2);
        init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_OUTPUT, 11);
        instructions[7].operands[0].destination_mask = MASK_X;
        init_register_operand(&instructions[7].operands[1], OPERAND_TYPE_TEMP, value == 0 ? 2 : 0);
        set_replicate(&instructions[7].operands[1], value == 0 ? 0 : 3);
        init_instruction(&instructions[8], USIL_OP_RET, 0);
        program.instruction_count = 9;
        CHECK(hlsl_compiler_split_stereo_screen_position_matches(&program, 0));
    }
    return 0;
}

static int verify_stereo_screen_position_inverse(void) {
    for (int mutation = 0; mutation < 27; ++mutation) {
        USILProgram program;
        USILInstruction instructions[9];
        DXBCOperand relative;
        init_stereo_screen_program(&program, instructions, &relative);
        if (mutation == 1) {
            instructions[1].operands[2].immediate_words[0] ^= 1u;
        }
        if (mutation == 2) {
            instructions[2].operands[2].swizzle[1] = 2;
        }
        if (mutation == 3) {
            instructions[3].operands[0].destination_mask = MASK_Y;
        }
        if (mutation == 4) {
            instructions[4].operands[1].swizzle[0] = 2;
        }
        if (mutation == 5) {
            instructions[5].operands[2].rel_offset0++;
            instructions[5].operands[2].index_values[1]++;
        }
        if (mutation == 6) {
            instructions[5].operands[2].register_index++;
            instructions[5].operands[2].index_values[0]++;
        }
        if (mutation == 7) {
            relative.swizzle[0] = 1;
        }
        if (mutation == 8) {
            relative.has_neg = true;
        }
        if (mutation == 9) {
            instructions[5].operands[3].swizzle[1] = 3;
        }
        if (mutation == 10) {
            instructions[6].operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 11) {
            instructions[6].operands[0].register_index++;
            instructions[6].operands[0].index_values[0]++;
        }
        if (mutation == 12 || mutation == 13) {
            init_instruction(&instructions[7], USIL_OP_MOV, 2);
            init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_TEMP, 2);
            instructions[7].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[7].operands[1], OPERAND_TYPE_TEMP, mutation - 12);
            set_replicate(&instructions[7].operands[1], 0);
            init_instruction(&instructions[8], USIL_OP_RET, 0);
            program.instruction_count = 9;
        }
        if (mutation == 14) {
            instructions[7].opcode = USIL_OP_IF;
        }
        if (mutation == 15) {
            instructions[3].operands[1].min_precision = 1;
        }
        if (mutation == 16) {
            instructions[0].operands[2].index_values[1]++;
        }
        if (mutation == 17) {
            instructions[4].operands[2].index_representations[1] = 0;
        }
        if (mutation == 18) {
            instructions[5].operands[2].rel_op1 = NULL;
        }
        if (mutation == 19) {
            instructions[0].operands[2].rel_op1 = &relative;
        }
        if (mutation == 20) {
            instructions[1].operands[0] = instructions[0].operands[0];
            instructions[1].operands[0].destination_mask = MASK_X | MASK_Z | MASK_W;
        }
        if (mutation == 21) {
            instructions[3].operands[1].type = OPERAND_TYPE_INPUT;
        }
        if (mutation == 22) {
            instructions[1].operands[2].imm_values[3] ^= 1u;
        }
        if (mutation == 23) {
            program.instruction_count = 6;
        }
        if (mutation == 24) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 25) {
            program.shader_model_major = 3;
        }
        if (mutation == 26) {
            program.shader_model_minor = 1;
        }
        CHECK(hlsl_compiler_stereo_screen_position_matches(&program, 0) == (mutation == 0));
    }
    for (int item = 0; item < 7; ++item) {
        USILProgram program;
        USILInstruction instructions[9];
        DXBCOperand relative;
        init_stereo_screen_program(&program, instructions, &relative);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_stereo_screen_position_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_stereo_screen_position_matches(&program, 0));
    }
    /* A conflicting consumer or local name must leave every physical
     * instruction available, including the original clip producer. */
    for (int collision = 0; collision < 3; ++collision) {
        USILProgram program;
        USILInstruction instructions[9];
        DXBCOperand relative;
        init_stereo_screen_program(&program, instructions, &relative);
        HLSLEmitterContext context = {0};
        bool skipped[9] = {false};
        LoopOptimizationInfo loops[9] = {0};
        int semantic_claims[9];
        for (int item = 0; item < 9; ++item) {
            semantic_claims[item] = -1;
        }
        if (collision == 1) {
            semantic_claims[6] = 0;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.loop_info = loops;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = semantic_claims;
        context.readable_screen_pos_helper = collision == 2 ? "dxbc_stereo_projection_0" : NULL;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(context.compiler_model.screen_projections[0].valid == (collision == 0));
        for (int item = 0; item < 7; ++item) {
            CHECK(skipped[item] == (collision == 0 && item != 0));
        }
        free_d3dcompiler_model(&context);
    }
    CHECK(!hlsl_compiler_stereo_screen_position_matches(NULL, 0));
    return 0;
}

static void init_paired_screen_program(USILProgram *program, USILInstruction instructions[9]) {
    memset(instructions, 0, 9 * sizeof(*instructions));
    const USILOpcode opcodes[5] = {USIL_OP_MUL, USIL_OP_MAD, USIL_OP_MUL, USIL_OP_MUL, USIL_OP_ADD};
    const int counts[5] = {3, 4, 3, 3, 3};
    for (int item = 0; item < 5; ++item) {
        init_instruction(&instructions[item], opcodes[item], counts[item]);
    }
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[0].operands[0].destination_mask = MASK_X | MASK_Z;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[0].operands[1], 0, 0, 3, 0);
    init_half_vector(&instructions[0].operands[2], false);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_OUTPUT, 4);
    instructions[1].operands[0].destination_mask = MASK_XY;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[1].operands[1], 0, 1, 0, 0);
    init_half_vector(&instructions[1].operands[2], false);
    instructions[1].operands[2].imm_values[1] = 0xbf000000u;
    instructions[1].operands[2].imm_values[2] = 0u;
    memcpy(instructions[1].operands[2].immediate_words,
        instructions[1].operands[2].imm_values,
        sizeof(instructions[1].operands[2].imm_values));
    init_register_operand(&instructions[1].operands[3], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[1].operands[3], 2);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[2].operands[0].destination_mask = MASK_X;
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[2].operands[1], 1);
    init_cbuffer_operand(&instructions[2].operands[2], 0, 5);
    set_replicate(&instructions[2].operands[2], 0);
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[3].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[3].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[3].operands[1], 0);
    init_half_scalar(&instructions[3].operands[2]);
    init_register_operand(&instructions[4].operands[0], OPERAND_TYPE_OUTPUT, 6);
    instructions[4].operands[0].destination_mask = MASK_XY;
    init_register_operand(&instructions[4].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[4].operands[1], 2);
    init_register_operand(&instructions[4].operands[2], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[4].operands[2], 0, 3, 0, 0);
    for (int item = 5; item < 7; ++item) {
        init_instruction(&instructions[item], USIL_OP_MOV, 2);
        init_register_operand(
            &instructions[item].operands[0], OPERAND_TYPE_OUTPUT, item == 5 ? 4 : 6);
        instructions[item].operands[0].destination_mask = MASK_Z | MASK_W;
        init_register_operand(&instructions[item].operands[1], OPERAND_TYPE_TEMP, 0);
        set_swizzle(&instructions[item].operands[1], 2, 2, 2, 3);
    }
    init_instruction(&instructions[7], USIL_OP_RET, 0);
    init_program(program, instructions, 8, 3);
    program->shader_model_major = 5;
}

static int verify_paired_screen_position_inverse(void) {
    for (int mutation = 0; mutation < 24; ++mutation) {
        USILProgram program;
        USILInstruction instructions[9];
        init_paired_screen_program(&program, instructions);
        if (mutation == 1) {
            instructions[0].operands[2].immediate_words[2] ^= 1u;
        }
        if (mutation == 2) {
            instructions[0].operands[2].imm_values[0] ^= 1u;
        }
        if (mutation == 3) {
            instructions[1].operands[2].immediate_words[1] ^= 1u;
        }
        if (mutation == 4) {
            instructions[1].operands[3].swizzle[0] = 1;
        }
        if (mutation == 5) {
            instructions[0].operands[1].swizzle[2] = 2;
        }
        if (mutation == 6) {
            instructions[1].operands[1].swizzle[1] = 0;
        }
        if (mutation == 7) {
            instructions[2].operands[1].swizzle[0] = 0;
        }
        if (mutation == 8) {
            instructions[2].operands[2].index_values[1]++;
        }
        if (mutation == 9) {
            instructions[3].operands[2].imm_values[0] ^= 1u;
        }
        if (mutation == 10) {
            instructions[4].operands[2].swizzle[1] = 2;
        }
        if (mutation == 11) {
            instructions[4].operands[0] = instructions[1].operands[0];
        }
        if (mutation == 12) {
            instructions[0].operands[0].register_index = 0;
        }
        if (mutation == 13) {
            instructions[3].operands[0].destination_mask = MASK_Y;
        }
        if (mutation == 14 || mutation == 15) {
            init_instruction(&instructions[7], USIL_OP_MOV, 2);
            init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_TEMP, 2);
            instructions[7].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[7].operands[1], OPERAND_TYPE_TEMP, mutation - 14);
            set_replicate(&instructions[7].operands[1], 0);
            init_instruction(&instructions[8], USIL_OP_RET, 0);
            program.instruction_count = 9;
        }
        if (mutation == 16) {
            instructions[7].opcode = USIL_OP_IF;
        }
        if (mutation == 17) {
            instructions[0].operands[1].has_abs = true;
        }
        if (mutation == 18) {
            instructions[3].operands[1].has_neg = true;
        }
        if (mutation == 19) {
            program.instruction_count = 4;
        }
        if (mutation == 20) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 21) {
            program.shader_model_major = 3;
        }
        if (mutation == 22) {
            program.shader_model_minor = 1;
        }
        if (mutation == 23) {
            instructions[2].operands[2].min_precision = 1;
        }
        CHECK(hlsl_compiler_paired_screen_position_matches(&program, 0) == (mutation == 0));
    }
    for (int item = 0; item < 5; ++item) {
        USILProgram program;
        USILInstruction instructions[9];
        init_paired_screen_program(&program, instructions);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_paired_screen_position_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_paired_screen_position_matches(&program, 0));
    }
    for (int collision = 0; collision < 3; ++collision) {
        USILProgram program;
        USILInstruction instructions[9];
        init_paired_screen_program(&program, instructions);
        HLSLEmitterContext context = {0};
        bool skipped[9] = {false};
        LoopOptimizationInfo loops[9] = {0};
        int semantic_claims[9];
        for (int item = 0; item < 9; ++item) {
            semantic_claims[item] = -1;
        }
        if (collision == 1) {
            semantic_claims[3] = 0;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.loop_info = loops;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = semantic_claims;
        context.readable_screen_pos_helper = collision == 2 ? "dxbc_paired_projection_0" : NULL;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(context.compiler_model.screen_projections[0].valid == (collision == 0));
        if (collision == 0) {
            CHECK(context.compiler_model.screen_projections[0].kind ==
                  HLSL_COMPILER_SCREEN_PROJECTION_PAIRED);
        }
        for (int item = 0; item < 8; ++item) {
            CHECK(skipped[item] == (collision == 0 && item > 0 && item < 5));
        }
        free_d3dcompiler_model(&context);
    }
    USILProgram program;
    USILInstruction instructions[9];
    init_paired_screen_program(&program, instructions);
    CHECK(!hlsl_compiler_paired_screen_position_matches(NULL, 0));
    CHECK(!hlsl_compiler_paired_screen_position_matches(&program, -1));
    CHECK(!hlsl_compiler_paired_screen_position_matches(&program, program.instruction_count));
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_paired_screen_position_matches(&program, 0));
    /* The other scratch lane and preserved clip.zw remain available. */
    init_instruction(&instructions[7], USIL_OP_MOV, 2);
    init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[7].operands[0].destination_mask = MASK_X;
    init_register_operand(&instructions[7].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[7].operands[1], 1);
    init_instruction(&instructions[8], USIL_OP_RET, 0);
    program.instruction_count = 9;
    CHECK(hlsl_compiler_paired_screen_position_matches(&program, 0));
    return 0;
}

static void init_interleaved_paired_screen_program(
    USILProgram *program, USILInstruction instructions[16], int gap_count) {
    USILInstruction paired[9];
    init_paired_screen_program(program, paired);
    memset(instructions, 0, 16 * sizeof(*instructions));
    instructions[0] = paired[0];
    instructions[1] = paired[1];
    for (int item = 0; item < gap_count; ++item) {
        USILInstruction *copy = &instructions[item + 2];
        if (item == 0 || item == 1) {
            *copy = paired[item + 5];
        } else if (item == 3) {
            init_instruction(copy, USIL_OP_MOV, 2);
            init_register_operand(&copy->operands[0], OPERAND_TYPE_OUTPUT, 9);
            copy->operands[0].destination_mask = MASK_X;
            init_register_operand(&copy->operands[1], OPERAND_TYPE_TEMP, 0);
            set_replicate(&copy->operands[1], 2);
        } else {
            init_instruction(copy, USIL_OP_MOV, 2);
            init_register_operand(&copy->operands[0], OPERAND_TYPE_OUTPUT, 7);
            copy->operands[0].destination_mask = MASK_XYZW;
            init_half_vector(&copy->operands[1], false);
            memset(copy->operands[1].imm_values, 0, sizeof(copy->operands[1].imm_values));
            memset(copy->operands[1].immediate_words, 0, sizeof(copy->operands[1].immediate_words));
        }
    }
    const int projection = 2 + gap_count;
    instructions[projection] = paired[2];
    instructions[projection + 1] = paired[3];
    instructions[projection + 2] = paired[4];
    init_instruction(&instructions[projection + 3], USIL_OP_RET, 0);
    init_program(program, instructions, projection + 4, 3);
    program->shader_model_major = 5;
}

static int verify_interleaved_paired_screen_inverse(void) {
    for (int mutation = 0; mutation < 25; ++mutation) {
        USILProgram program;
        USILInstruction instructions[16];
        init_interleaved_paired_screen_program(&program, instructions, 4);
        if (mutation == 1) {
            instructions[0].operands[2].immediate_words[0] ^= 1u;
        }
        if (mutation == 2) {
            instructions[1].operands[2].imm_values[1] ^= 1u;
        }
        if (mutation == 3) {
            instructions[2].operands[1].register_index = 1;
        }
        if (mutation == 4) {
            instructions[3].operands[0].destination_mask = MASK_XY;
            set_swizzle(&instructions[3].operands[1], 0, 1, 0, 0);
        }
        if (mutation == 5) {
            instructions[4].operands[1].imm_values[0] = 1u;
        }
        if (mutation == 6) {
            instructions[5].operands[0].type = OPERAND_TYPE_TEMP;
        }
        if (mutation == 7) {
            instructions[4].opcode = USIL_OP_ADD;
        }
        if (mutation == 8) {
            instructions[2].saturate = true;
        }
        if (mutation == 9) {
            instructions[3].precise_mask = MASK_X;
        }
        if (mutation == 10) {
            instructions[2].operands[1].type = OPERAND_TYPE_OUTPUT;
        }
        if (mutation == 11) {
            instructions[6].operands[2].index_values[1]++;
        }
        if (mutation == 12) {
            instructions[7].operands[2].imm_values[0] ^= 1u;
        }
        if (mutation == 13) {
            instructions[8].operands[2].swizzle[1] = 2;
        }
        if (mutation == 14 || mutation == 15) {
            init_instruction(&instructions[9], USIL_OP_MOV, 2);
            init_register_operand(&instructions[9].operands[0], OPERAND_TYPE_OUTPUT, 11);
            instructions[9].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[9].operands[1], OPERAND_TYPE_TEMP, mutation - 14);
            set_replicate(&instructions[9].operands[1], mutation == 14 ? 0 : 2);
            init_instruction(&instructions[10], USIL_OP_RET, 0);
            program.instruction_count = 11;
        }
        if (mutation == 16) {
            program.instruction_count = 8;
        }
        if (mutation == 17) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 18) {
            program.shader_model_major = 3;
        }
        if (mutation == 19) {
            program.shader_model_minor = 1;
        }
        if (mutation == 20) {
            instructions[8].operands[0] = instructions[1].operands[0];
        }
        if (mutation == 21) {
            instructions[4].operands[0].register_index = -1;
        }
        if (mutation == 22) {
            instructions[2].operands[1].has_abs = true;
        }
        if (mutation == 23) {
            instructions[2].operands[1].register_index = 2;
        }
        if (mutation == 24) {
            instructions[6].opcode = USIL_OP_ADD;
        }
        int projection = -19;
        CHECK(hlsl_compiler_interleaved_paired_screen_position_matches(&program, 0, &projection) ==
              (mutation == 0));
        CHECK(projection == (mutation == 0 ? 6 : -19));
    }
    for (int gap_count = 0; gap_count <= 9; ++gap_count) {
        USILProgram program;
        USILInstruction instructions[16];
        init_interleaved_paired_screen_program(&program, instructions, gap_count);
        CHECK(hlsl_compiler_interleaved_paired_screen_position_matches(&program, 0, NULL) ==
              (gap_count >= 1 && gap_count <= 8));
    }
    for (int collision = 0; collision < 3; ++collision) {
        USILProgram program;
        USILInstruction instructions[16];
        init_interleaved_paired_screen_program(&program, instructions, 4);
        HLSLEmitterContext context = {0};
        bool skipped[16] = {false};
        LoopOptimizationInfo loops[16] = {0};
        int semantic_claims[16];
        for (int item = 0; item < 16; ++item) {
            semantic_claims[item] = -1;
        }
        if (collision == 1) {
            semantic_claims[7] = 0;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.loop_info = loops;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = semantic_claims;
        context.readable_screen_pos_helper =
            collision == 2 ? "dxbc_paired_projection_split_0" : NULL;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(context.compiler_model.screen_projections[0].valid == (collision == 0));
        if (collision == 0) {
            CHECK(context.compiler_model.screen_projections[0].kind ==
                  HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_INTERLEAVED);
            CHECK(context.compiler_model.screen_projections[0].projection_instruction == 6);
        }
        for (int item = 0; item < program.instruction_count; ++item) {
            CHECK(skipped[item] == (collision == 0 && (item == 1 || (item >= 6 && item <= 8))));
        }
        free_d3dcompiler_model(&context);
    }
    USILProgram program;
    USILInstruction instructions[16];
    init_interleaved_paired_screen_program(&program, instructions, 4);
    CHECK(!hlsl_compiler_interleaved_paired_screen_position_matches(NULL, 0, NULL));
    CHECK(!hlsl_compiler_interleaved_paired_screen_position_matches(&program, INT_MAX, NULL));
    CHECK(!hlsl_compiler_interleaved_paired_screen_position_matches(&program, -1, NULL));
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_interleaved_paired_screen_position_matches(&program, 0, NULL));
    return 0;
}

static void set_paired_projection_in_work(USILInstruction *projection) {
    init_register_operand(&projection[0].operands[0], OPERAND_TYPE_TEMP, 1);
    projection[0].operands[0].destination_mask = MASK_Y;
    init_register_operand(&projection[1].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&projection[1].operands[1], 1);
}

static int verify_paired_scratch_screen_inverse(void) {
    for (int mutation = 0; mutation < 10; ++mutation) {
        USILProgram program;
        USILInstruction instructions[9];
        init_paired_screen_program(&program, instructions);
        set_paired_projection_in_work(instructions + 2);
        if (mutation == 1) {
            instructions[2].operands[0].destination_mask = MASK_X;
        }
        if (mutation == 2) {
            instructions[2].operands[1].swizzle[0] = 0;
        }
        if (mutation == 3) {
            instructions[3].operands[1].swizzle[0] = 0;
        }
        if (mutation == 4) {
            instructions[3].operands[1].register_index = 0;
        }
        if (mutation == 5) {
            instructions[4].operands[2].swizzle[1] = 1;
        }
        if (mutation == 6) {
            instructions[3].operands[2].immediate_words[0] ^= 1u;
        }
        if (mutation == 7) {
            instructions[1].operands[2].imm_values[1] ^= 1u;
        }
        if (mutation == 8) {
            init_instruction(&instructions[7], USIL_OP_MOV, 2);
            init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_OUTPUT, 11);
            instructions[7].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[7].operands[1], OPERAND_TYPE_TEMP, 1);
            set_replicate(&instructions[7].operands[1], 1);
            init_instruction(&instructions[8], USIL_OP_RET, 0);
            program.instruction_count = 9;
        }
        if (mutation == 9) {
            instructions[2].operands[2].rel_offset0++;
        }
        CHECK(hlsl_compiler_paired_screen_position_matches(&program, 0) == (mutation == 0));
    }
    for (int item = 0; item < 5; ++item) {
        USILProgram program;
        USILInstruction instructions[9];
        init_paired_screen_program(&program, instructions);
        set_paired_projection_in_work(instructions + 2);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_paired_screen_position_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_paired_screen_position_matches(&program, 0));
    }
    for (int gap = 0; gap <= 9; ++gap) {
        USILProgram program;
        USILInstruction instructions[16];
        init_interleaved_paired_screen_program(&program, instructions, gap);
        set_paired_projection_in_work(instructions + 2 + gap);
        CHECK(hlsl_compiler_interleaved_paired_screen_position_matches(&program, 0, NULL) ==
              (gap >= 1 && gap <= 8));
    }
    USILProgram program;
    USILInstruction instructions[9];
    init_paired_screen_program(&program, instructions);
    set_paired_projection_in_work(instructions + 2);
    /* This form never overwrites any clip lane. */
    init_instruction(&instructions[7], USIL_OP_MOV, 2);
    init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_OUTPUT, 11);
    instructions[7].operands[0].destination_mask = MASK_XYZW;
    init_register_operand(&instructions[7].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[7].operands[1], 0, 1, 2, 3);
    init_instruction(&instructions[8], USIL_OP_RET, 0);
    program.instruction_count = 9;
    CHECK(hlsl_compiler_paired_screen_position_matches(&program, 0));
    return 0;
}

static void init_paired_stereo_screen_program(
    USILProgram *program, USILInstruction instructions[13], DXBCOperand *relative) {
    USILInstruction paired[9];
    init_paired_screen_program(program, paired);
    memset(instructions, 0, 13 * sizeof(*instructions));
    instructions[0] = paired[0];
    instructions[1] = paired[1];
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[1].operands[0].destination_mask = MASK_XY;
    init_instruction(&instructions[2], USIL_OP_MOV, 2);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[2].operands[0].destination_mask = MASK_X;
    init_cbuffer_operand(&instructions[2].operands[1], 3, 0);
    set_replicate(&instructions[2].operands[1], 0);
    init_register_operand(relative, OPERAND_TYPE_TEMP, 0);
    set_replicate(relative, 0);
    init_instruction(&instructions[3], USIL_OP_MUL, 3);
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[3].operands[0].destination_mask = MASK_Z | MASK_W;
    init_register_operand(&instructions[3].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[3].operands[1], 3);
    init_cbuffer_operand(&instructions[3].operands[2], 2, 66);
    instructions[3].operands[2].rel_op1 = relative;
    instructions[3].operands[2].index_representations[1] = 3;
    set_swizzle(&instructions[3].operands[2], 2, 2, 2, 3);
    init_instruction(&instructions[4], USIL_OP_MAD, 4);
    init_register_operand(&instructions[4].operands[0], OPERAND_TYPE_OUTPUT, 4);
    instructions[4].operands[0].destination_mask = MASK_XY;
    init_register_operand(&instructions[4].operands[1], OPERAND_TYPE_TEMP, 2);
    set_swizzle(&instructions[4].operands[1], 0, 1, 0, 0);
    instructions[4].operands[2] = instructions[3].operands[2];
    set_swizzle(&instructions[4].operands[2], 0, 1, 0, 0);
    init_register_operand(&instructions[4].operands[3], OPERAND_TYPE_TEMP, 2);
    set_swizzle(&instructions[4].operands[3], 2, 3, 2, 2);
    instructions[5] = paired[2];
    instructions[5].operands[0].destination_mask = MASK_Y;
    instructions[6] = paired[3];
    set_replicate(&instructions[6].operands[1], 1);
    instructions[7] = paired[4];
    init_register_operand(&instructions[7].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[7].operands[0].destination_mask = MASK_XY;
    instructions[8] = instructions[4];
    instructions[8].operands[0].register_index = 6;
    instructions[8].operands[0].index_values[0] = 6;
    instructions[8].operands[1].register_index = 1;
    instructions[8].operands[1].index_values[0] = 1;
    instructions[9] = paired[5];
    instructions[10] = paired[6];
    init_instruction(&instructions[11], USIL_OP_RET, 0);
    init_program(program, instructions, 12, 3);
    program->shader_model_major = 5;
}

static void init_work_indexed_paired_stereo_program(
    USILProgram *program, USILInstruction instructions[13], DXBCOperand *relative) {
    init_paired_stereo_screen_program(program, instructions, relative);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[2].operands[0].destination_mask = MASK_Y;
    init_register_operand(relative, OPERAND_TYPE_TEMP, 1);
    set_replicate(relative, 1);
    instructions[5].operands[0].destination_mask = MASK_X;
    set_replicate(&instructions[6].operands[1], 0);
    instructions[7].operands[0].destination_mask = MASK_X | MASK_Z;
    set_swizzle(&instructions[7].operands[2], 0, 0, 3, 0);
    set_swizzle(&instructions[8].operands[1], 0, 2, 0, 0);
}

static int verify_work_indexed_paired_stereo_inverse(void) {
    for (int mutation = 0; mutation < 12; ++mutation) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_work_indexed_paired_stereo_program(&program, instructions, &relative);
        if (mutation == 1) {
            instructions[2].operands[0].destination_mask = MASK_X;
        }
        if (mutation == 2) {
            relative.swizzle[0] = 0;
        }
        if (mutation == 3) {
            instructions[3].operands[2].rel_offset0++;
            instructions[3].operands[2].index_values[1]++;
        }
        if (mutation == 4) {
            instructions[5].operands[0].destination_mask = MASK_Y;
        }
        if (mutation == 5) {
            instructions[6].operands[1].swizzle[0] = 1;
        }
        if (mutation == 6) {
            instructions[7].operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 7) {
            instructions[7].operands[2].swizzle[2] = 1;
        }
        if (mutation == 8) {
            instructions[8].operands[1].swizzle[1] = 1;
        }
        if (mutation == 9) {
            instructions[8].operands[2].register_index++;
            instructions[8].operands[2].index_values[0]++;
        }
        if (mutation == 10 || mutation == 11) {
            init_instruction(&instructions[9], USIL_OP_MOV, 2);
            init_register_operand(&instructions[9].operands[0], OPERAND_TYPE_OUTPUT, 11);
            instructions[9].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[9].operands[1], OPERAND_TYPE_TEMP, mutation - 10);
            set_replicate(&instructions[9].operands[1], 0);
            init_instruction(&instructions[10], USIL_OP_RET, 0);
            program.instruction_count = 11;
        }
        CHECK(hlsl_compiler_paired_stereo_screen_position_matches(&program, 0) == (mutation == 0));
    }
    for (int item = 0; item < 9; ++item) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_work_indexed_paired_stereo_program(&program, instructions, &relative);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_paired_stereo_screen_position_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_paired_stereo_screen_position_matches(&program, 0));
    }
    USILProgram program;
    USILInstruction instructions[13];
    DXBCOperand relative;
    init_work_indexed_paired_stereo_program(&program, instructions, &relative);
    /* Only clip.x is replaced; the original Y/Z/W remain live. */
    init_instruction(&instructions[9], USIL_OP_MOV, 2);
    init_register_operand(&instructions[9].operands[0], OPERAND_TYPE_OUTPUT, 11);
    instructions[9].operands[0].destination_mask = MASK_Y | MASK_Z | MASK_W;
    init_register_operand(&instructions[9].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[9].operands[1], 0, 1, 2, 3);
    init_instruction(&instructions[10], USIL_OP_RET, 0);
    program.instruction_count = 11;
    CHECK(hlsl_compiler_paired_stereo_screen_position_matches(&program, 0));
    return 0;
}

static int verify_paired_stereo_screen_position_inverse(void) {
    for (int mutation = 0; mutation < 30; ++mutation) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_paired_stereo_screen_program(&program, instructions, &relative);
        if (mutation == 1) {
            instructions[0].operands[2].immediate_words[0] ^= 1u;
        }
        if (mutation == 2) {
            instructions[1].operands[2].imm_values[1] ^= 1u;
        }
        if (mutation == 3) {
            instructions[1].operands[3].swizzle[0] = 1;
        }
        if (mutation == 4) {
            instructions[2].operands[0].destination_mask = MASK_Y;
        }
        if (mutation == 5) {
            instructions[2].operands[1].min_precision = 1;
        }
        if (mutation == 6) {
            instructions[3].operands[1].swizzle[0] = 2;
        }
        if (mutation == 7) {
            instructions[3].operands[2].swizzle[3] = 2;
        }
        if (mutation == 8) {
            relative.swizzle[0] = 1;
        }
        if (mutation == 9) {
            relative.has_neg = true;
        }
        if (mutation == 10) {
            instructions[4].operands[2].rel_offset0++;
            instructions[4].operands[2].index_values[1]++;
        }
        if (mutation == 11) {
            instructions[8].operands[2].register_index++;
            instructions[8].operands[2].index_values[0]++;
        }
        if (mutation == 12) {
            instructions[8].operands[2].rel_op1 = NULL;
        }
        if (mutation == 13) {
            instructions[8].operands[3].swizzle[1] = 2;
        }
        if (mutation == 14) {
            instructions[5].operands[1].swizzle[0] = 0;
        }
        if (mutation == 15) {
            instructions[6].operands[2].imm_values[0] ^= 1u;
        }
        if (mutation == 16) {
            instructions[7].operands[2].swizzle[1] = 1;
        }
        if (mutation == 17) {
            instructions[8].operands[0] = instructions[4].operands[0];
        }
        if (mutation == 18) {
            instructions[1].operands[0].register_index = 1;
        }
        if (mutation == 19) {
            instructions[0].operands[0].register_index = 0;
        }
        if (mutation >= 20 && mutation <= 22) {
            init_instruction(&instructions[11], USIL_OP_MOV, 2);
            init_register_operand(&instructions[11].operands[0], OPERAND_TYPE_OUTPUT, 9);
            instructions[11].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[11].operands[1], OPERAND_TYPE_TEMP, mutation - 20);
            set_replicate(&instructions[11].operands[1], 0);
            init_instruction(&instructions[12], USIL_OP_RET, 0);
            program.instruction_count = 13;
        }
        if (mutation == 23) {
            instructions[11].opcode = USIL_OP_IF;
        }
        if (mutation == 24) {
            program.instruction_count = 8;
        }
        if (mutation == 25) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 26) {
            program.shader_model_major = 3;
        }
        if (mutation == 27) {
            program.shader_model_minor = 1;
        }
        if (mutation == 28) {
            instructions[5].operands[2].index_values[1]++;
        }
        if (mutation == 29) {
            instructions[2].operands[1].type = OPERAND_TYPE_INPUT;
        }
        CHECK(hlsl_compiler_paired_stereo_screen_position_matches(&program, 0) == (mutation == 0));
    }
    for (int item = 0; item < 9; ++item) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_paired_stereo_screen_program(&program, instructions, &relative);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_paired_stereo_screen_position_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_paired_stereo_screen_position_matches(&program, 0));
    }
    for (int collision = 0; collision < 3; ++collision) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_paired_stereo_screen_program(&program, instructions, &relative);
        HLSLEmitterContext context = {0};
        bool skipped[13] = {false};
        LoopOptimizationInfo loops[13] = {0};
        int semantic_claims[13];
        for (int item = 0; item < 13; ++item) {
            semantic_claims[item] = -1;
        }
        if (collision == 1) {
            semantic_claims[7] = 0;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.loop_info = loops;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = semantic_claims;
        context.readable_screen_pos_helper =
            collision == 2 ? "dxbc_paired_stereo_projection_0" : NULL;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(context.compiler_model.screen_projections[0].valid == (collision == 0));
        if (collision == 0) {
            CHECK(context.compiler_model.screen_projections[0].kind ==
                  HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO);
        }
        for (int item = 0; item < 12; ++item) {
            CHECK(skipped[item] == (collision == 0 && item > 0 && item < 9));
        }
        free_d3dcompiler_model(&context);
    }
    USILProgram program;
    USILInstruction instructions[13];
    DXBCOperand relative;
    init_paired_stereo_screen_program(&program, instructions, &relative);
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_paired_stereo_screen_position_matches(&program, 0));
    CHECK(!hlsl_compiler_paired_stereo_screen_position_matches(NULL, 0));
    CHECK(!hlsl_compiler_paired_stereo_screen_position_matches(&program, -1));
    CHECK(
        !hlsl_compiler_paired_stereo_screen_position_matches(&program, program.instruction_count));
    return 0;
}

static void init_interleaved_stereo_screen_program(
    USILProgram *program, USILInstruction instructions[20], DXBCOperand *relative, int gap_count) {
    USILProgram temporary;
    USILInstruction stereo[13];
    USILInstruction copies[16];
    init_paired_stereo_screen_program(&temporary, stereo, relative);
    init_interleaved_paired_screen_program(&temporary, copies, gap_count);
    memset(instructions, 0, 20 * sizeof(*instructions));
    memcpy(instructions, stereo, 5 * sizeof(*instructions));
    for (int item = 0; item < gap_count; ++item) {
        instructions[5 + item] = copies[2 + item];
    }
    const int projection = 5 + gap_count;
    memcpy(instructions + projection, stereo + 5, 4 * sizeof(*instructions));
    init_register_operand(&instructions[projection + 2].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[projection + 2].operands[0].destination_mask = MASK_Y | MASK_Z;
    set_swizzle(&instructions[projection + 2].operands[2], 0, 0, 3, 0);
    init_register_operand(&instructions[projection + 3].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[projection + 3].operands[1], 1, 2, 1, 1);
    init_instruction(&instructions[projection + 4], USIL_OP_RET, 0);
    init_program(program, instructions, projection + 5, 3);
    program->shader_model_major = 5;
}

static int verify_interleaved_stereo_screen_inverse(void) {
    for (int mutation = 0; mutation < 22; ++mutation) {
        USILProgram program;
        USILInstruction instructions[20];
        DXBCOperand relative;
        init_interleaved_stereo_screen_program(&program, instructions, &relative, 4);
        if (mutation == 1) {
            instructions[0].operands[2].immediate_words[0] ^= 1u;
        }
        if (mutation == 2) {
            instructions[2].operands[1].min_precision = 1;
        }
        if (mutation == 3) {
            instructions[3].operands[2].index_values[1]++;
        }
        if (mutation == 4) {
            instructions[5].operands[0].destination_mask = MASK_X;
            set_replicate(&instructions[5].operands[1], 0);
        }
        if (mutation == 5) {
            instructions[6].operands[0].destination_mask = MASK_XY;
            set_swizzle(&instructions[6].operands[1], 2, 3, 2, 2);
        }
        if (mutation == 6) {
            instructions[7].operands[1].imm_values[0] = 1u;
        }
        if (mutation == 7) {
            instructions[8].operands[0].type = OPERAND_TYPE_TEMP;
        }
        if (mutation == 8) {
            instructions[7].opcode = USIL_OP_IF;
        }
        if (mutation == 9) {
            instructions[11].operands[0].register_index = 1;
        }
        if (mutation == 10) {
            instructions[11].operands[2].swizzle[1] = 3;
        }
        if (mutation == 11) {
            instructions[12].operands[1].swizzle[0] = 0;
        }
        if (mutation == 12) {
            instructions[12].operands[2].rel_offset0++;
            instructions[12].operands[2].index_values[1]++;
        }
        if (mutation >= 13 && mutation <= 15) {
            init_instruction(&instructions[13], USIL_OP_MOV, 2);
            init_register_operand(&instructions[13].operands[0], OPERAND_TYPE_OUTPUT, 11);
            instructions[13].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[13].operands[1], OPERAND_TYPE_TEMP, mutation - 13);
            set_replicate(&instructions[13].operands[1], mutation == 14 ? 0 : 2);
            init_instruction(&instructions[14], USIL_OP_RET, 0);
            program.instruction_count = 15;
        }
        if (mutation == 16) {
            relative.swizzle[0] = 1;
        }
        if (mutation == 17) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 18) {
            program.shader_model_major = 3;
        }
        if (mutation == 19) {
            program.shader_model_minor = 1;
        }
        if (mutation == 20) {
            instructions[8].saturate = true;
        }
        if (mutation == 21) {
            instructions[6].precise_mask = MASK_Z;
        }
        int projection = -37;
        CHECK(hlsl_compiler_interleaved_stereo_screen_position_matches(&program, 0, &projection) ==
              (mutation == 0));
        CHECK(projection == (mutation == 0 ? 9 : -37));
    }
    for (int gap_count = 0; gap_count <= 9; ++gap_count) {
        USILProgram program;
        USILInstruction instructions[20];
        DXBCOperand relative;
        init_interleaved_stereo_screen_program(&program, instructions, &relative, gap_count);
        CHECK(hlsl_compiler_interleaved_stereo_screen_position_matches(&program, 0, NULL) ==
              (gap_count >= 1 && gap_count <= 8));
    }
    for (int item = 0; item < 13; ++item) {
        USILProgram program;
        USILInstruction instructions[20];
        DXBCOperand relative;
        init_interleaved_stereo_screen_program(&program, instructions, &relative, 4);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_interleaved_stereo_screen_position_matches(&program, 0, NULL));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_interleaved_stereo_screen_position_matches(&program, 0, NULL));
    }
    for (int collision = 0; collision < 3; ++collision) {
        USILProgram program;
        USILInstruction instructions[20];
        DXBCOperand relative;
        init_interleaved_stereo_screen_program(&program, instructions, &relative, 4);
        HLSLEmitterContext context = {0};
        bool skipped[20] = {false};
        LoopOptimizationInfo loops[20] = {0};
        int semantic_claims[20];
        for (int item = 0; item < 20; ++item) {
            semantic_claims[item] = -1;
        }
        if (collision == 1) {
            semantic_claims[11] = 0;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.loop_info = loops;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = semantic_claims;
        context.readable_screen_pos_helper = collision == 2 ? "dxbc_paired_stereo_split_0" : NULL;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(context.compiler_model.screen_projections[0].valid == (collision == 0));
        if (collision == 0) {
            CHECK(context.compiler_model.screen_projections[0].kind ==
                  HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO_INTERLEAVED);
            CHECK(context.compiler_model.screen_projections[0].projection_instruction == 9);
        }
        for (int item = 0; item < program.instruction_count; ++item) {
            CHECK(skipped[item] ==
                  (collision == 0 && ((item >= 1 && item <= 4) || (item >= 9 && item <= 12))));
        }
        free_d3dcompiler_model(&context);
    }
    USILProgram program;
    USILInstruction instructions[20];
    DXBCOperand relative;
    init_interleaved_stereo_screen_program(&program, instructions, &relative, 4);
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_interleaved_stereo_screen_position_matches(&program, 0, NULL));
    CHECK(!hlsl_compiler_interleaved_stereo_screen_position_matches(NULL, 0, NULL));
    CHECK(!hlsl_compiler_interleaved_stereo_screen_position_matches(&program, INT_MAX, NULL));
    CHECK(!hlsl_compiler_interleaved_stereo_screen_position_matches(&program, -1, NULL));
    /* The homogeneous clip.w and untouched incoming work.y stay available. */
    for (int value = 0; value < 2; ++value) {
        init_instruction(&instructions[13], USIL_OP_MOV, 2);
        init_register_operand(&instructions[13].operands[0], OPERAND_TYPE_OUTPUT, 11);
        instructions[13].operands[0].destination_mask = MASK_X;
        init_register_operand(&instructions[13].operands[1], OPERAND_TYPE_TEMP, value);
        set_replicate(&instructions[13].operands[1], value == 0 ? 3 : 1);
        init_instruction(&instructions[14], USIL_OP_RET, 0);
        program.instruction_count = 15;
        CHECK(hlsl_compiler_interleaved_stereo_screen_position_matches(&program, 0, NULL));
    }
    return 0;
}

static void init_aliased_stereo_screen_program(
    USILProgram *program, USILInstruction instructions[13], DXBCOperand *relative) {
    USILInstruction source[13];
    init_paired_stereo_screen_program(program, source, relative);
    memset(instructions, 0, 13 * sizeof(*instructions));
    instructions[0] = source[0];
    instructions[1] = source[1];
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[1].operands[0].destination_mask = MASK_X | MASK_Z;
    set_swizzle(&instructions[1].operands[1], 0, 0, 1, 0);
    instructions[1].operands[2].imm_values[1] = 0u;
    instructions[1].operands[2].imm_values[2] = 0xbf000000u;
    memcpy(instructions[1].operands[2].immediate_words,
        instructions[1].operands[2].imm_values,
        sizeof(instructions[1].operands[2].imm_values));
    instructions[2] = source[2];
    instructions[2].operands[0].destination_mask = MASK_W;
    set_replicate(relative, 3);
    instructions[3] = source[3];
    instructions[3].operands[0].destination_mask = MASK_XY;
    init_register_operand(&instructions[3].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[3].operands[1], 1);
    set_swizzle(&instructions[3].operands[2], 2, 3, 2, 2);
    instructions[4] = source[5];
    instructions[5] = source[6];
    instructions[6] = source[7];
    instructions[7] = source[8];
    set_swizzle(&instructions[7].operands[3], 0, 1, 0, 0);
    instructions[8] = source[4];
    init_register_operand(&instructions[8].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[8].operands[1], 0, 2, 0, 0);
    set_swizzle(&instructions[8].operands[3], 0, 1, 0, 0);
    init_instruction(&instructions[9], USIL_OP_RET, 0);
    init_program(program, instructions, 10, 3);
    program->shader_model_major = 5;
}

static int verify_work_indexed_aliased_stereo_inverse(void) {
    for (int mutation = 0; mutation < 35; ++mutation) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_aliased_stereo_screen_program(&program, instructions, &relative);
        init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 1);
        instructions[2].operands[0].destination_mask = MASK_Y;
        init_register_operand(&relative, OPERAND_TYPE_TEMP, 1);
        set_replicate(&relative, 1);
        init_register_operand(&instructions[3].operands[1], OPERAND_TYPE_TEMP, 2);
        set_replicate(&instructions[3].operands[1], 1);
        instructions[6].operands[0].destination_mask = MASK_X | MASK_Z;
        set_swizzle(&instructions[6].operands[2], 0, 0, 3, 0);
        set_swizzle(&instructions[7].operands[1], 0, 2, 0, 0);
        if (mutation == 1) {
            instructions[2].operands[0].destination_mask = MASK_X;
        }
        if (mutation == 2) {
            relative.swizzle[0] = 3;
        }
        if (mutation == 3) {
            instructions[3].operands[1].register_index = 1;
        }
        if (mutation == 4) {
            instructions[3].operands[1].swizzle[0] = 3;
        }
        if (mutation == 5) {
            instructions[6].operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 6) {
            instructions[6].operands[2].swizzle[2] = 1;
        }
        if (mutation == 7) {
            instructions[7].operands[1].swizzle[1] = 1;
        }
        if (mutation == 8) {
            instructions[8].operands[2].rel_offset0++;
            instructions[8].operands[2].index_values[1]++;
        }
        if (mutation == 9) {
            instructions[3].precise_mask = MASK_X;
        }
        if (mutation == 10) {
            instructions[6].saturate = true;
        }
        if (mutation >= 11 && mutation < 20) {
            instructions[mutation - 11].saturate = true;
        }
        if (mutation >= 20 && mutation < 29) {
            instructions[mutation - 20].precise_mask = MASK_X;
        }
        if (mutation >= 29) {
            static const int registers[6] = {0, 1, 2, 0, 2, 2};
            static const int lanes[6] = {0, 1, 1, 3, 2, 3};
            init_instruction(&instructions[9], USIL_OP_MOV, 2);
            init_register_operand(&instructions[9].operands[0], OPERAND_TYPE_OUTPUT, 11);
            instructions[9].operands[0].destination_mask = MASK_X;
            init_register_operand(
                &instructions[9].operands[1], OPERAND_TYPE_TEMP, registers[mutation - 29]);
            set_replicate(&instructions[9].operands[1], lanes[mutation - 29]);
            init_instruction(&instructions[10], USIL_OP_RET, 0);
            program.instruction_count = 11;
        }
        CHECK(hlsl_compiler_aliased_stereo_screen_position_matches(&program, 0) ==
              (mutation == 0 || mutation >= 32));
    }
    return 0;
}

static int verify_aliased_stereo_screen_position_inverse(void) {
    for (int mutation = 0; mutation < 28; ++mutation) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_aliased_stereo_screen_program(&program, instructions, &relative);
        if (mutation == 1) {
            instructions[0].operands[2].immediate_words[0] ^= 1u;
        }
        if (mutation == 2) {
            instructions[1].operands[2].imm_values[2] ^= 1u;
        }
        if (mutation == 3) {
            instructions[1].operands[1].swizzle[2] = 2;
        }
        if (mutation == 4) {
            instructions[1].operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 5) {
            instructions[2].operands[0].destination_mask = MASK_X;
        }
        if (mutation == 6) {
            instructions[2].operands[1].min_precision = 1;
        }
        if (mutation == 7) {
            relative.swizzle[0] = 0;
        }
        if (mutation == 8) {
            relative.has_neg = true;
        }
        if (mutation == 9) {
            instructions[3].operands[1].register_index = 0;
        }
        if (mutation == 10) {
            instructions[3].operands[1].swizzle[0] = 3;
        }
        if (mutation == 11) {
            instructions[3].operands[2].swizzle[1] = 2;
        }
        if (mutation == 12) {
            instructions[4].operands[2].index_values[1]++;
        }
        if (mutation == 13) {
            instructions[5].operands[2].imm_values[0] ^= 1u;
        }
        if (mutation == 14) {
            instructions[6].operands[2].swizzle[1] = 1;
        }
        if (mutation == 15) {
            instructions[7].operands[2].rel_offset0++;
            instructions[7].operands[2].index_values[1]++;
        }
        if (mutation == 16) {
            instructions[8].operands[2].register_index++;
            instructions[8].operands[2].index_values[0]++;
        }
        if (mutation == 17) {
            instructions[8].operands[1].swizzle[1] = 1;
        }
        if (mutation == 18) {
            instructions[8].operands[0] = instructions[7].operands[0];
        }
        if (mutation == 19) {
            instructions[3].operands[0].register_index = 1;
        }
        if (mutation >= 20 && mutation <= 22) {
            init_instruction(&instructions[9], USIL_OP_MOV, 2);
            init_register_operand(&instructions[9].operands[0], OPERAND_TYPE_OUTPUT, 9);
            instructions[9].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[9].operands[1], OPERAND_TYPE_TEMP, mutation - 20);
            set_replicate(&instructions[9].operands[1], 0);
            init_instruction(&instructions[10], USIL_OP_RET, 0);
            program.instruction_count = 11;
        }
        if (mutation == 23) {
            instructions[9].opcode = USIL_OP_IF;
        }
        if (mutation == 24) {
            program.instruction_count = 8;
        }
        if (mutation == 25) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 26) {
            program.shader_model_major = 3;
        }
        if (mutation == 27) {
            program.shader_model_minor = 1;
        }
        CHECK(hlsl_compiler_aliased_stereo_screen_position_matches(&program, 0) == (mutation == 0));
    }
    for (int item = 0; item < 9; ++item) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_aliased_stereo_screen_program(&program, instructions, &relative);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_aliased_stereo_screen_position_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_aliased_stereo_screen_position_matches(&program, 0));
    }
    for (int collision = 0; collision < 3; ++collision) {
        USILProgram program;
        USILInstruction instructions[13];
        DXBCOperand relative;
        init_aliased_stereo_screen_program(&program, instructions, &relative);
        HLSLEmitterContext context = {0};
        bool skipped[13] = {false};
        LoopOptimizationInfo loops[13] = {0};
        int semantic_claims[13];
        for (int item = 0; item < 13; ++item) {
            semantic_claims[item] = -1;
        }
        if (collision == 1) {
            semantic_claims[7] = 0;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.loop_info = loops;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = semantic_claims;
        context.readable_screen_pos_helper = collision == 2 ? "dxbc_paired_stereo_alias_0" : NULL;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(context.compiler_model.screen_projections[0].valid == (collision == 0));
        if (collision == 0) {
            CHECK(context.compiler_model.screen_projections[0].kind ==
                  HLSL_COMPILER_SCREEN_PROJECTION_PAIRED_STEREO_ALIASED);
        }
        for (int item = 0; item < 10; ++item) {
            CHECK(skipped[item] == (collision == 0 && item > 0 && item < 9));
        }
        free_d3dcompiler_model(&context);
    }
    USILProgram program;
    USILInstruction instructions[13];
    DXBCOperand relative;
    init_aliased_stereo_screen_program(&program, instructions, &relative);
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_aliased_stereo_screen_position_matches(&program, 0));
    CHECK(!hlsl_compiler_aliased_stereo_screen_position_matches(NULL, 0));
    CHECK(!hlsl_compiler_aliased_stereo_screen_position_matches(&program, -1));
    CHECK(
        !hlsl_compiler_aliased_stereo_screen_position_matches(&program, program.instruction_count));
    /* Offset.zw were never overwritten and may remain live. */
    init_instruction(&instructions[9], USIL_OP_MOV, 2);
    init_register_operand(&instructions[9].operands[0], OPERAND_TYPE_OUTPUT, 9);
    instructions[9].operands[0].destination_mask = MASK_X;
    init_register_operand(&instructions[9].operands[1], OPERAND_TYPE_TEMP, 2);
    set_replicate(&instructions[9].operands[1], 2);
    init_instruction(&instructions[10], USIL_OP_RET, 0);
    program.instruction_count = 11;
    CHECK(hlsl_compiler_aliased_stereo_screen_position_matches(&program, 0));
    return 0;
}

static void init_interleaved_projection_pack_program(
    USILProgram *program, USILInstruction instructions[8]) {
    memset(instructions, 0, sizeof(*instructions) * 8u);

    /* Exact retained ScreenSpace normal form, renumbered to start at zero. */
    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0],
                          OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_Y;
    init_register_operand(&instructions[0].operands[1],
                          OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[0].operands[1], 1);
    init_cbuffer_operand(&instructions[0].operands[2], 0, 5);
    set_replicate(&instructions[0].operands[2], 0);

    init_instruction(&instructions[1], USIL_OP_MUL, 3);
    init_register_operand(&instructions[1].operands[0],
                          OPERAND_TYPE_TEMP, 1);
    instructions[1].operands[0].destination_mask =
        MASK_X | MASK_Z | MASK_W;
    init_register_operand(&instructions[1].operands[1],
                          OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[1].operands[1], 0, 0, 3, 1);
    init_half_vector(&instructions[1].operands[2], true);

    init_instruction(&instructions[2], USIL_OP_MUL, 3);
    init_register_operand(&instructions[2].operands[0],
                          OPERAND_TYPE_TEMP, 0);
    instructions[2].operands[0].destination_mask =
        MASK_Y | MASK_Z | MASK_W;
    init_register_operand(&instructions[2].operands[1],
                          OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[2].operands[1], 1);
    init_cbuffer_operand(&instructions[2].operands[2], 1, 11);
    set_swizzle(&instructions[2].operands[2], 0, 0, 1, 2);

    init_instruction(&instructions[3], USIL_OP_MAD, 4);
    init_register_operand(&instructions[3].operands[0],
                          OPERAND_TYPE_TEMP, 0);
    instructions[3].operands[0].destination_mask = MASK_XYZ;
    init_cbuffer_operand(&instructions[3].operands[1], 1, 10);
    set_swizzle(&instructions[3].operands[1], 0, 1, 2, 0);
    init_register_operand(&instructions[3].operands[2],
                          OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[3].operands[2], 0);
    init_register_operand(&instructions[3].operands[3],
                          OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[3].operands[3], 1, 2, 3, 1);

    init_instruction(&instructions[4], USIL_OP_ADD, 3);
    init_register_operand(&instructions[4].operands[0],
                          OPERAND_TYPE_OUTPUT, 1);
    instructions[4].operands[0].destination_mask = MASK_Z | MASK_W;
    init_register_operand(&instructions[4].operands[1],
                          OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[4].operands[1], 2);
    init_register_operand(&instructions[4].operands[2],
                          OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[4].operands[2], 0, 0, 0, 3);

    /* The packed physical lanes are dead only after these independent
     * overwrites.  The read at instruction six observes the new z lane. */
    init_instruction(&instructions[5], USIL_OP_ADD, 3);
    init_register_operand(&instructions[5].operands[0],
                          OPERAND_TYPE_TEMP, 1);
    instructions[5].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[5].operands[1],
                          OPERAND_TYPE_TEMP, 0);
    init_cbuffer_operand(&instructions[5].operands[2], 1, 12);

    init_instruction(&instructions[6], USIL_OP_MOV, 2);
    init_register_operand(&instructions[6].operands[0],
                          OPERAND_TYPE_TEMP, 1);
    instructions[6].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[6].operands[1],
                          OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[6].operands[1], 2);
    instructions[6].operands[1].has_neg = true;

    init_instruction(&instructions[7], USIL_OP_RET, 0);
    init_program(program, instructions, 8, 2);
}

static bool model_has_interleaved_projection_pack(
    const USILProgram *program, int start) {
    HLSLEmitterContext context;
    bool skip_instruction[8] = {false};
    memset(&context, 0, sizeof(context));
    context.program = program;
    context.skip_instruction = skip_instruction;
    if (!analyze_d3dcompiler_model(&context)) return false;
    bool result = context.compiler_model.interleaved_projection_packs &&
        context.compiler_model.interleaved_projection_packs[start].valid &&
        context.compiler_model.interleaved_projection_packs[start]
                .scale_instruction == start &&
        context.compiler_model.interleaved_projection_packs[start]
                .pack_instruction == start + 1 &&
        context.compiler_model.interleaved_projection_packs[start]
                .add_instruction == start + 4 &&
        !skip_instruction[start] && skip_instruction[start + 1] &&
        skip_instruction[start + 4];
    free_d3dcompiler_model(&context);
    return result;
}

static int verify_interleaved_projection_pack_is_mutation_safe(void) {
    USILInstruction instructions[8];
    USILProgram program;
    init_interleaved_projection_pack_program(&program, instructions);
    CHECK(model_has_interleaved_projection_pack(&program, 0));

    instructions[1].operands[2].immediate_words[3] ^= 1u;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    instructions[0].operands[2].has_neg = true;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    instructions[1].operands[1].swizzle[2] = 2;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    init_register_operand(&instructions[2].operands[1],
                          OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[2].operands[1], 0);
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    instructions[2].operands[0].register_index = 1;
    instructions[2].operands[0].index_values[0] = 1u;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    instructions[4].operands[2].swizzle[3] = 2;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    instructions[5].operands[0].destination_mask = MASK_XY;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    instructions[5].opcode = USIL_OP_IF;
    instructions[5].operand_count = 1;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    instructions[2].opcode = USIL_OP_IF;
    instructions[2].operand_count = 1;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    init_interleaved_projection_pack_program(&program, instructions);
    instructions[4].operands[0].destination_mask = MASK_XY;
    CHECK(!model_has_interleaved_projection_pack(&program, 0));
    return 0;
}

static void init_split_matrix_transform_program(
    USILProgram *program, USILInstruction instructions[17]) {
    memset(instructions, 0, sizeof(*instructions) * 17u);

    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_XYZW;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_INPUT, 0);
    set_replicate(&instructions[0].operands[1], 1);
    init_cbuffer_operand(&instructions[0].operands[2], 2, 5);

    init_instruction(&instructions[1], USIL_OP_MAD, 4);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[1].operands[0].destination_mask = MASK_XYZW;
    init_cbuffer_operand(&instructions[1].operands[1], 2, 4);
    init_register_operand(&instructions[1].operands[2], OPERAND_TYPE_INPUT, 0);
    set_replicate(&instructions[1].operands[2], 0);
    init_register_operand(&instructions[1].operands[3], OPERAND_TYPE_TEMP, 0);

    init_instruction(&instructions[2], USIL_OP_MAD, 4);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[2].operands[0].destination_mask = MASK_XYZW;
    init_cbuffer_operand(&instructions[2].operands[1], 2, 6);
    init_register_operand(&instructions[2].operands[2], OPERAND_TYPE_INPUT, 0);
    set_replicate(&instructions[2].operands[2], 2);
    init_register_operand(&instructions[2].operands[3], OPERAND_TYPE_TEMP, 0);

    init_instruction(&instructions[3], USIL_OP_ADD, 3);
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[3].operands[0].destination_mask = MASK_XYZW;
    init_register_operand(&instructions[3].operands[1], OPERAND_TYPE_TEMP, 0);
    init_cbuffer_operand(&instructions[3].operands[2], 2, 7);

    init_instruction(&instructions[4], USIL_OP_MUL, 3);
    init_register_operand(&instructions[4].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[4].operands[0].destination_mask = MASK_XYZW;
    init_register_operand(&instructions[4].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[4].operands[1], 1);
    init_cbuffer_operand(&instructions[4].operands[2], 3, 18);

    static const int clip_rows[3] = {17, 19, 20};
    static const int clip_components[3] = {0, 2, 3};
    for (int item = 0; item < 3; item++) {
        USILInstruction *mad = &instructions[5 + item];
        init_instruction(mad, USIL_OP_MAD, 4);
        init_register_operand(&mad->operands[0],
                              item == 2 ? OPERAND_TYPE_OUTPUT
                                        : OPERAND_TYPE_TEMP,
                              item == 2 ? 0 : 1);
        mad->operands[0].destination_mask = MASK_XYZW;
        init_cbuffer_operand(&mad->operands[1], 3, clip_rows[item]);
        init_register_operand(&mad->operands[2], OPERAND_TYPE_TEMP, 0);
        set_replicate(&mad->operands[2], clip_components[item]);
        init_register_operand(&mad->operands[3], OPERAND_TYPE_TEMP, 1);
    }

    /* Kill the old clip temporary one lane at a time.  These unrelated moves
     * make the positive case prove liveness, not mere adjacency. */
    for (int component = 0; component < 4; component++) {
        USILInstruction *move = &instructions[8 + component];
        init_instruction(move, USIL_OP_MOV, 2);
        init_register_operand(&move->operands[0], OPERAND_TYPE_TEMP, 0);
        move->operands[0].destination_mask = (uint8_t)(16 << component);
        init_register_operand(&move->operands[1], OPERAND_TYPE_INPUT, 1);
        set_replicate(&move->operands[1], component);
    }

    init_instruction(&instructions[12], USIL_OP_MUL, 3);
    init_register_operand(&instructions[12].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[12].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[12].operands[1], OPERAND_TYPE_INPUT, 0);
    set_replicate(&instructions[12].operands[1], 1);
    init_cbuffer_operand(&instructions[12].operands[2], 2, 5);

    static const int world_rows[3] = {4, 6, 7};
    static const int world_components[3] = {0, 2, 3};
    for (int item = 0; item < 3; item++) {
        USILInstruction *mad = &instructions[13 + item];
        init_instruction(mad, USIL_OP_MAD, 4);
        init_register_operand(&mad->operands[0], OPERAND_TYPE_TEMP, 0);
        mad->operands[0].destination_mask = MASK_XYZ;
        init_cbuffer_operand(&mad->operands[1], 2, world_rows[item]);
        init_register_operand(&mad->operands[2], OPERAND_TYPE_INPUT, 0);
        set_replicate(&mad->operands[2], world_components[item]);
        init_register_operand(&mad->operands[3], OPERAND_TYPE_TEMP, 0);
    }
    init_instruction(&instructions[16], USIL_OP_RET, 0);
    init_program(program, instructions, 17, 2);
}

static int verify_split_matrix_transform_inverse_is_mutation_safe(void) {
    USILInstruction instructions[17];
    USILProgram program;
    int world = -1;
    init_split_matrix_transform_program(&program, instructions);
    CHECK(hlsl_compiler_split_matrix_transform_matches(&program, 0, &world));
    CHECK(world == 12);

    instructions[1].operands[1].rel_offset0 = 5;
    instructions[1].operands[1].index_values[1] = 5u;
    CHECK(!hlsl_compiler_split_matrix_transform_matches(&program, 0, &world));
    instructions[1].operands[1].rel_offset0 = 4;
    instructions[1].operands[1].index_values[1] = 4u;

    set_replicate(&instructions[15].operands[2], 0);
    CHECK(!hlsl_compiler_split_matrix_transform_matches(&program, 0, &world));
    set_replicate(&instructions[15].operands[2], 3);

    instructions[14].operands[1].rel_offset0 = 7;
    instructions[14].operands[1].index_values[1] = 7u;
    CHECK(!hlsl_compiler_split_matrix_transform_matches(&program, 0, &world));
    instructions[14].operands[1].rel_offset0 = 6;
    instructions[14].operands[1].index_values[1] = 6u;

    init_register_operand(&instructions[8].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[8].operands[1], 1);
    CHECK(!hlsl_compiler_split_matrix_transform_matches(&program, 0, &world));
    init_register_operand(&instructions[8].operands[1], OPERAND_TYPE_INPUT, 1);
    set_replicate(&instructions[8].operands[1], 0);

    instructions[6].operands[3].register_index = 0;
    instructions[6].operands[3].index_values[0] = 0u;
    CHECK(!hlsl_compiler_split_matrix_transform_matches(&program, 0, &world));
    instructions[6].operands[3].register_index = 1;
    instructions[6].operands[3].index_values[0] = 1u;
    CHECK(hlsl_compiler_split_matrix_transform_matches(&program, 0, &world));
    return 0;
}

static void init_cross_product_order_program(
    USILProgram *program, USILInstruction instructions[4]) {
    memset(instructions, 0, sizeof(*instructions) * 4u);
    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[0].operands[1], 3);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, 0);

    init_instruction(&instructions[1], USIL_OP_MUL, 3);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[1].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[1].operands[1], 1, 2, 0, 1);
    init_register_operand(&instructions[1].operands[2], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[1].operands[2], 2, 0, 1, 2);

    init_instruction(&instructions[2], USIL_OP_MAD, 4);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[2].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[2].operands[1], 1, 2, 0, 1);
    init_register_operand(&instructions[2].operands[2], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[2].operands[2], 2, 0, 1, 2);
    init_register_operand(&instructions[2].operands[3], OPERAND_TYPE_TEMP, 2);
    instructions[2].operands[3].has_neg = true;
    init_instruction(&instructions[3], USIL_OP_RET, 0);
    init_program(program, instructions, 4, 3);
}

static int verify_cross_product_order_inverse_is_mutation_safe(void) {
    USILInstruction instructions[4];
    USILProgram program;
    init_cross_product_order_program(&program, instructions);
    CHECK(hlsl_compiler_cross_product_mul_reverses_source(&program, 1));
    CHECK(model_swaps_binary(&program, 1, true) == 0);

    instructions[2].operands[1].swizzle[0] = 0;
    CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, 1));
    instructions[2].operands[1].swizzle[0] = 1;

    instructions[2].operands[3].has_neg = false;
    CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, 1));
    instructions[2].operands[3].has_neg = true;

    instructions[0].operands[0].register_index = 3;
    instructions[0].operands[0].index_values[0] = 3u;
    CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, 1));
    instructions[0].operands[0].register_index = 0;
    instructions[0].operands[0].index_values[0] = 0u;

    instructions[0].operands[0].destination_mask = MASK_XY;
    CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, 1));
    instructions[0].operands[0].destination_mask = MASK_XYZ;

    instructions[1].saturate = true;
    CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, 1));
    instructions[1].saturate = false;
    CHECK(hlsl_compiler_cross_product_mul_reverses_source(&program, 1));
    return 0;
}

static void init_cross_normalization_copy_program(
    USILProgram *program, USILInstruction instructions[7]) {
    USILInstruction cross[4];
    init_cross_product_order_program(program, cross);
    memset(instructions, 0, 7 * sizeof(*instructions));
    init_instruction(&instructions[0], USIL_OP_DP3, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[0].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 1);
    instructions[0].operands[2] = instructions[0].operands[1];
    init_instruction(&instructions[1], USIL_OP_RSQ, 2);
    instructions[1].operands[0] = instructions[0].operands[0];
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[1].operands[1], 3);
    init_instruction(&instructions[2], USIL_OP_MUL, 3);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[2].operands[0].destination_mask = MASK_XYZ;
    instructions[2].operands[1] = instructions[1].operands[1];
    init_register_operand(&instructions[2].operands[2], OPERAND_TYPE_TEMP, 1);
    init_instruction(&instructions[3], USIL_OP_MOV, 2);
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_OUTPUT, 7);
    instructions[3].operands[0].destination_mask = MASK_XYZ;
    instructions[3].operands[1] = instructions[2].operands[2];
    instructions[4] = cross[1];
    instructions[5] = cross[2];
    instructions[6] = cross[3];
    init_program(program, instructions, 7, 3);
    program->shader_model_major = 5;
}

static int verify_cross_normalization_copy_inverse(void) {
    for (int mutation = 0; mutation < 17; ++mutation) {
        USILProgram program;
        USILInstruction instructions[7];
        init_cross_normalization_copy_program(&program, instructions);
        if (mutation == 1) {
            instructions[0].operands[2].swizzle[1] = 0;
        }
        if (mutation == 2) {
            instructions[0].operands[0].destination_mask = MASK_X;
        }
        if (mutation == 3) {
            instructions[1].opcode = USIL_OP_SQRT;
        }
        if (mutation == 4) {
            instructions[1].operands[1].swizzle[0] = 2;
        }
        if (mutation == 5) {
            instructions[2].operands[1].register_index = 0;
        }
        if (mutation == 6) {
            instructions[2].operands[2].swizzle[0] = 2;
        }
        if (mutation == 7) {
            instructions[3].operands[0].type = OPERAND_TYPE_TEMP;
        }
        if (mutation == 8) {
            instructions[3].operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 9) {
            instructions[3].operands[1].has_neg = true;
        }
        if (mutation == 10) {
            instructions[4].operands[1].swizzle[0] = 0;
        }
        if (mutation == 11) {
            instructions[5].operands[3].has_neg = false;
        }
        if (mutation == 12) {
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        }
        if (mutation == 13) {
            program.shader_model_major = 3;
        }
        if (mutation == 14) {
            program.shader_model_minor = 1;
        }
        if (mutation == 15) {
            instructions[3].opcode = USIL_OP_RET;
        }
        if (mutation == 16) {
            instructions[2].operands[0].register_index = 0;
        }
        CHECK(hlsl_compiler_cross_product_mul_reverses_source(&program, 4) == (mutation == 0));
        if (mutation == 0) {
            CHECK(model_swaps_binary(&program, 4, true) == 0);
        }
    }
    for (int item = 0; item < 6; ++item) {
        USILProgram program;
        USILInstruction instructions[7];
        init_cross_normalization_copy_program(&program, instructions);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, 4));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, 4));
    }
    USILProgram program;
    USILInstruction instructions[7];
    init_cross_normalization_copy_program(&program, instructions);
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_cross_product_mul_reverses_source(&program, 4));
    CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, -1));
    CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, INT_MAX));
    program.instructions = NULL;
    CHECK(!hlsl_compiler_cross_product_mul_reverses_source(&program, 4));
    return 0;
}

static void init_quadratic_sh_program(USILProgram *program,
                                      USILInstruction instructions[8]) {
    memset(instructions, 0, sizeof(*instructions) * 8u);
    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[0].operands[1], 1);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[0].operands[2], 1);

    init_instruction(&instructions[1], USIL_OP_MAD, 4);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[1].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[1].operands[1], 0);
    init_register_operand(&instructions[1].operands[2], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[1].operands[2], 0);
    init_register_operand(&instructions[1].operands[3], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[1].operands[3], 3);
    instructions[1].operands[3].has_neg = true;

    init_instruction(&instructions[2], USIL_OP_MUL, 3);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[2].operands[0].destination_mask = MASK_XYZW;
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[2].operands[1], 1, 2, 2, 0);
    init_register_operand(&instructions[2].operands[2], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[2].operands[2], 0, 1, 2, 2);

    for (int component = 0; component < 3; component++) {
        USILInstruction *dot = &instructions[3 + component];
        init_instruction(dot, USIL_OP_DP4, 3);
        init_register_operand(&dot->operands[0], OPERAND_TYPE_TEMP, 3);
        dot->operands[0].destination_mask = (uint8_t)(16 << component);
        init_cbuffer_operand(&dot->operands[1], 0, 42 + component);
        init_register_operand(&dot->operands[2], OPERAND_TYPE_TEMP, 2);
    }

    init_instruction(&instructions[6], USIL_OP_MAD, 4);
    init_register_operand(&instructions[6].operands[0], OPERAND_TYPE_OUTPUT, 0);
    instructions[6].operands[0].destination_mask = MASK_XYZ;
    init_cbuffer_operand(&instructions[6].operands[1], 0, 45);
    set_swizzle(&instructions[6].operands[1], 0, 1, 2, 0);
    init_register_operand(&instructions[6].operands[2], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[6].operands[2], 3);
    init_register_operand(&instructions[6].operands[3], OPERAND_TYPE_TEMP, 3);
    init_instruction(&instructions[7], USIL_OP_RET, 0);
    init_program(program, instructions, 8, 4);
}

static int model_preserves_vector_output(const USILProgram *program,
                                         int instruction,
                                         bool expected) {
    HLSLEmitterContext context;
    memset(&context, 0, sizeof(context));
    context.program = program;
    CHECK(analyze_d3dcompiler_model(&context));
    CHECK(compiler_model_preserves_vector_output(&context, instruction) ==
          expected);
    free_d3dcompiler_model(&context);
    return 0;
}

static int verify_quadratic_sh_inverse_is_mutation_safe(void) {
    USILInstruction instructions[8];
    USILProgram program;
    init_quadratic_sh_program(&program, instructions);
    CHECK(model_preserves_vector_output(&program, 6, true) == 0);

    instructions[4].operands[1].rel_offset0 = 44;
    instructions[4].operands[1].index_values[1] = 44u;
    CHECK(model_preserves_vector_output(&program, 6, false) == 0);
    instructions[4].operands[1].rel_offset0 = 43;
    instructions[4].operands[1].index_values[1] = 43u;

    instructions[1].operands[3].has_neg = false;
    CHECK(model_preserves_vector_output(&program, 6, false) == 0);
    instructions[1].operands[3].has_neg = true;

    instructions[2].operands[1].swizzle[0] = 0;
    CHECK(model_preserves_vector_output(&program, 6, false) == 0);
    instructions[2].operands[1].swizzle[0] = 1;

    instructions[6].operands[0].destination_mask = MASK_XY;
    CHECK(model_preserves_vector_output(&program, 6, false) == 0);
    return 0;
}

static int model_swaps_binary(const USILProgram *program, int instruction,
                              bool expected) {
    HLSLEmitterContext context;
    memset(&context, 0, sizeof(context));
    context.program = program;
    CHECK(analyze_d3dcompiler_model(&context));
    CHECK(compiler_model_swaps_binary_operands(&context, instruction) ==
          expected);
    free_d3dcompiler_model(&context);
    return 0;
}

static int verify_fresh_destination_order_is_mutation_safe(void) {
    USILInstruction instructions[3];
    USILProgram program;
    memset(instructions, 0, sizeof(instructions));
    init_instruction(&instructions[0], USIL_OP_SQRT, 2);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_Y;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[0].operands[1], 1);
    init_instruction(&instructions[1], USIL_OP_MUL, 3);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[1].operands[0].destination_mask = MASK_Y;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[1].operands[1], 0);
    init_register_operand(&instructions[1].operands[2], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[1].operands[2], 1);
    init_instruction(&instructions[2], USIL_OP_RET, 0);
    init_program(&program, instructions, 3, 2);
    CHECK(model_swaps_binary(&program, 1, true) == 0);

    instructions[0].operands[0].register_index = 2;
    instructions[0].operands[0].index_values[0] = 2u;
    program.temp_count = 3;
    CHECK(model_swaps_binary(&program, 1, false) == 0);

    init_instruction(&instructions[0], USIL_OP_MIN, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[0].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 6);
    set_replicate(&instructions[0].operands[1], 1);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, 6);
    set_replicate(&instructions[0].operands[2], 0);
    init_instruction(&instructions[1], USIL_OP_MIN, 3);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[1].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 6);
    set_replicate(&instructions[1].operands[1], 2);
    init_register_operand(&instructions[1].operands[2], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[1].operands[2], 3);
    program.temp_count = 7;
    CHECK(model_swaps_binary(&program, 1, true) == 0);

    instructions[0].operands[0].register_index = 2;
    instructions[0].operands[0].index_values[0] = 2u;
    CHECK(model_swaps_binary(&program, 1, false) == 0);
    return 0;
}

static int verify_full_width_extrema_input_order(void) {
    const USILOpcode opcodes[] = {USIL_OP_MIN, USIL_OP_MAX};
    for (size_t operation = 0; operation < sizeof(opcodes) / sizeof(opcodes[0]); ++operation) {
        USILInstruction instructions[2] = {0};
        init_instruction(&instructions[0], opcodes[operation], 3);
        init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
        instructions[0].operands[0].destination_mask = MASK_XYZW;
        init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_INPUT, 0);
        init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_INPUT, 0);
        set_swizzle(&instructions[0].operands[1], 1, 2, 3, 0);
        init_instruction(&instructions[1], USIL_OP_RET, 0);
        USILProgram program;
        init_program(&program, instructions, 2, 1);
        CHECK(model_swaps_binary(&program, 0, true) == 0);
        /* This inverse was measured on a plain full-width input pair. */
        instructions[0].precise_mask = 1;
        CHECK(model_swaps_binary(&program, 0, false) == 0);
        instructions[0].precise_mask = 0;
        instructions[0].operands[1].has_abs = true;
        CHECK(model_swaps_binary(&program, 0, false) == 0);
        instructions[0].operands[1].has_abs = false;
        instructions[0].operands[0].destination_mask = MASK_X | MASK_Z;
        CHECK(model_swaps_binary(&program, 0, false) == 0);
    }
    return 0;
}

static int verify_modified_input_product_order(void) {
    USILInstruction instructions[2] = {0};
    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_OUTPUT, 0);
    instructions[0].operands[0].destination_mask = MASK_XYZW;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_INPUT, 0);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_INPUT, 0);
    set_swizzle(&instructions[0].operands[1], 1, 2, 3, 0);
    instructions[0].operands[2].has_abs = true;
    instructions[0].operands[2].has_neg = true;
    init_instruction(&instructions[1], USIL_OP_RET, 0);
    USILProgram program;
    init_program(&program, instructions, 2, 0);
    CHECK(model_swaps_binary(&program, 0, true) == 0);
    instructions[0].precise_mask = 1;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    instructions[0].precise_mask = 0;
    instructions[0].saturate = true;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    instructions[0].saturate = false;
    instructions[0].operands[0].destination_mask = MASK_X | MASK_Z;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    return 0;
}

static int verify_static_domain_difference_order(void) {
    USILInstruction instructions[2] = {0};
    init_instruction(&instructions[0], USIL_OP_ADD, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_XYZW;
    uint32_t negative_modifier = 1u | (1u << 6);
    for (unsigned source = 1; source <= 2; ++source) {
        DXBCOperand *operand = &instructions[0].operands[source];
        init_register_operand(operand, OPERAND_TYPE_INPUT_CONTROL_POINT, (int)source - 1);
        operand->register_index_dim = 2;
        operand->index_has_immediate[1] = true;
        operand->index_values[1] = 0;
        operand->rel_offset0 = 0;
    }
    DXBCOperand *negative = &instructions[0].operands[1];
    negative->has_neg = true;
    negative->extended_token_count = 1;
    negative->extended_tokens = &negative_modifier;
    init_instruction(&instructions[1], USIL_OP_RET, 0);
    USILProgram program;
    init_program(&program, instructions, 2, 1);
    program.program_type = DXBC_PROGRAM_TYPE_DOMAIN;
    program.has_stage_contract = program.has_parsed_signature_authority = true;
    program.tessellation.valid = true;
    program.tessellation.input_control_point_count = 4;
    DXBCSignatureElement field = {0};
    field.component_type = 3;
    field.mask = 15;
    program.inputs = &field;
    program.input_count = program.input_alloc = 1;
    CHECK(model_swaps_binary(&program, 0, true) == 0);

    instructions[0].precise_mask = 1;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    instructions[0].precise_mask = 0;
    instructions[0].saturate = true;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    instructions[0].saturate = false;
    instructions[0].operands[0].destination_mask = MASK_XYZ;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    instructions[0].operands[0].destination_mask = MASK_XYZW;
    negative->has_abs = true;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    negative->has_abs = false;
    negative_modifier = 1u | (3u << 6);
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    negative_modifier = 1u | (1u << 6);
    negative->index_representations[0] = 2;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    negative->index_representations[0] = 0;
    program.tessellation.input_control_point_count = 1;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    program.tessellation.input_control_point_count = 4;
    field.component_type = 2;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    field.component_type = 3;
    program.has_stage_contract = false;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    program.has_stage_contract = true;
    program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
    CHECK(model_swaps_binary(&program, 0, false) == 0);
    return 0;
}

static int verify_float_truthiness_comparison(void) {
    for (int mutation = 0; mutation < 12; ++mutation) {
        USILProgram program;
        USILInstruction instruction;
        init_program(&program, &instruction, 1, 2);
        program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        program.shader_model_major = 5;
        snprintf(program.shader_type_model, sizeof(program.shader_type_model), "ps_5_0");
        init_instruction(&instruction, USIL_OP_NE, 3);
        init_register_operand(&instruction.operands[0], OPERAND_TYPE_TEMP, 0);
        instruction.operands[0].destination_mask = MASK_X;
        instruction.operands[1].type = OPERAND_TYPE_IMMEDIATE32;
        instruction.operands[1].imm_value_count = 4;
        instruction.operands[1].immediate_word_count = 4;
        init_register_operand(&instruction.operands[2], OPERAND_TYPE_TEMP, 1);
        set_replicate(&instruction.operands[2], 3);
        if (mutation == 1) {
            instruction.operands[1].imm_value_count = 1;
            instruction.operands[1].immediate_word_count = 1;
        }
        if (mutation == 2) {
            instruction.operands[1].imm_values[2] = 1;
        }
        if (mutation == 3) {
            instruction.operands[1].immediate_words[2] = 1;
        }
        if (mutation == 4) {
            instruction.operands[1].has_neg = true;
        }
        if (mutation == 5) {
            instruction.operands[2].has_abs = true;
        }
        if (mutation == 6) {
            instruction.opcode = USIL_OP_INE;
        }
        if (mutation == 7) {
            instruction.operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 8) {
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        }
        if (mutation == 9) {
            program.shader_model_major = 6;
        }
        if (mutation == 10) {
            instruction.saturate = true;
        }
        if (mutation == 11) {
            instruction.precise_mask = MASK_X;
        }
        CHECK(compiler_float_truthiness_comparison(&program, &instruction) == (mutation == 0));
    }
    return 0;
}

static int verify_vertex_float_truthiness_comparison(void) {
    for (unsigned major = 4; major <= 5; ++major) {
        for (unsigned mutation = 0; mutation < 12; ++mutation) {
            USILProgram program;
            USILInstruction instruction;
            init_program(&program, &instruction, 1, 2);
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
            program.shader_model_major = (uint8_t)major;
            program.has_stage_contract = true;
            program.has_parsed_signature_authority = true;
            snprintf(
                program.shader_type_model, sizeof(program.shader_type_model), "vs_%u_0", major);
            init_instruction(&instruction, USIL_OP_NE, 3);
            init_register_operand(&instruction.operands[0], OPERAND_TYPE_TEMP, 0);
            instruction.operands[0].destination_mask = MASK_X;
            instruction.operands[1].type = OPERAND_TYPE_IMMEDIATE32;
            instruction.operands[1].imm_value_count = 4;
            instruction.operands[1].immediate_word_count = 4;
            init_register_operand(&instruction.operands[2], OPERAND_TYPE_TEMP, 1);
            set_replicate(&instruction.operands[2], 3);
            switch (mutation) {
                case 1:
                    program.has_stage_contract = false;
                    break;
                case 2:
                    program.has_parsed_signature_authority = false;
                    break;
                case 3:
                    program.program_type = DXBC_PROGRAM_TYPE_GEOMETRY;
                    break;
                case 4:
                    program.shader_type_model[0] = 'p';
                    break;
                case 5:
                    program.shader_model_major = 6;
                    break;
                case 6:
                    program.shader_model_minor = 1;
                    break;
                case 7:
                    instruction.operands[1].immediate_words[3] = UINT32_C(0x80000000);
                    break;
                case 8:
                    instruction.operands[0].destination_mask = MASK_XY;
                    break;
                case 9:
                    instruction.operands[2].has_abs = true;
                    break;
                case 10:
                    instruction.operands[2].min_precision = 1;
                    break;
                case 11:
                    instruction.precise_mask = MASK_X;
                    break;
            }
            CHECK(compiler_float_truthiness_comparison(&program, &instruction) == (mutation == 0));
        }
    }
    return 0;
}

static void init_derivative_product_program(USILProgram *program, USILInstruction instructions[4]) {
    init_program(program, instructions, 4, 3);
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program->shader_model_major = 5;
    snprintf(program->shader_type_model, sizeof(program->shader_type_model), "ps_5_0");
    for (int index = 0; index < 4; ++index) {
        init_instruction(&instructions[index],
            index == 0   ? USIL_OP_MUL
            : index == 1 ? USIL_OP_DERIV_RTX_COARSE
            : index == 2 ? USIL_OP_DERIV_RTY_COARSE
                         : USIL_OP_ADD,
            index == 1 || index == 2 ? 2 : 3);
        init_register_operand(&instructions[index].operands[0], OPERAND_TYPE_TEMP, 0);
        instructions[index].operands[0].destination_mask = index == 1 ? MASK_Z : MASK_Y;
    }
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[0].operands[1], 3);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[0].operands[2], 0);
    for (int index = 1; index < 4; ++index) {
        init_register_operand(&instructions[index].operands[1], OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[index].operands[1], 1);
    }
    init_register_operand(&instructions[3].operands[2], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[3].operands[2], 2);
    instructions[3].operands[1].has_abs = true;
    instructions[3].operands[2].has_abs = true;
}

static int verify_derivative_product_order(void) {
    for (int mutation = 0; mutation < 13; ++mutation) {
        USILProgram program;
        USILInstruction instructions[4];
        init_derivative_product_program(&program, instructions);
        if (mutation == 1) {
            instructions[0].saturate = true;
        }
        if (mutation == 2) {
            instructions[0].precise_mask = MASK_Y;
        }
        if (mutation == 3) {
            instructions[0].operands[2].has_neg = true;
        }
        if (mutation == 4) {
            instructions[1].operands[0].destination_mask = MASK_Y;
        }
        if (mutation == 5) {
            set_replicate(&instructions[2].operands[1], 2);
        }
        if (mutation == 6) {
            instructions[3].operands[1].has_abs = false;
        }
        if (mutation == 7) {
            instructions[3].operands[2].has_neg = true;
        }
        if (mutation == 8) {
            instructions[2].opcode = USIL_OP_DERIV_RTY_FINE;
        }
        if (mutation == 9) {
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        }
        if (mutation == 10) {
            instructions[0].operands[1].min_precision = 1;
        }
        if (mutation == 11) {
            program.instruction_count = 3;
        }
        if (mutation == 12) {
            instructions[3].operands[0].destination_mask = MASK_XY;
        }
        CHECK(hlsl_compiler_product_reverses_source(&program, 0) == (mutation == 0));
        if (mutation == 0) {
            CHECK(model_swaps_binary(&program, 0, true) == 0);
        }
    }
    return 0;
}

static void init_threshold_derivative_product(
    USILProgram *program, USILInstruction instructions[5]) {
    USILInstruction adjacent[4];
    init_derivative_product_program(program, adjacent);
    instructions[0] = adjacent[0];
    for (int item = 1; item < 4; ++item) {
        instructions[item + 1] = adjacent[item];
    }
    program->instructions = instructions;
    program->instruction_count = 5;
    program->instruction_alloc = 5;
    program->has_stage_contract = true;
    program->has_parsed_signature_authority = true;
    init_instruction(&instructions[1], USIL_OP_MAD, 4);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[1].operands[0].destination_mask = MASK_X;
    instructions[1].operands[1] = instructions[0].operands[1];
    instructions[1].operands[2] = instructions[0].operands[2];
    init_half_scalar(&instructions[1].operands[3]);
}

static int verify_threshold_derivative_product_order(void) {
    for (int mutation = 0; mutation < 24; ++mutation) {
        USILProgram program;
        USILInstruction instructions[5];
        init_threshold_derivative_product(&program, instructions);
        switch (mutation) {
            case 1:
                program.has_parsed_signature_authority = false;
                break;
            case 2:
                program.has_stage_contract = false;
                break;
            case 3:
                program.instruction_alloc = 4;
                break;
            case 4:
                instructions[1].saturate = true;
                break;
            case 5:
                instructions[1].precise_mask = MASK_X;
                break;
            case 6:
                instructions[1].opcode = USIL_OP_ADD;
                break;
            case 7:
                instructions[1].operands[0].destination_mask = MASK_Y;
                break;
            case 8:
                instructions[1].operands[0].destination_mask = MASK_W;
                break;
            case 9:
                set_replicate(&instructions[1].operands[1], 2);
                break;
            case 10:
                instructions[1].operands[2].has_abs = true;
                break;
            case 11:
                instructions[1].operands[3].imm_values[0] = UINT32_C(0x7fc00001);
                instructions[1].operands[3].immediate_words[0] = UINT32_C(0x7fc00001);
                break;
            case 12:
                instructions[1].operands[3].immediate_words[0] ^= 1u;
                break;
            case 13:
                instructions[1].operands[3].imm_value_count = 4;
                break;
            case 14:
                instructions[1].operands[3].min_precision = 1;
                break;
            case 15:
                instructions[1].operands[3].rel_op0 = &instructions[1].operands[0];
                break;
            case 16:
                instructions[1].operands[0].rel_op0 = &instructions[1].operands[0];
                break;
            case 17:
                instructions[0].operands[1].min_precision = 1;
                break;
            case 18:
                set_replicate(&instructions[2].operands[1], 3);
                break;
            case 19:
                instructions[4].operands[1].has_abs = false;
                break;
            case 20:
                instructions[1].operands[0].destination_mask = MASK_XYZW;
                break;
            case 21:
                program.shader_model_major = 4;
                break;
            case 22:
                instructions[1].operands[1] = instructions[1].operands[2];
                break;
            case 23:
                program.instruction_count = 4;
                break;
        }
        CHECK(hlsl_compiler_threshold_derivative_product_preserves_source(&program, 0) ==
              (mutation == 0));
        if (mutation == 0) {
            CHECK(model_swaps_binary(&program, 0, false) == 0);
            const DXBCOperand saved = instructions[4].operands[1];
            instructions[4].operands[1] = instructions[4].operands[2];
            instructions[4].operands[2] = saved;
            CHECK(hlsl_compiler_threshold_derivative_product_preserves_source(&program, 0));
        }
    }
    return 0;
}

static void init_packed_blend_product(
    USILProgram *program, USILInstruction instructions[4], int scalar) {
    static uint32_t negate = 0x41u;
    init_program(program, instructions, 4, 9);
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program->shader_model_major = 5;
    program->has_stage_contract = true;
    program->has_parsed_signature_authority = true;
    for (int item = 0; item < 3; ++item) {
        init_instruction(&instructions[item],
            item == 0   ? USIL_OP_ADD
            : item == 1 ? USIL_OP_MAD
                        : USIL_OP_MUL,
            item == 1 ? 4 : 3);
        for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
            init_register_operand(&instructions[item].operands[operand], OPERAND_TYPE_TEMP, 4);
        }
        instructions[item].operands[0].destination_mask = MASK_XYZ;
    }
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 7);
    set_replicate(&instructions[0].operands[1], scalar);
    instructions[0].operands[1].has_neg = true;
    instructions[0].operands[1].extended_token_count = 1;
    instructions[0].operands[1].extended_tokens = &negate;
    set_replicate(&instructions[1].operands[1], 3);
    init_register_operand(&instructions[1].operands[3], OPERAND_TYPE_TEMP, 7);
    set_replicate(&instructions[1].operands[3], scalar);
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 7);
    set_swizzle(&instructions[2].operands[1], 0, scalar == 1 ? 2 : 1, 3, 0);
    init_instruction(&instructions[3], USIL_OP_RET, 0);
}

static int verify_packed_blend_product_order(void) {
    for (int scalar = 1; scalar <= 2; ++scalar) {
        USILProgram program;
        USILInstruction instructions[4];
        init_packed_blend_product(&program, instructions, scalar);
        CHECK(hlsl_compiler_product_reverses_source(&program, 2));
        CHECK(model_swaps_binary(&program, 2, true) == 0);
        CHECK(!hlsl_compiler_product_reverses_source(&program, -1));
        CHECK(!hlsl_compiler_product_reverses_source(&program, 4));
        for (int item = 0; item < 3; ++item) {
            for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
                DXBCOperand *value = &instructions[item].operands[operand];
                const DXBCOperand saved = *value;
                for (int mutation = 0; mutation < 11; ++mutation) {
                    switch (mutation) {
                        case 0:
                            value->has_neg = !value->has_neg;
                            break;
                        case 1:
                            value->has_abs = true;
                            break;
                        case 2:
                            value->min_precision = 1;
                            break;
                        case 3:
                            value->register_index_dim = 2;
                            break;
                        case 4:
                            value->index_has_immediate[0] = false;
                            break;
                        case 5:
                            value->index_values[0] ^= 1u;
                            break;
                        case 6:
                            value->index_representations[0] = 1;
                            break;
                        case 7:
                            value->rel_op0 = value;
                            break;
                        case 8:
                            value->extended_token_count = 2;
                            break;
                        case 9:
                            value->type = OPERAND_TYPE_INPUT;
                            break;
                        case 10:
                            value->register_index = -1;
                            break;
                    }
                    CHECK(!hlsl_compiler_product_reverses_source(&program, 2));
                    *value = saved;
                }
                if (operand == 0) {
                    value->destination_mask = MASK_XY;
                } else {
                    value->swizzle[0] ^= 1u;
                }
                CHECK(!hlsl_compiler_product_reverses_source(&program, 2));
                *value = saved;
            }
            instructions[item].precise_mask = MASK_X;
            CHECK(!hlsl_compiler_product_reverses_source(&program, 2));
            instructions[item].precise_mask = 0;
            instructions[item].saturate = true;
            CHECK(!hlsl_compiler_product_reverses_source(&program, 2));
            instructions[item].saturate = false;
        }
        program.has_parsed_signature_authority = false;
        CHECK(!hlsl_compiler_product_reverses_source(&program, 2));
        program.has_parsed_signature_authority = true;
        program.has_stage_contract = false;
        CHECK(!hlsl_compiler_product_reverses_source(&program, 2));
        program.has_stage_contract = true;
        program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        CHECK(!hlsl_compiler_product_reverses_source(&program, 2));
        program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        program.shader_model_major = 4;
        CHECK(!hlsl_compiler_product_reverses_source(&program, 2));
    }
    return 0;
}

static void init_half_gradient_program(
    USILProgram *program, USILInstruction instructions[6], bool gap) {
    USILInstruction derivatives[4];
    init_derivative_product_program(program, derivatives);
    memset(instructions, 0, 6 * sizeof(*instructions));
    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[0].operands[0].destination_mask = MASK_W;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 1);
    set_replicate(&instructions[0].operands[1], 3);
    init_half_scalar(&instructions[0].operands[2]);
    if (gap) {
        init_instruction(&instructions[1], USIL_OP_MUL, 3);
        init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 2);
        instructions[1].operands[0].destination_mask = MASK_XYZ;
        init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 1);
        set_swizzle(&instructions[1].operands[1], 0, 1, 2, 0);
        init_half_vector(&instructions[1].operands[2], false);
    }
    memcpy(instructions + 1 + gap, derivatives, sizeof(derivatives));
    init_program(program, instructions, 5 + gap, 3);
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program->shader_model_major = 5;
}

static int verify_half_gradient_boundary(void) {
    for (int gap = 0; gap < 2; ++gap) {
        USILProgram program;
        USILInstruction instructions[6];
        init_half_gradient_program(&program, instructions, gap != 0);
        CHECK(hlsl_compiler_half_gradient_boundary_matches(&program, 0));
        CHECK(!hlsl_compiler_half_gradient_boundary_matches(NULL, 0));
        CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, -1));
        CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, INT_MAX));
        for (int item = 0; item < program.instruction_count; ++item) {
            const USILInstruction saved = instructions[item];
            instructions[item].opcode = USIL_OP_NOP;
            CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
            instructions[item] = saved;
            instructions[item].saturate = true;
            CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
            instructions[item] = saved;
            instructions[item].precise_mask = MASK_X;
            CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
            instructions[item] = saved;
            --instructions[item].operand_count;
            CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
            instructions[item] = saved;
            for (int operand = 0; operand < saved.operand_count; ++operand) {
                DXBCOperand *value = &instructions[item].operands[operand];
                value->min_precision = 1;
                CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
                *value = saved.operands[operand];
                uint32_t extension = 0x1234u;
                value->extended_token_count = 1;
                value->extended_tokens = &extension;
                CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
                *value = saved.operands[operand];
                value->has_neg = true;
                CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
                *value = saved.operands[operand];
                value->rel_op0 = &instructions[0].operands[0];
                CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
                *value = saved.operands[operand];
                if (value->type == OPERAND_TYPE_TEMP) {
                    value->index_values[0] ^= 1u;
                    CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
                    *value = saved.operands[operand];
                    value->register_index = program.temp_count;
                    CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
                    *value = saved.operands[operand];
                }
            }
        }
        for (int mutation = 0; mutation < 13; ++mutation) {
            init_half_gradient_program(&program, instructions, gap != 0);
            switch (mutation) {
                case 0:
                    --program.instruction_alloc;
                    break;
                case 1:
                    program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
                    break;
                case 2:
                    program.shader_model_major = 4;
                    break;
                case 3:
                    program.shader_model_minor = 1;
                    break;
                case 4:
                    instructions[0].operands[0].destination_mask = MASK_XY;
                    break;
                case 5:
                    instructions[0].operands[2].imm_values[0] ^= 1u;
                    break;
                case 6:
                    instructions[0].operands[2].immediate_words[0] ^= 1u;
                    break;
                case 7:
                    set_replicate(&instructions[0].operands[1], 2);
                    break;
                case 8:
                    set_replicate(&instructions[1 + gap].operands[1], 2);
                    break;
                case 9:
                    instructions[2 + gap].operands[0].destination_mask = MASK_Y;
                    break;
                case 10:
                    instructions[3 + gap].opcode = USIL_OP_DERIV_RTY_FINE;
                    break;
                case 11:
                    instructions[4 + gap].operands[1].has_abs = false;
                    break;
                case 12:
                    program.instructions = NULL;
                    break;
            }
            CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
        }
        if (gap) {
            init_half_gradient_program(&program, instructions, true);
            set_replicate(&instructions[1].operands[1], 3);
            CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
            init_half_gradient_program(&program, instructions, true);
            instructions[1].operands[0] = instructions[0].operands[0];
            CHECK(!hlsl_compiler_half_gradient_boundary_matches(&program, 0));
        }
        init_half_gradient_program(&program, instructions, gap != 0);
        uint32_t absolute = 0x81u;
        for (int operand = 1; operand < 3; ++operand) {
            instructions[4 + gap].operands[operand].extended_token_count = 1;
            instructions[4 + gap].operands[operand].extended_tokens = &absolute;
        }
        CHECK(hlsl_compiler_half_gradient_boundary_matches(&program, 0));
        /* Register identities are roles, not fixed physical numbers. */
        static const int registers[3] = {6, 3, 5};
        for (int item = 0; item < program.instruction_count; ++item) {
            for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
                DXBCOperand *value = &instructions[item].operands[operand];
                if (value->type == OPERAND_TYPE_TEMP) {
                    value->register_index = registers[value->register_index];
                    value->index_values[0] = (uint32_t)value->register_index;
                }
            }
        }
        program.temp_count = 7;
        CHECK(hlsl_compiler_half_gradient_boundary_matches(&program, 0));
        HLSLEmitterContext context = {0};
        StringBuilder output;
        sb_init(&output);
        int saved_products[6] = {0};
        bool saved_definitions[6] = {false};
        context.sb = &output;
        context.program = &program;
        context.saved_mul_id = saved_products;
        context.saved_mul_is_definition = saved_definitions;
        for (int mode = HLSL_EMIT_MODE_RECOMPILE; mode <= HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
            ++mode) {
            context.emit_mode = (HLSLEmitMode)mode;
            char line[128] = {0};
            char rhs[128] = {0};
            bool custom = false;
            bool wrap = false;
            emit_arithmetic_op(&context,
                &instructions[0],
                false,
                false,
                0,
                0,
                0,
                0,
                "scale.w",
                "scale.w",
                "0.5f",
                "0.5f",
                "",
                "",
                line,
                sizeof(line),
                rhs,
                sizeof(rhs),
                &custom,
                &wrap);
            CHECK(strcmp(rhs,
                      mode == HLSL_EMIT_MODE_RECOMPILE ? "(half)(scale.w * 0.5f)"
                                                       : "scale.w * 0.5f") == 0);
        }
        sb_free(&output);
    }
    return 0;
}

static int verify_controlled_gradient_boundary(void) {
    DXBCDocument document;
    DXBCDocumentDiagnostic diagnostic;
    DXBCContainer container;
    DXBCStageContract contract;
    DXBCStageContractDiagnostic failure;
    USILProgram program;
    dxbc_document_init(&document);
    dxbc_stage_contract_init(&contract);
    CHECK(dxbc_document_parse(
        &document, COMPILER_GRADIENT_FIXTURE, sizeof(COMPILER_GRADIENT_FIXTURE), &diagnostic));
    CHECK(dxbc_document_decode_semantic(&document, &container));
    CHECK(dxbc_stage_contract_decode(&document, &container, &contract, &failure));
    CHECK(usil_translate_with_stage_contract(&program, &container, &contract));
    CHECK(hlsl_compiler_half_gradient_boundary_matches(&program, 4));
    StringBuilder source;
    sb_init(&source);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    HLSLEmitDiagnostic emission;
    CHECK(hlsl_emit_with_options_diagnostic(
        &program, &source, NULL, NULL, NULL, &options, &emission));
    CHECK(strstr(source.buf, "r0.x = (half)(r0.x * 0.5f);") != NULL);
    CHECK(strstr(source.buf, "ddx_coarse") != NULL);
    CHECK(strstr(source.buf, "ddy_coarse") != NULL);
    sb_free(&source);
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&container);
    dxbc_document_free(&document);
    return 0;
}

static int verify_vector_cubic_order(void) {
    for (int mutation = 0; mutation < 13; ++mutation) {
        USILProgram program;
        USILInstruction instructions[5];
        init_program(&program, instructions, 5, 6);
        program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        program.shader_model_major = 5;
        snprintf(program.shader_type_model, sizeof(program.shader_type_model), "ps_5_0");
        for (int index = 0; index < 5; ++index) {
            init_instruction(&instructions[index],
                index == 1   ? USIL_OP_MAD
                : index == 3 ? USIL_OP_MOV
                             : USIL_OP_MUL,
                index == 1   ? 4
                : index == 3 ? 2
                             : 3);
            for (int operand = 0; operand < instructions[index].operand_count; ++operand) {
                init_register_operand(&instructions[index].operands[operand], OPERAND_TYPE_TEMP, 2);
            }
            instructions[index].operands[0].destination_mask = MASK_XY;
        }
        instructions[0].saturate = true;
        instructions[0].operands[1].type = OPERAND_TYPE_INPUT;
        instructions[0].operands[2].type = OPERAND_TYPE_INPUT;
        instructions[1].operands[0].destination_mask = MASK_Z | MASK_W;
        set_swizzle(&instructions[1].operands[1], 0, 0, 0, 1);
        for (int operand = 2; operand < 4; ++operand) {
            DXBCOperand *literal = &instructions[1].operands[operand];
            memset(literal, 0, sizeof(*literal));
            literal->type = OPERAND_TYPE_IMMEDIATE32;
            literal->imm_value_count = 4;
            literal->immediate_word_count = 4;
            for (int lane = 0; lane < 4; ++lane) {
                literal->imm_values[lane] = operand == 2 ? 0xc0000000u : 0x40400000u;
                literal->immediate_words[lane] = literal->imm_values[lane];
            }
        }
        instructions[3].operands[0].register_index = 4;
        instructions[3].operands[0].index_values[0] = 4;
        instructions[3].operands[0].destination_mask = MASK_X;
        set_replicate(&instructions[3].operands[1], 0);
        instructions[4].operands[0].register_index = 3;
        instructions[4].operands[0].index_values[0] = 3;
        instructions[4].operands[0].destination_mask = MASK_X | MASK_Z;
        set_swizzle(&instructions[4].operands[1], 0, 0, 1, 0);
        set_swizzle(&instructions[4].operands[2], 2, 2, 3, 2);
        if (mutation == 1) {
            instructions[4].saturate = true;
        }
        if (mutation == 2) {
            instructions[4].precise_mask = MASK_X;
        }
        if (mutation == 3) {
            instructions[4].operands[1].has_abs = true;
        }
        if (mutation == 4) {
            instructions[2].opcode = USIL_OP_ADD;
        }
        if (mutation == 5) {
            instructions[1].operands[2].imm_values[3] = 0;
        }
        if (mutation == 6) {
            instructions[1].operands[3].immediate_words[2] = 0;
        }
        if (mutation == 7) {
            set_swizzle(&instructions[2].operands[2], 1, 0, 2, 3);
        }
        if (mutation == 8) {
            set_swizzle(&instructions[1].operands[1], 0, 0, 1, 0);
        }
        if (mutation == 9) {
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        }
        if (mutation == 10) {
            instructions[3].operands[0].register_index = 2;
            instructions[3].operands[0].index_values[0] = 2;
        }
        if (mutation == 11) {
            instructions[3].opcode = USIL_OP_RET;
            instructions[3].operand_count = 0;
        }
        if (mutation == 12) {
            instructions[3].opcode = USIL_OP_SINCOS;
            instructions[3].operand_count = 3;
            instructions[3].operands[1].destination_mask = MASK_X;
            init_register_operand(&instructions[3].operands[2], OPERAND_TYPE_INPUT, 0);
        }
        CHECK(hlsl_compiler_product_reverses_source(&program, 4) == (mutation == 0));
        if (mutation == 0) {
            CHECK(model_swaps_binary(&program, 4, true) == 0);
        }
    }
    return 0;
}

static int verify_shared_cbuffer_product_order(void) {
    for (int mutation = 0; mutation < 18; ++mutation) {
        USILInstruction instructions[4] = {0};
        init_instruction(&instructions[0], USIL_OP_MUL, 3);
        init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 1);
        instructions[0].operands[0].destination_mask = MASK_XYZW;
        init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 0);
        init_cbuffer_operand(&instructions[0].operands[2], 2, 6);
        init_instruction(&instructions[1], USIL_OP_MAD, 4);
        init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 0);
        instructions[1].operands[0].destination_mask = MASK_XYZW;
        instructions[1].operands[1] = instructions[0].operands[1];
        instructions[1].operands[2] = instructions[0].operands[2];
        init_half_vector(&instructions[1].operands[3], true);
        for (int lane = 0; lane < 4; ++lane) {
            instructions[1].operands[3].imm_values[lane] = 0x3f800000u;
            instructions[1].operands[3].immediate_words[lane] = 0x3f800000u;
        }
        init_instruction(&instructions[2], USIL_OP_DIV, 3);
        instructions[2].operands[0] = instructions[1].operands[0];
        instructions[2].operands[1] = instructions[1].operands[3];
        instructions[2].operands[2] = instructions[1].operands[1];
        init_instruction(&instructions[3], USIL_OP_RET, 0);
        USILProgram program;
        init_program(&program, instructions, 4, 2);
        program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        program.shader_model_major = 5;
        if (mutation == 1) {
            instructions[0].saturate = true;
        }
        if (mutation == 2) {
            instructions[1].precise_mask = MASK_X;
        }
        if (mutation == 3) {
            instructions[0].operands[1].has_abs = true;
        }
        if (mutation == 4) {
            instructions[1].operands[2].rel_offset0++;
            instructions[1].operands[2].index_values[1]++;
        }
        if (mutation == 5) {
            instructions[1].operands[3].immediate_words[2] ^= 1u;
        }
        if (mutation == 6) {
            instructions[2].operands[1].imm_values[0] ^= 1u;
        }
        if (mutation == 7) {
            instructions[0].operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 8) {
            instructions[1].operands[1].swizzle[0] = 1;
        }
        if (mutation == 9) {
            instructions[0].operands[0].register_index = 0;
            instructions[0].operands[0].index_values[0] = 0;
        }
        if (mutation == 10) {
            instructions[2].operands[2].register_index = 1;
            instructions[2].operands[2].index_values[0] = 1;
        }
        if (mutation == 11) {
            instructions[1].opcode = USIL_OP_ADD;
            instructions[1].operand_count = 3;
        }
        if (mutation == 12) {
            instructions[0].operands[2].index_values[1]++;
        }
        if (mutation == 13) {
            instructions[0].operands[2].min_precision = 1;
        }
        if (mutation == 14) {
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        }
        if (mutation == 15) {
            program.shader_model_major = 4;
        }
        if (mutation == 16) {
            program.instruction_count = 2;
        }
        if (mutation == 17) {
            instructions[2].operands[2].has_neg = true;
        }
        CHECK(
            hlsl_compiler_shared_cbuffer_product_preserves_source(&program, 0) == (mutation == 0));
        if (mutation == 0) {
            CHECK(model_swaps_binary(&program, 0, false) == 0);
            CHECK(model_swaps_binary(&program, 1, false) == 0);
        }
    }
    return 0;
}

static void init_dot_sum_triplet_program(USILProgram *program,
    USILInstruction instructions[9],
    bool first_in_result,
    bool independent_third) {
    static const int dots[3] = {0, 2, 3};
    static const int adds[3] = {1, 5, 4};
    memset(instructions, 0, 9 * sizeof(*instructions));
    for (int item = 0; item < 3; ++item) {
        USILInstruction *dot = instructions + dots[item];
        USILInstruction *add = instructions + adds[item];
        const int temporary = item == 2 ? (independent_third ? 3 : 1) : (first_in_result ? 2 : 0);
        const int lane =
            (item == 2 && !independent_third) || (item == 0 && first_in_result) ? 0 : 3;
        init_instruction(dot, USIL_OP_DP4, 3);
        init_register_operand(&dot->operands[0], OPERAND_TYPE_TEMP, temporary);
        dot->operands[0].destination_mask = (uint8_t)(16 << lane);
        init_cbuffer_operand(&dot->operands[1], 0, 10 + item);
        set_swizzle(&dot->operands[1], 0, 1, 2, 3);
        init_register_operand(&dot->operands[2], OPERAND_TYPE_TEMP, 1);
        set_swizzle(&dot->operands[2], 0, 1, 2, 3);
        init_instruction(add, USIL_OP_ADD, 3);
        init_register_operand(&add->operands[0], OPERAND_TYPE_TEMP, 2);
        add->operands[0].destination_mask = (uint8_t)(16 << item);
        init_register_operand(&add->operands[1], OPERAND_TYPE_TEMP, temporary);
        set_replicate(&add->operands[1], lane);
        init_cbuffer_operand(&add->operands[2], 0, item);
        set_replicate(&add->operands[2], 3);
    }
    init_instruction(&instructions[6], USIL_OP_RET, 0);
    init_program(program, instructions, 7, independent_third ? 4 : 3);
    program->instruction_alloc = 9;
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program->shader_model_major = 5;
}

static void init_vertex_dot_sum_triplet_program(
    USILProgram *program, USILInstruction instructions[9], int first_lane, int third_lane) {
    init_dot_sum_triplet_program(program, instructions, false, true);
    program->program_type = DXBC_PROGRAM_TYPE_VERTEX;
    static const int dots[3] = {0, 2, 3};
    static const int adds[3] = {1, 5, 4};
    for (int channel = 0; channel < 3; ++channel) {
        const int lane = channel == 2 ? third_lane : first_lane;
        DXBCOperand *destination = &instructions[dots[channel]].operands[0];
        destination->register_index = 0;
        destination->index_values[0] = 0;
        destination->destination_mask = (uint8_t)(16 << lane);
        DXBCOperand *consumer = &instructions[adds[channel]].operands[1];
        consumer->register_index = 0;
        consumer->index_values[0] = 0;
        set_replicate(consumer, lane);
    }
}

static int verify_vertex_dot_sum_triplet_inverse(void) {
    for (int model = 4; model <= 5; ++model) {
        for (int first = 0; first < 4; ++first) {
            for (int third = 0; third < 4; ++third) {
                USILProgram program;
                USILInstruction instructions[9];
                init_vertex_dot_sum_triplet_program(&program, instructions, first, third);
                program.shader_model_major = (uint8_t)model;
                CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0) == (first != third));
            }
        }
    }
    for (int mutation = 0; mutation < 16; ++mutation) {
        USILProgram program;
        USILInstruction instructions[9];
        init_vertex_dot_sum_triplet_program(&program, instructions, 0, 2);
        uint32_t extension = 0x41u;
        switch (mutation) {
            case 1:
                instructions[2].operands[0].destination_mask = MASK_Y;
                break;
            case 2:
                instructions[3].operands[0].register_index = 2;
                break;
            case 3:
                instructions[0].operands[0].register_index = 1;
                break;
            case 4:
                instructions[1].operands[0].register_index = 1;
                break;
            case 5:
                program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
                break;
            case 6:
                instructions[2].geometry_effect = true;
                break;
            case 7:
                instructions[2].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
                break;
            case 8:
                instructions[1].operands[2].extended_token_count = 1;
                instructions[1].operands[2].extended_tokens = &extension;
                break;
            case 9:
            case 10:
                init_instruction(&instructions[6], USIL_OP_MOV, 2);
                init_register_operand(&instructions[6].operands[0], OPERAND_TYPE_OUTPUT, 0);
                instructions[6].operands[0].destination_mask = MASK_X;
                init_register_operand(&instructions[6].operands[1], OPERAND_TYPE_TEMP, 0);
                set_replicate(&instructions[6].operands[1], mutation == 9 ? 0 : 2);
                init_instruction(&instructions[7], USIL_OP_RET, 0);
                program.instruction_count = 8;
                break;
            case 11:
                instructions[5].operands[0].destination_mask = MASK_Z;
                break;
            case 12:
                instructions[0].operands[1].rel_offset0 = INT_MAX;
                break;
            case 13:
                ++instructions[4].operands[2].index_values[0];
                break;
            case 14:
                instructions[3].operands[2].swizzle[2] = 0;
                break;
            case 15:
                instructions[4].operands[1].min_precision = 1;
                break;
        }
        CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0) == (mutation == 0));
    }
    for (int node = 0; node < 6; ++node) {
        USILProgram program;
        USILInstruction instructions[9];
        init_vertex_dot_sum_triplet_program(&program, instructions, 0, 2);
        instructions[node].saturate = true;
        CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
        instructions[node].saturate = false;
        instructions[node].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
        instructions[node].precise_mask = 0;
        for (int operand = 0; operand < 3; ++operand) {
            instructions[node].operands[operand].has_neg = true;
            CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
            instructions[node].operands[operand].has_neg = false;
        }
    }
    for (int collision = 0; collision < 2; ++collision) {
        USILProgram program;
        USILInstruction instructions[9];
        init_vertex_dot_sum_triplet_program(&program, instructions, 0, 2);
        HLSLEmitterContext context = {0};
        bool skipped[9] = {false};
        int claims[9];
        for (int index = 0; index < 9; ++index) {
            claims[index] = -1;
        }
        if (collision) {
            claims[2] = 7;
        }
        HLSLTempLaneFlags zero[4] = {{false}};
        context.program = &program;
        context.skip_instruction = skipped;
        context.cbuffer_layouts_built = true;
        context.semantic_program.claim_owner = claims;
        context.temp_state_count = program.temp_count;
        context.has_int_temp = zero;
        context.has_ftoi_temp = zero;
        context.has_deferred_float = zero;
        context.has_write_redirect = zero;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK((context.compiler_model.dot_sum_triplets[0] != 0) == !collision);
        for (int node = 0; node < 7; ++node) {
            CHECK(skipped[node] == (!collision && node > 0 && node < 6));
        }
        free_d3dcompiler_model(&context);
    }
    return 0;
}

static void init_packed_vertex_dot_sum(
    USILProgram *program, USILInstruction instructions[9], int first, int second, int third) {
    init_dot_sum_triplet_program(program, instructions, true, false);
    program->program_type = DXBC_PROGRAM_TYPE_VERTEX;
    static const int dots[3] = {0, 2, 3};
    static const int adds[3] = {1, 5, 4};
    const int lanes[3] = {first, second, third};
    for (int channel = 0; channel < 3; ++channel) {
        instructions[dots[channel]].operands[0].destination_mask = (uint8_t)(16 << lanes[channel]);
        instructions[adds[channel]].operands[0].destination_mask = (uint8_t)(16 << (channel + 1));
        set_replicate(&instructions[adds[channel]].operands[1], lanes[channel]);
    }
}

/* These integer-valued controls are exactly representable as floats. Execute
 * the original six operations to expose alias hazards independently of the
 * recognizer's conditions; this is finite graph evidence, not a GPU proof. */
static bool packed_vertex_values_equal(const USILProgram *program) {
    float registers[3][4] = {{0}, {2, 3, 5, 7}, {11, 13, 17, 19}};
    float buffers[13][4];
    for (int row = 0; row < 13; ++row) {
        for (int lane = 0; lane < 4; ++lane) {
            buffers[row][lane] = (float)(row * 11 + lane * 3 + 1);
        }
    }
    float expected[3] = {0};
    for (int channel = 0; channel < 3; ++channel) {
        for (int lane = 0; lane < 4; ++lane) {
            expected[channel] += buffers[10 + channel][lane] * registers[1][lane];
        }
        expected[channel] += buffers[channel][3];
    }
    for (int index = 0; index < 6; ++index) {
        const USILInstruction *code = &program->instructions[index];
        float value = 0;
        if (code->opcode == USIL_OP_DP4) {
            for (int lane = 0; lane < 4; ++lane) {
                value += buffers[code->operands[1].rel_offset0][lane] *
                         registers[code->operands[2].register_index][lane];
            }
        } else {
            value = registers[code->operands[1].register_index][code->operands[1].swizzle[0]] +
                    buffers[code->operands[2].rel_offset0][3];
        }
        for (int lane = 0; lane < 4; ++lane) {
            if (code->operands[0].destination_mask & (16 << lane)) {
                registers[code->operands[0].register_index][lane] = value;
            }
        }
    }
    return registers[2][1] == expected[0] && registers[2][2] == expected[1] &&
           registers[2][3] == expected[2];
}

static int verify_packed_vertex_dot_sum(void) {
    for (int model = 4; model <= 5; ++model) {
        for (int first = 0; first < 4; ++first) {
            for (int second = 0; second < 4; ++second) {
                for (int third = 0; third < 4; ++third) {
                    USILProgram program;
                    USILInstruction instructions[9];
                    init_packed_vertex_dot_sum(&program, instructions, first, second, third);
                    program.shader_model_major = (uint8_t)model;
                    const bool equal = packed_vertex_values_equal(&program);
                    CHECK(equal == (second == 0 || second == 2));
                    CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0) == equal);
                    if (!equal) {
                        continue;
                    }
                    for (int reg = 1; reg <= 2; ++reg) {
                        for (int lane = 0; lane < 4; ++lane) {
                            init_instruction(&instructions[6], USIL_OP_MOV, 2);
                            init_register_operand(
                                &instructions[6].operands[0], OPERAND_TYPE_OUTPUT, 0);
                            instructions[6].operands[0].destination_mask = MASK_X;
                            init_register_operand(
                                &instructions[6].operands[1], OPERAND_TYPE_TEMP, reg);
                            set_replicate(&instructions[6].operands[1], lane);
                            init_instruction(&instructions[7], USIL_OP_RET, 0);
                            program.instruction_count = 8;
                            const bool removed =
                                reg == 1 ? lane == third : lane == 0 && (first == 0 || second == 0);
                            CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0) == !removed);
                        }
                    }
                }
            }
        }
    }
    for (unsigned mutation = 0; mutation < 15; ++mutation) {
        USILProgram program;
        USILInstruction instructions[9];
        init_packed_vertex_dot_sum(&program, instructions, 0, 0, 0);
        switch (mutation) {
            case 1:
                program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
                break;
            case 2:
                instructions[2].operands[1].rel_offset0 += 1;
                break;
            case 3:
                instructions[4].operands[2].swizzle[0] = 2;
                break;
            case 4:
                instructions[5].operands[0].destination_mask = MASK_W;
                break;
            case 5:
                instructions[3].operands[0].register_index = 2;
                break;
            case 6:
                instructions[2].operands[0].index_values[0] ^= 1;
                break;
            case 7:
                instructions[3].operands[2].min_precision = 1;
                break;
            case 8:
                instructions[1].has_resource_dimension = true;
                break;
            case 9:
                instructions[2].has_resource_return_types = true;
                break;
            case 10:
                instructions[3].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
                break;
            case 11:
                instructions[4].sync_flags = 1;
                break;
            case 12:
                instructions[0].operands[1].extended_token_count = 1;
                break;
            case 13:
                instructions[5].operands[2].has_abs = true;
                break;
            case 14:
                instructions[3].operands[1].index_representations[1] = 2;
                break;
        }
        CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0) == (mutation == 0));
    }
    for (int collision = 0; collision < 4; ++collision) {
        USILProgram program;
        USILInstruction instructions[9];
        init_packed_vertex_dot_sum(&program, instructions, 0, 0, 0);
        HLSLEmitterContext context = {0};
        bool skipped[9] = {0};
        HLSLTempLaneFlags zero[3] = {0};
        HLSLTempLaneFlags floats[3] = {0};
        int claims[9];
        for (int index = 0; index < 9; ++index) {
            claims[index] = -1;
        }
        if (collision == 1) {
            claims[3] = 7;
        }
        if (collision >= 2) {
            floats[2][collision == 2 ? 0 : 1] = true;
        }
        context.program = &program;
        context.skip_instruction = skipped;
        context.cbuffer_layouts_built = true;
        context.temp_state_count = program.temp_count;
        context.semantic_program.claim_owner = claims;
        context.has_int_temp = zero;
        context.has_ftoi_temp = floats;
        context.has_deferred_float = zero;
        context.has_write_redirect = zero;
        context.use_uint_temps = true;
        CHECK(analyze_d3dcompiler_model(&context));
        const bool accepted = collision == 0 || collision == 2;
        CHECK((context.compiler_model.dot_sum_triplets[0] != 0) == accepted);
        for (int index = 0; index < 7; ++index) {
            CHECK(skipped[index] == (accepted && index > 0 && index < 6));
        }
        free_d3dcompiler_model(&context);
    }
    return 0;
}

static int verify_dot_sum_triplet_inverse(bool first_in_result, bool independent_third) {
    for (int mutation = 0; mutation < 17; ++mutation) {
        USILProgram program;
        USILInstruction instructions[9];
        init_dot_sum_triplet_program(&program, instructions, first_in_result, independent_third);
        if (mutation == 1) {
            instructions[2].operands[1].rel_offset0++;
            instructions[2].operands[1].index_values[1]++;
        }
        if (mutation == 2) {
            instructions[3].operands[2].swizzle[0] = 1;
        }
        if (mutation == 3) {
            instructions[5].operands[0].destination_mask = MASK_Z;
        }
        if (mutation == 4) {
            instructions[4].operands[1].register_index = 0;
        }
        if (mutation == 5) {
            instructions[5].operands[2].swizzle[0] = 2;
        }
        if (mutation == 6) {
            instructions[1].operands[0].register_index = 1;
        }
        if (mutation == 7) {
            instructions[0].operands[1].index_values[1]++;
        }
        if (mutation == 8) {
            instructions[4].operands[2].index_values[0]++;
        }
        if (mutation == 9) {
            instructions[0].operands[1].rel_offset0 = INT_MAX;
        }
        if (mutation == 10) {
            instructions[1].operands[2].rel_offset0 = INT_MAX;
        }
        if (mutation == 11) {
            program.instruction_count = 5;
        }
        if (mutation == 12) {
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        }
        if (mutation == 13) {
            program.shader_model_major = 3;
        }
        if (mutation == 14) {
            program.shader_model_minor = 1;
        }
        if (mutation == 15 || mutation == 16) {
            init_instruction(&instructions[6], USIL_OP_MOV, 2);
            init_register_operand(&instructions[6].operands[0], OPERAND_TYPE_OUTPUT, 0);
            instructions[6].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[6].operands[1],
                OPERAND_TYPE_TEMP,
                mutation == 15 ? (first_in_result ? 2 : 0) : (independent_third ? 3 : 1));
            set_replicate(
                &instructions[6].operands[1], mutation == 15 || independent_third ? 3 : 0);
            init_instruction(&instructions[7], USIL_OP_RET, 0);
            program.instruction_count = 8;
        }
        CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0) == (mutation == 0));
    }
    if (independent_third) {
        for (int collision = 0; collision < 2; ++collision) {
            USILProgram program;
            USILInstruction instructions[9];
            init_dot_sum_triplet_program(&program, instructions, first_in_result, true);
            const int alias = collision == 0 ? instructions[0].operands[0].register_index : 2;
            instructions[3].operands[0].register_index = alias;
            instructions[3].operands[0].index_values[0] = (uint32_t)alias;
            instructions[4].operands[1].register_index = alias;
            instructions[4].operands[1].index_values[0] = (uint32_t)alias;
            CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
        }
    }
    for (int item = 0; item < 6; ++item) {
        USILProgram program;
        USILInstruction instructions[9];
        init_dot_sum_triplet_program(&program, instructions, first_in_result, independent_third);
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
        instructions[item].precise_mask = 0;
        for (int operand = 0; operand < 3; ++operand) {
            instructions[item].operands[operand].min_precision = 1;
            CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
            instructions[item].operands[operand].min_precision = 0;
            instructions[item].operands[operand].has_neg = true;
            CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
            instructions[item].operands[operand].has_neg = false;
            DXBCOperand *value = &instructions[item].operands[operand];
            if (value->type == OPERAND_TYPE_TEMP) {
                const DXBCOperand saved = *value;
                uint32_t extension = 0x40u;
                for (int mutation = 0; mutation < 8; ++mutation) {
                    switch (mutation) {
                        case 0:
                            value->register_index_dim = 2;
                            break;
                        case 1:
                            value->index_has_immediate[0] = false;
                            break;
                        case 2:
                            value->index_value_exceeds_int[0] = true;
                            break;
                        case 3:
                            value->index_representations[0] = 1;
                            break;
                        case 4:
                            value->index_values[0] ^= 1u;
                            break;
                        case 5:
                            value->extended_token_count = 1;
                            value->extended_tokens = &extension;
                            break;
                        case 6:
                            value->extended_tokens = &extension;
                            break;
                        case 7:
                            value->has_abs = true;
                            break;
                    }
                    CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
                    *value = saved;
                }
            }
        }
    }
    for (int raw = 0; raw < 2; ++raw) {
        for (int collision = 0; collision < 3; ++collision) {
            USILProgram program;
            USILInstruction instructions[9];
            init_dot_sum_triplet_program(
                &program, instructions, first_in_result, independent_third);
            HLSLEmitterContext context = {0};
            bool skipped[9] = {false};
            LoopOptimizationInfo loops[9] = {0};
            int semantic_claims[9];
            HLSLTempLaneFlags zero[4] = {{false}};
            HLSLTempLaneFlags floats[4] = {{false}};
            if (collision == 2) {
                floats[2][0] = true;
            }
            for (int item = 0; item < 9; ++item) {
                semantic_claims[item] = -1;
            }
            if (collision == 1) {
                semantic_claims[4] = 0;
            }
            context.program = &program;
            context.skip_instruction = skipped;
            context.loop_info = loops;
            context.cbuffer_layouts_built = true;
            context.semantic_program.claim_owner = semantic_claims;
            context.temp_state_count = program.temp_count;
            context.has_int_temp = zero;
            context.has_ftoi_temp = floats;
            context.has_deferred_float = zero;
            context.has_write_redirect = zero;
            context.use_uint_temps = raw != 0;
            CHECK(analyze_d3dcompiler_model(&context));
            const bool accepted = collision == 0 || (collision == 2 && raw == 0);
            CHECK((context.compiler_model.dot_sum_triplets[0] != 0) == accepted);
            for (int item = 0; item < 7; ++item) {
                CHECK(skipped[item] == (accepted && item > 0 && item < 6));
            }
            free_d3dcompiler_model(&context);
            CHECK(context.compiler_model.dot_sum_triplets == NULL);
        }
    }
    /* Minimal analysis clients may not have a backing-storage plan yet. */
    {
        USILProgram program;
        USILInstruction instructions[9];
        init_dot_sum_triplet_program(&program, instructions, first_in_result, independent_third);
        HLSLEmitterContext context = {0};
        bool skipped[9] = {false};
        context.program = &program;
        context.skip_instruction = skipped;
        context.cbuffer_layouts_built = true;
        context.temp_state_count = program.temp_count;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK(!context.compiler_model.dot_sum_triplets[0]);
        free_d3dcompiler_model(&context);
    }
    USILProgram program;
    USILInstruction instructions[9];
    init_dot_sum_triplet_program(&program, instructions, first_in_result, independent_third);
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0));
    CHECK(!hlsl_compiler_dot_sum_triplet_matches(NULL, 0));
    CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, -1));
    CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, INT_MAX));
    program.instruction_alloc = 5;
    CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
    program.instruction_alloc = 9;
    program.temp_count = independent_third ? 3 : 2;
    CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 0));
    program.temp_count = independent_third ? 4 : 3;
    /* Only the two removed scratch lanes require a dead tail. The new form
     * keeps every input lane available after the grouped expression. */
    for (int reg = 0; reg < program.temp_count; ++reg) {
        init_instruction(&instructions[6], USIL_OP_MOV, 2);
        init_register_operand(&instructions[6].operands[0], OPERAND_TYPE_OUTPUT, 0);
        instructions[6].operands[0].destination_mask = MASK_X;
        init_register_operand(&instructions[6].operands[1], OPERAND_TYPE_TEMP, reg);
        set_replicate(&instructions[6].operands[1], reg == 1 && !independent_third ? 1 : 0);
        init_instruction(&instructions[7], USIL_OP_RET, 0);
        program.instruction_count = 8;
        CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0));
    }
    init_dot_sum_triplet_program(&program, instructions, first_in_result, independent_third);
    static const int registers[4] = {3, 6, 4, 5};
    for (int item = 0; item < 6; ++item) {
        for (int operand = 0; operand < 3; ++operand) {
            DXBCOperand *value = &instructions[item].operands[operand];
            if (value->type == OPERAND_TYPE_TEMP) {
                value->register_index = registers[value->register_index];
                value->index_values[0] = (uint32_t)value->register_index;
            } else if (value->type == OPERAND_TYPE_CONSTANT_BUFFER) {
                value->register_index = 2;
                value->index_values[0] = 2;
                value->rel_offset0 += value->rel_offset0 >= 10 ? 13 : 7;
                value->index_values[1] = (uint32_t)value->rel_offset0;
            }
        }
    }
    program.temp_count = 7;
    CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 0));
    USILInstruction shifted[10];
    init_instruction(&shifted[0], USIL_OP_NOP, 0);
    memcpy(shifted + 1, instructions, sizeof(instructions));
    program.instructions = shifted;
    program.instruction_count = 8;
    program.instruction_alloc = 10;
    CHECK(hlsl_compiler_dot_sum_triplet_matches(&program, 1));
    program.instructions = NULL;
    CHECK(!hlsl_compiler_dot_sum_triplet_matches(&program, 1));
    return 0;
}

static void init_half_color_program(
    USILProgram *program, USILInstruction instructions[4], int layout) {
    const bool packed = layout == 0;
    const int color = 0;
    const int strength = layout == 3 ? color : 1;
    const int product = 2;
    const int result = layout == 2 ? strength : color;
    const int mask = packed ? MASK_Y | MASK_Z | MASK_W : MASK_XYZ;
    memset(instructions, 0, 4 * sizeof(*instructions));
    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, product);
    instructions[0].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, strength);
    set_replicate(&instructions[0].operands[1], layout);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, color);
    set_swizzle(&instructions[0].operands[2],
        packed ? 1 : 0,
        packed ? 2 : 1,
        packed ? 3 : 2,
        packed ? 1 : 0);
    init_instruction(&instructions[1], USIL_OP_MUL, 3);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, color);
    instructions[1].operands[0].destination_mask = (uint8_t)mask;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, color);
    set_swizzle(&instructions[1].operands[1], packed ? 1 : 0, 1, 2, packed ? 3 : 0);
    DXBCOperand *half = &instructions[1].operands[2];
    half->type = OPERAND_TYPE_IMMEDIATE32;
    half->imm_value_count = 4;
    half->immediate_word_count = 4;
    for (int lane = 0; lane < 4; ++lane) {
        half->imm_values[lane] = mask & (16 << lane) ? 0x3f000000u : 0u;
        half->immediate_words[lane] = half->imm_values[lane];
    }
    init_instruction(&instructions[2], USIL_OP_MAD, 4);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, result);
    instructions[2].operands[0].destination_mask = (uint8_t)mask;
    instructions[2].operands[1] = instructions[1].operands[1];
    instructions[2].operands[2] = instructions[0].operands[1];
    init_register_operand(&instructions[2].operands[3], OPERAND_TYPE_TEMP, product);
    instructions[2].operands[3].has_neg = true;
    set_swizzle(&instructions[2].operands[3], 0, packed ? 0 : 1, packed ? 1 : 2, packed ? 2 : 0);
    init_instruction(&instructions[3], USIL_OP_RET, 0);
    init_program(program, instructions, 4, 3);
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program->shader_model_major = 5;
}

static int verify_half_color_boundary(void) {
    for (int layout = 0; layout < 4; ++layout) {
        USILProgram program;
        USILInstruction instructions[4];
        init_half_color_program(&program, instructions, layout);
        CHECK(hlsl_compiler_half_color_boundary_matches(&program, 1));
        CHECK(!hlsl_compiler_half_color_boundary_matches(NULL, 1));
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, -1));
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 0));
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, INT_MAX));
        for (int item = 0; item < 3; ++item) {
            USILInstruction saved_instruction = instructions[item];
            instructions[item].opcode = USIL_OP_ADD;
            CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
            instructions[item] = saved_instruction;
            ++instructions[item].operand_count;
            CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
            instructions[item] = saved_instruction;
            instructions[item].saturate = true;
            CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
            instructions[item] = saved_instruction;
            instructions[item].precise_mask = MASK_X;
            CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
            instructions[item] = saved_instruction;
            instructions[item].operands[0].destination_mask ^= MASK_Y;
            CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
            instructions[item] = saved_instruction;
            for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
                DXBCOperand *value = &instructions[item].operands[operand];
                if (value->type == OPERAND_TYPE_IMMEDIATE32) {
                    continue;
                }
                const DXBCOperand saved = *value;
                uint32_t extension = 0x141u;
                for (int mutation = 0; mutation < 15; ++mutation) {
                    switch (mutation) {
                        case 0:
                            value->type = OPERAND_TYPE_INPUT;
                            break;
                        case 1:
                            value->min_precision = 1;
                            break;
                        case 2:
                            value->has_neg = !value->has_neg;
                            break;
                        case 3:
                            value->has_abs = true;
                            break;
                        case 4:
                            value->register_index_dim = 2;
                            break;
                        case 5:
                            value->index_has_immediate[0] = false;
                            break;
                        case 6:
                            value->index_value_exceeds_int[0] = true;
                            break;
                        case 7:
                            value->index_representations[0] = 1;
                            break;
                        case 8:
                            value->index_values[0] ^= 1u;
                            break;
                        case 9:
                            value->register_index = program.temp_count;
                            break;
                        case 10:
                            value->register_index = -1;
                            break;
                        case 11:
                            value->rel_op0 = value;
                            break;
                        case 12:
                            value->extended_token_count = 1;
                            break;
                        case 13:
                            value->extended_tokens = &extension;
                            break;
                        case 14:
                            value->extended_tokens = &extension;
                            value->extended_token_count = 1;
                            break;
                    }
                    CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
                    *value = saved;
                }
                if (operand != 0) {
                    const bool scalar = (item == 0 && operand == 1) || (item == 2 && operand == 2);
                    for (int lane = 0; lane < (scalar ? 1 : 4); ++lane) {
                        value->swizzle[lane] ^= 1u;
                        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
                        *value = saved;
                    }
                }
            }
        }
        DXBCOperand *literal = &instructions[1].operands[2];
        const DXBCOperand saved_literal = *literal;
        for (int lane = 0; lane < 4; ++lane) {
            literal->imm_values[lane] ^= 1u;
            CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
            *literal = saved_literal;
            literal->immediate_words[lane] ^= 1u;
            CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
            *literal = saved_literal;
        }
        literal->imm_value_count = 3;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        *literal = saved_literal;
        literal->immediate_word_count = 3;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        *literal = saved_literal;
        literal->min_precision = 1;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        *literal = saved_literal;
        uint32_t negate = 0x41u;
        instructions[2].operands[3].extended_token_count = 1;
        instructions[2].operands[3].extended_tokens = &negate;
        CHECK(hlsl_compiler_half_color_boundary_matches(&program, 1));
        negate = 0x141u;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        init_half_color_program(&program, instructions, layout);
        USILInstruction shifted[5];
        init_instruction(&shifted[0], USIL_OP_NOP, 0);
        memcpy(shifted + 1, instructions, sizeof(instructions));
        program.instructions = shifted;
        program.instruction_count = 5;
        program.instruction_alloc = 5;
        CHECK(hlsl_compiler_half_color_boundary_matches(&program, 2));
        program.instruction_alloc = 4;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 2));
        init_half_color_program(&program, instructions, layout);
        program.instruction_count = 2;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        program.instruction_count = 4;
        program.instructions = NULL;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        init_half_color_program(&program, instructions, layout);
        program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
        program.shader_model_major = 4;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        program.shader_model_major = 5;
        program.shader_model_minor = 1;
        CHECK(!hlsl_compiler_half_color_boundary_matches(&program, 1));
        init_half_color_program(&program, instructions, layout);
        for (int item = 0; item < 3; ++item) {
            for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
                DXBCOperand *value = &instructions[item].operands[operand];
                if (value->type == OPERAND_TYPE_TEMP) {
                    static const int remapped[3] = {5, 2, 6};
                    value->register_index = remapped[value->register_index];
                    value->index_values[0] = (uint32_t)value->register_index;
                }
            }
        }
        program.temp_count = 7;
        CHECK(hlsl_compiler_half_color_boundary_matches(&program, 1));
        HLSLEmitterContext context = {0};
        StringBuilder output;
        sb_init(&output);
        int saved_products[4] = {0};
        bool saved_definitions[4] = {0};
        context.sb = &output;
        context.program = &program;
        context.saved_mul_id = saved_products;
        context.saved_mul_is_definition = saved_definitions;
        context.current_instruction_index = 1;
        for (int mode = HLSL_EMIT_MODE_RECOMPILE; mode <= HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
            ++mode) {
            context.emit_mode = (HLSLEmitMode)mode;
            char line[128] = {0};
            char rhs[128] = {0};
            bool custom = false;
            bool wrap = false;
            emit_arithmetic_op(&context,
                &instructions[1],
                false,
                false,
                0,
                0,
                0,
                0,
                "color.xyz",
                "color.xyz",
                "float3(0.5f, 0.5f, 0.5f)",
                "",
                "",
                "",
                line,
                sizeof(line),
                rhs,
                sizeof(rhs),
                &custom,
                &wrap);
            CHECK(strcmp(rhs,
                      mode == HLSL_EMIT_MODE_RECOMPILE
                          ? "(half3)(color.xyz * float3(0.5f, 0.5f, 0.5f))"
                          : "color.xyz * float3(0.5f, 0.5f, 0.5f)") == 0);
            CHECK(output.len == 0 && !custom);
        }
        sb_free(&output);
    }
    return 0;
}

static void init_blend_difference_program(USILProgram *program, USILInstruction instructions[4]) {
    memset(instructions, 0, 4 * sizeof(*instructions));
    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[0].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[0].operands[1], 1, 2, 3, 1);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[0].operands[2], 0, 1, 2, 0);
    init_instruction(&instructions[1], USIL_OP_MAD, 4);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[1].operands[0].destination_mask = MASK_Y | MASK_Z | MASK_W;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[1].operands[1], 1, 1, 2, 3);
    instructions[1].operands[1].has_neg = true;
    for (int operand = 2; operand < 4; ++operand) {
        init_register_operand(&instructions[1].operands[operand], OPERAND_TYPE_TEMP, 1);
        set_swizzle(&instructions[1].operands[operand], 0, 0, 1, 2);
    }
    init_instruction(&instructions[2], USIL_OP_MAD, 4);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[2].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 0);
    set_replicate(&instructions[2].operands[1], 0);
    init_register_operand(&instructions[2].operands[2], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[2].operands[2], 1, 2, 3, 1);
    init_register_operand(&instructions[2].operands[3], OPERAND_TYPE_TEMP, 2);
    set_swizzle(&instructions[2].operands[3], 0, 1, 2, 0);
    init_instruction(&instructions[3], USIL_OP_RET, 0);
    init_program(program, instructions, 4, 3);
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program->shader_model_major = 5;
}

static int verify_blend_difference_inverse(void) {
    USILProgram program;
    USILInstruction instructions[4];
    init_blend_difference_program(&program, instructions);
    CHECK(hlsl_compiler_blend_difference_preserves_product(&program, 1));
    CHECK(!hlsl_compiler_blend_difference_preserves_product(NULL, 1));
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, -1));
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 0));
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, INT_MAX));
    for (int item = 0; item < 3; ++item) {
        const USILOpcode opcode = instructions[item].opcode;
        instructions[item].opcode = USIL_OP_ADD;
        CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
        instructions[item].opcode = opcode;
        ++instructions[item].operand_count;
        CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
        --instructions[item].operand_count;
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
        instructions[item].saturate = false;
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
        instructions[item].precise_mask = 0;
        instructions[item].operands[0].destination_mask ^= MASK_Y;
        CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
        instructions[item].operands[0].destination_mask ^= MASK_Y;
        for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
            DXBCOperand *value = &instructions[item].operands[operand];
            const DXBCOperand saved = *value;
            uint32_t extensions[2] = {0x42u, 0x41u};
            for (int mutation = 0; mutation < 15; ++mutation) {
                switch (mutation) {
                    case 0:
                        value->type = OPERAND_TYPE_INPUT;
                        break;
                    case 1:
                        value->min_precision = 1;
                        break;
                    case 2:
                        value->has_neg = !value->has_neg;
                        break;
                    case 3:
                        value->has_abs = true;
                        break;
                    case 4:
                        value->register_index = program.temp_count;
                        break;
                    case 5:
                        value->register_index_dim = 2;
                        break;
                    case 6:
                        value->index_has_immediate[0] = false;
                        break;
                    case 7:
                        value->index_values[0] ^= 1u;
                        break;
                    case 8:
                        value->index_representations[0] = 1;
                        break;
                    case 9:
                        value->index_value_exceeds_int[0] = true;
                        break;
                    case 10:
                        value->rel_op0 = &instructions[3].operands[0];
                        break;
                    case 11:
                        value->rel_op1 = &instructions[3].operands[0];
                        break;
                    case 12:
                        value->rel_op2 = &instructions[3].operands[0];
                        break;
                    case 13:
                        value->extended_token_count = 1;
                        value->extended_tokens = extensions;
                        break;
                    case 14:
                        value->extended_token_count = 2;
                        value->extended_tokens = extensions;
                        break;
                }
                CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
                *value = saved;
            }
            if (operand > 0) {
                const int lanes = value->swizzle_mode == 2 ? 1 : 4;
                for (int lane = 0; lane < lanes; ++lane) {
                    value->swizzle[lane] ^= 1u;
                    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
                    *value = saved;
                }
            }
        }
    }
    uint32_t negate_token = 0x41u;
    instructions[1].operands[1].extended_token_count = 1;
    instructions[1].operands[1].extended_tokens = &negate_token;
    CHECK(hlsl_compiler_blend_difference_preserves_product(&program, 1));
    negate_token = 0x141u;
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
    for (int collision = 0; collision < 3; ++collision) {
        init_blend_difference_program(&program, instructions);
        for (int item = 0; item < 3; ++item) {
            for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
                DXBCOperand *value = &instructions[item].operands[operand];
                const int from = collision == 1 ? 0 : 2;
                const int to = collision == 0 ? 0 : 1;
                if (value->register_index == from) {
                    value->register_index = to;
                    value->index_values[0] = (uint32_t)to;
                }
            }
        }
        CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
    }
    init_blend_difference_program(&program, instructions);
    USILInstruction shifted[5];
    init_instruction(&shifted[0], USIL_OP_NOP, 0);
    memcpy(shifted + 1, instructions, sizeof(instructions));
    program.instructions = shifted;
    program.instruction_count = 5;
    program.instruction_alloc = 5;
    CHECK(hlsl_compiler_blend_difference_preserves_product(&program, 2));
    program.instructions = NULL;
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 2));
    init_blend_difference_program(&program, instructions);
    program.instruction_count = 2;
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
    program.instruction_count = 4;
    program.instruction_alloc = 3;
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
    program.instruction_alloc = 4;
    program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
    program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_blend_difference_preserves_product(&program, 1));
    program.shader_model_major = 3;
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
    program.shader_model_major = 5;
    program.shader_model_minor = 1;
    CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
    init_blend_difference_program(&program, instructions);
    for (int item = 0; item < 3; ++item) {
        for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
            DXBCOperand *value = &instructions[item].operands[operand];
            static const int registers[3] = {5, 2, 6};
            value->register_index = registers[value->register_index];
            value->index_values[0] = (uint32_t)value->register_index;
        }
    }
    program.temp_count = 7;
    CHECK(hlsl_compiler_blend_difference_preserves_product(&program, 1));
    HLSLEmitterContext context = {0};
    StringBuilder output;
    sb_init(&output);
    int saved_products[4] = {0};
    context.sb = &output;
    context.program = &program;
    context.saved_mul_id = saved_products;
    context.current_instruction_index = 1;
    for (int mode = HLSL_EMIT_MODE_RECOMPILE; mode <= HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE; ++mode) {
        context.emit_mode = (HLSLEmitMode)mode;
        char line[128] = {0};
        char rhs[128] = {0};
        bool custom = false;
        bool wrap = false;
        emit_arithmetic_op(&context,
            &instructions[1],
            false,
            false,
            0,
            0,
            0,
            0,
            "value.yzw",
            "-value.yzw",
            "scale.xyz",
            "scale.xyz",
            "",
            "",
            line,
            sizeof(line),
            rhs,
            sizeof(rhs),
            &custom,
            &wrap);
        CHECK(strcmp(rhs,
                  mode == HLSL_EMIT_MODE_RECOMPILE ? "mad(-value.yzw, scale.xyz, scale.xyz)"
                                                   : "scale.xyz - value.yzw * scale.xyz") == 0);
    }
    sb_free(&output);
    return 0;
}

static void init_literal_vector_output_program(
    USILProgram *program, USILInstruction instructions[5]) {
    memset(instructions, 0, 5 * sizeof(*instructions));
    init_instruction(&instructions[0], USIL_OP_MUL, 3);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 2);
    instructions[0].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_TEMP, 3);
    set_replicate(&instructions[0].operands[1], 0);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[0].operands[2], 0, 1, 2, 0);
    init_instruction(&instructions[1], USIL_OP_MAD, 4);
    instructions[1].saturate = true;
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[1].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[1].operands[1], OPERAND_TYPE_TEMP, 2);
    set_swizzle(&instructions[1].operands[1], 0, 1, 2, 0);
    init_half_vector(&instructions[1].operands[2], false);
    init_register_operand(&instructions[1].operands[3], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[1].operands[3], 0, 1, 2, 0);
    init_instruction(&instructions[2], USIL_OP_MAD, 4);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_OUTPUT, 0);
    instructions[2].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[2].operands[1], OPERAND_TYPE_TEMP, 0);
    set_swizzle(&instructions[2].operands[1], 0, 1, 2, 0);
    init_half_vector(&instructions[2].operands[2], true);
    init_register_operand(&instructions[2].operands[3], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[2].operands[3], 0, 1, 2, 0);
    init_instruction(&instructions[3], USIL_OP_MOV, 2);
    init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_OUTPUT, 0);
    instructions[3].operands[0].destination_mask = MASK_W;
    init_half_scalar(&instructions[3].operands[1]);
    instructions[3].operands[1].imm_values[0] = 0x3f800000u;
    instructions[3].operands[1].immediate_words[0] = 0x3f800000u;
    init_instruction(&instructions[4], USIL_OP_RET, 0);
    init_program(program, instructions, 5, 4);
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program->shader_model_major = 5;
}

static void init_conditional_return_prefix(USILInstruction instructions[6], int input) {
    for (int index = 0; index < 2; ++index) {
        init_instruction(&instructions[index], USIL_OP_IF, 1);
        instructions[index].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
        init_register_operand(&instructions[index].operands[0], OPERAND_TYPE_INPUT, input);
        set_replicate(&instructions[index].operands[0], index);
    }
    init_instruction(&instructions[2], USIL_OP_MOV, 2);
    init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_OUTPUT, 0);
    instructions[2].operands[0].destination_mask = MASK_XYZW;
    init_half_vector(&instructions[2].operands[1], true);
    memset(
        instructions[2].operands[1].imm_values, 0, sizeof(instructions[2].operands[1].imm_values));
    memset(instructions[2].operands[1].immediate_words,
        0,
        sizeof(instructions[2].operands[1].immediate_words));
    init_instruction(&instructions[3], USIL_OP_RET, 0);
    init_instruction(&instructions[4], USIL_OP_ENDIF, 0);
    init_instruction(&instructions[5], USIL_OP_ENDIF, 0);
}

static int verify_controlled_sampled_color_output(
    const unsigned char *bytes, size_t size, const char *expected) {
    DXBCDocument document;
    DXBCDocumentDiagnostic diagnostic;
    DXBCContainer container;
    DXBCStageContract contract;
    DXBCStageContractDiagnostic failure;
    USILProgram program;
    dxbc_document_init(&document);
    dxbc_stage_contract_init(&contract);
    CHECK(dxbc_document_parse(&document, bytes, size, &diagnostic));
    CHECK(dxbc_document_decode_semantic(&document, &container));
    CHECK(dxbc_stage_contract_decode(&document, &container, &contract, &failure));
    CHECK(usil_translate_with_stage_contract(&program, &container, &contract));
    CHECK(hlsl_compiler_sampled_color_output_matches(&program));
    StringBuilder source;
    sb_init(&source);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    HLSLEmitDiagnostic emission;
    CHECK(hlsl_emit_with_options_diagnostic(
        &program, &source, NULL, NULL, NULL, &options, &emission));
    CHECK(strstr(source.buf, expected) != NULL);
    CHECK(strstr(source.buf, "o0.w =") == NULL);
    sb_free(&source);
    const int prefix_count = 6;
    const int count = program.instruction_count + prefix_count;
    USILInstruction *prefixed = calloc((size_t)count, sizeof(*prefixed));
    CHECK(prefixed != NULL);
    init_conditional_return_prefix(prefixed, 1);
    memcpy(prefixed + prefix_count,
        program.instructions,
        (size_t)program.instruction_count * sizeof(*prefixed));
    free(program.instructions);
    program.instructions = prefixed;
    program.instruction_count = program.instruction_alloc = count;
    CHECK(hlsl_compiler_sampled_color_output_matches(&program));
    sb_init(&source);
    const bool emitted =
        hlsl_emit_with_options_diagnostic(&program, &source, NULL, NULL, NULL, &options, &emission);
    if (!emitted) {
        fprintf(stderr,
            "Prefixed emission: %s / %s at %d\n",
            hlsl_emit_phase_name(emission.phase),
            hlsl_emit_reason_name(emission.reason),
            emission.instruction_index);
    }
    CHECK(emitted);
    CHECK(strstr(source.buf, expected) != NULL);
    CHECK(strstr(source.buf, "[branch] if") != NULL);
    CHECK(strstr(source.buf, "o0.w =") == NULL);
    sb_free(&source);
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&container);
    dxbc_document_free(&document);
    return 0;
}

static void init_sampled_color_output_program(
    USILProgram *program, USILInstruction instructions[4], DXBCSignatureElement *output) {
    USILInstruction seed[5];
    init_literal_vector_output_program(program, seed);
    instructions[1] = seed[2];
    instructions[2] = seed[3];
    instructions[3] = seed[4];
    instructions[1].operands[3] = instructions[1].operands[1];
    instructions[1].operands[2].imm_values[3] = 0;
    instructions[1].operands[2].immediate_words[3] = 0;
    init_instruction(&instructions[0], USIL_OP_SAMPLE, 4);
    init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 0);
    instructions[0].operands[0].destination_mask = MASK_XYZ;
    init_register_operand(&instructions[0].operands[1], OPERAND_TYPE_INPUT, 0);
    init_register_operand(&instructions[0].operands[2], OPERAND_TYPE_RESOURCE, 0);
    init_register_operand(&instructions[0].operands[3], OPERAND_TYPE_SAMPLER, 0);
    memset(output, 0, sizeof(*output));
    output->component_type = 3;
    output->mask = 15;
    program->outputs = output;
    program->output_count = 1;
    program->instructions = instructions;
    program->instruction_count = program->instruction_alloc = 4;
    snprintf(program->shader_type_model, sizeof(program->shader_type_model), "ps_5_0");
}

static int verify_sampled_color_output_inverse(void) {
    for (int mutation = 0; mutation < 23; ++mutation) {
        USILProgram program;
        USILInstruction instructions[4];
        DXBCSignatureElement output;
        init_sampled_color_output_program(&program, instructions, &output);
        switch (mutation) {
            case 1:
                program.instruction_count = 3;
                break;
            case 2:
                program.instruction_alloc = 3;
                break;
            case 3:
                program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
                break;
            case 4:
                program.shader_model_major = 6;
                break;
            case 5:
                instructions[0].opcode = USIL_OP_SAMPLE_L;
                break;
            case 6:
                instructions[0].precise_mask = 1;
                break;
            case 7:
                instructions[1].saturate = true;
                break;
            case 8:
                instructions[1].operands[0].destination_mask = MASK_XY;
                break;
            case 9:
                instructions[1].operands[3].register_index = 1;
                break;
            case 10:
                instructions[1].operands[3].swizzle[1] = 0;
                break;
            case 11:
                instructions[2].operands[1].imm_values[0] = 0x80000000u;
                break;
            case 12:
                instructions[2].operands[0].register_index = 1;
                break;
            case 13:
                instructions[3].opcode = USIL_OP_DISCARD;
                break;
            case 14:
                output.mask = 7;
                break;
            case 15:
                output.component_type = 1;
                break;
            case 16:
                output.stream_index = 1;
                break;
            case 17:
                program.output_count = 2;
                break;
            case 18:
                instructions[1].operands[1].index_representations[0] = 2;
                break;
            case 19:
                instructions[1].operands[2].immediate_words[0] ^= 1;
                break;
            case 20:
                instructions[1].operands[2].immediate_words[0] = 0x7fc00000u;
                instructions[1].operands[2].imm_values[0] = 0x7fc00000u;
                break;
            case 21:
                instructions[1].operands[2].imm_values[3] = 1;
                break;
            case 22:
                instructions[0].opcode = USIL_OP_MUL;
                break;
            default:
                break;
        }
        CHECK(hlsl_compiler_sampled_color_output_matches(&program) == (mutation == 0));
    }
    CHECK(!hlsl_compiler_sampled_color_output_matches(NULL));
    USILProgram program;
    USILInstruction instructions[4];
    DXBCSignatureElement output;
    init_sampled_color_output_program(&program, instructions, &output);
    const HLSLEmitMode modes[] = {
        HLSL_EMIT_MODE_RECOMPILE, HLSL_EMIT_MODE_READABLE, HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE};
    for (size_t mode_index = 0; mode_index < sizeof(modes) / sizeof(*modes); ++mode_index) {
        const HLSLEmitMode mode = modes[mode_index];
        bool skipped[4] = {0};
        StringBuilder source;
        sb_init(&source);
        HLSLEmitterContext ctx = {0};
        ctx.program = &program;
        ctx.sb = &source;
        ctx.skip_instruction = skipped;
        ctx.emit_mode = mode;
        CHECK(analyze_d3dcompiler_model(&ctx));
        CHECK(ctx.compiler_model.sampled_color_output == (mode == HLSL_EMIT_MODE_RECOMPILE));
        CHECK(skipped[2] == (mode == HLSL_EMIT_MODE_RECOMPILE));
        if (mode == HLSL_EMIT_MODE_RECOMPILE) {
            CHECK(ctx.compiler_model.claim_owner[1] >= 0);
            CHECK(ctx.compiler_model.claim_owner[1] == ctx.compiler_model.claim_owner[2]);
        } else {
            CHECK(!emit_compiler_sampled_color_output(&ctx, 1));
        }
        CHECK(!emit_compiler_sampled_color_output(&ctx, 0));
        free_d3dcompiler_model(&ctx);
        CHECK(!ctx.compiler_model.sampled_color_output);
        sb_free(&source);
    }
    return 0;
}

static void init_sampled_color_scales_program(
    USILProgram *program, USILInstruction instructions[5], DXBCSignatureElement *output) {
    USILInstruction seed[4];
    init_sampled_color_output_program(program, seed, output);
    instructions[0] = seed[0];
    instructions[2] = seed[1];
    instructions[3] = seed[2];
    instructions[4] = seed[3];
    init_instruction(&instructions[1], USIL_OP_MUL, 3);
    init_register_operand(&instructions[1].operands[0], OPERAND_TYPE_TEMP, 1);
    instructions[1].operands[0].destination_mask = MASK_XYZ;
    instructions[1].operands[1] = instructions[2].operands[1];
    instructions[1].operands[2] = instructions[2].operands[2];
    init_register_operand(&instructions[2].operands[3], OPERAND_TYPE_TEMP, 1);
    set_swizzle(&instructions[2].operands[3], 0, 1, 2, 0);
    program->instructions = instructions;
    program->instruction_count = program->instruction_alloc = 5;
}

static int verify_sampled_color_scales_inverse(void) {
    for (int mutation = 0; mutation < 12; ++mutation) {
        USILProgram program;
        DXBCSignatureElement output;
        USILInstruction instructions[5] = {0};
        init_sampled_color_scales_program(&program, instructions, &output);
        switch (mutation) {
            case 1:
                instructions[1].opcode = USIL_OP_ADD;
                break;
            case 2:
                instructions[1].saturate = true;
                break;
            case 3:
                instructions[1].operands[0].destination_mask = MASK_X;
                break;
            case 4:
                instructions[2].operands[3].register_index = 0;
                break;
            case 5:
                instructions[1].operands[1].swizzle[1] = 0;
                break;
            case 6:
                instructions[2].operands[1].register_index = 1;
                break;
            case 7:
                instructions[1].operands[2].immediate_words[0] ^= 1;
                break;
            case 8:
                instructions[1].operands[0].min_precision = 1;
                break;
            case 9:
                program.instruction_alloc = 4;
                break;
            case 10:
                instructions[1].operands[2].imm_values[3] = 1;
                break;
            case 11:
                instructions[1].operands[2].imm_values[0] = 0x7f800000u;
                instructions[1].operands[2].immediate_words[0] = 0x7f800000u;
                break;
            default:
                break;
        }
        CHECK(hlsl_compiler_sampled_color_output_matches(&program) == (mutation == 0));
        if (mutation == 0) {
            bool skipped[5] = {false};
            HLSLEmitterContext ctx = {0};
            ctx.program = &program;
            ctx.skip_instruction = skipped;
            ctx.emit_mode = HLSL_EMIT_MODE_RECOMPILE;
            CHECK(analyze_d3dcompiler_model(&ctx));
            CHECK(ctx.compiler_model.sampled_color_output);
            CHECK(!skipped[1] && !skipped[2] && skipped[3] && !skipped[4]);
            CHECK(ctx.compiler_model.claim_owner[1] == -1);
            CHECK(ctx.compiler_model.claim_owner[2] >= 0);
            CHECK(ctx.compiler_model.claim_owner[2] == ctx.compiler_model.claim_owner[3]);
            free_d3dcompiler_model(&ctx);
        }
    }
    return 0;
}

static int verify_prefixed_sampled_color_output(void) {
    enum { PREFIX_COUNT = 6, MAX_INSTRUCTIONS = PREFIX_COUNT + 5 };
    for (int residual = 0; residual < 2; ++residual) {
        for (int mutation = 0; mutation < 9; ++mutation) {
            USILProgram program;
            DXBCSignatureElement output;
            USILInstruction tail[5] = {0};
            if (residual) {
                init_sampled_color_scales_program(&program, tail, &output);
            } else {
                init_sampled_color_output_program(&program, tail, &output);
            }
            const int tail_count = program.instruction_count;
            USILInstruction instructions[MAX_INSTRUCTIONS] = {0};
            memcpy(instructions + PREFIX_COUNT, tail, (size_t)tail_count * sizeof(*tail));
            init_conditional_return_prefix(instructions, 0);
            program.instructions = instructions;
            program.instruction_count = PREFIX_COUNT + tail_count;
            program.instruction_alloc = MAX_INSTRUCTIONS;
            const int color = program.instruction_count - 3;
            switch (mutation) {
                case 1:
                    instructions[color + 1].operands[1].immediate_words[0] ^= 1;
                    break;
                case 2:
                    instructions[PREFIX_COUNT].precise_mask = 1;
                    break;
                case 3:
                    instructions[color].operands[2].immediate_words[1] ^= 1;
                    break;
                case 4:
                    output.stream_index = 1;
                    break;
                case 5:
                    --program.instruction_count;
                    break;
                case 6:
                    program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
                    break;
                case 7:
                    program.instruction_alloc = program.instruction_count - 1;
                    break;
                default:
                    break;
            }
            CHECK(hlsl_compiler_sampled_color_output_matches(&program) ==
                  (mutation == 0 || mutation == 8));
            if (mutation != 0 && mutation != 8) {
                continue;
            }
            bool skipped[MAX_INSTRUCTIONS] = {false};
            StringBuilder source;
            sb_init(&source);
            HLSLEmitterContext ctx = {0};
            ctx.program = &program;
            ctx.sb = &source;
            ctx.skip_instruction = skipped;
            ctx.emit_mode = HLSL_EMIT_MODE_RECOMPILE;
            ctx.use_uint_temps = mutation == 8;
            CHECK(analyze_d3dcompiler_model(&ctx));
            CHECK(ctx.compiler_model.sampled_color_output == (mutation == 0));
            for (int index = 0; index < program.instruction_count; ++index) {
                CHECK(skipped[index] == (mutation == 0 && index == color + 1));
                CHECK((ctx.compiler_model.claim_owner[index] >= 0) ==
                      (mutation == 0 && (index == color || index == color + 1)));
            }
            CHECK(!emit_compiler_sampled_color_output(&ctx, 0));
            CHECK(sb_ok(&source));
            free_d3dcompiler_model(&ctx);
            sb_free(&source);
        }
    }
    return 0;
}

static int verify_literal_vector_output_inverse(void) {
    for (int mutation = 0; mutation < 14; ++mutation) {
        USILProgram program;
        USILInstruction instructions[5];
        init_literal_vector_output_program(&program, instructions);
        if (mutation == 1) {
            instructions[1].saturate = false;
        }
        if (mutation == 2) {
            instructions[0].operands[1].swizzle[0] = 1;
        }
        if (mutation == 3) {
            instructions[1].operands[3].register_index = 0;
        }
        if (mutation == 4) {
            instructions[2].operands[3].register_index = 0;
        }
        if (mutation == 5) {
            instructions[2].operands[0].destination_mask = MASK_XY;
        }
        if (mutation == 6) {
            instructions[3].operands[0].register_index = 1;
        }
        if (mutation == 7) {
            instructions[2].operands[2].immediate_words[0] ^= 1u;
        }
        if (mutation == 8) {
            instructions[1].operands[2].imm_value_count = 1;
        }
        if (mutation == 9) {
            instructions[3].operands[1].imm_values[0] ^= 1u;
        }
        if (mutation == 10) {
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        }
        if (mutation == 11) {
            program.shader_model_major = 3;
        }
        if (mutation == 12) {
            program.shader_model_minor = 1;
        }
        if (mutation == 13) {
            program.instruction_count = 3;
        }
        CHECK(hlsl_compiler_literal_vector_output_matches(&program, 2) == (mutation == 0));
    }
    for (int item = 0; item < 4; ++item) {
        USILProgram program;
        USILInstruction instructions[5];
        init_literal_vector_output_program(&program, instructions);
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
        instructions[item].precise_mask = 0;
        if (item != 1) {
            instructions[item].saturate = true;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            instructions[item].saturate = false;
        }
        for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
            instructions[item].operands[operand].min_precision = 1;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            instructions[item].operands[operand].min_precision = 0;
            instructions[item].operands[operand].has_neg = true;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            instructions[item].operands[operand].has_neg = false;
        }
    }
    USILProgram program;
    USILInstruction instructions[5];
    init_literal_vector_output_program(&program, instructions);
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_literal_vector_output_matches(&program, 2));
    CHECK(!hlsl_compiler_literal_vector_output_matches(NULL, 2));
    CHECK(!hlsl_compiler_literal_vector_output_matches(&program, -1));
    CHECK(!hlsl_compiler_literal_vector_output_matches(&program, INT_MAX));
    HLSLEmitterContext context = {0};
    context.program = &program;
    context.cbuffer_layouts_built = true;
    CHECK(analyze_d3dcompiler_model(&context));
    CHECK(context.compiler_model.preserve_vector_output[2]);
    CHECK(context.compiler_model.replacement_count == 0);
    free_d3dcompiler_model(&context);
    return 0;
}

static void init_inplace_literal_output_program(
    USILProgram *program, USILInstruction instructions[5]) {
    init_literal_vector_output_program(program, instructions);
    instructions[1].saturate = false;
    instructions[0].operands[1].register_index = 2;
    instructions[0].operands[1].index_values[0] = 2;
    instructions[1].operands[0].register_index = 2;
    instructions[1].operands[0].index_values[0] = 2;
    instructions[2].operands[3].register_index = 2;
    instructions[2].operands[3].index_values[0] = 2;
}

static int verify_inplace_literal_vector_output(void) {
    USILProgram program;
    USILInstruction instructions[5];
    init_inplace_literal_output_program(&program, instructions);
    CHECK(hlsl_compiler_literal_vector_output_matches(&program, 2));
    for (int item = 0; item < 5; ++item) {
        const USILInstruction saved = instructions[item];
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
        instructions[item] = saved;
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
        instructions[item] = saved;
        instructions[item].opcode = USIL_OP_NOP;
        CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
        instructions[item] = saved;
        for (int operand = 0; operand < saved.operand_count; ++operand) {
            DXBCOperand *value = &instructions[item].operands[operand];
            value->min_precision = 1;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            *value = saved.operands[operand];
            uint32_t extension = 0;
            value->extended_token_count = 1;
            value->extended_tokens = &extension;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            *value = saved.operands[operand];
            value->has_abs = true;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            *value = saved.operands[operand];
            value->rel_op0 = &instructions[0].operands[0];
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            *value = saved.operands[operand];
            if (value->type != OPERAND_TYPE_IMMEDIATE32) {
                value->index_values[0] ^= 1u;
                CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
                *value = saved.operands[operand];
            }
        }
    }
    for (int mutation = 0; mutation < 11; ++mutation) {
        init_inplace_literal_output_program(&program, instructions);
        switch (mutation) {
            case 0:
                program.instruction_alloc = 4;
                break;
            case 1:
                program.instruction_count = 4;
                break;
            case 2:
                program.temp_count = 2;
                break;
            case 3:
                program.shader_model_major = 4;
                break;
            case 4:
                instructions[0].operands[1].register_index = 3;
                break;
            case 5:
                instructions[1].operands[3].register_index = 2;
                break;
            case 6:
                instructions[2].operands[1].register_index = 1;
                break;
            case 7:
                instructions[2].operands[3].register_index = 1;
                break;
            case 8:
                instructions[3].operands[0].destination_mask = MASK_Z;
                break;
            case 9:
                instructions[2].operands[2].immediate_words[0] ^= 1u;
                break;
            case 10:
                instructions[3].operands[1].immediate_words[0] ^= 1u;
                break;
        }
        CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
    }
    init_inplace_literal_output_program(&program, instructions);
    for (int mode = HLSL_EMIT_MODE_RECOMPILE; mode <= HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE; ++mode) {
        HLSLEmitterContext context = {0};
        context.program = &program;
        context.emit_mode = (HLSLEmitMode)mode;
        context.cbuffer_layouts_built = true;
        CHECK(analyze_d3dcompiler_model(&context));
        CHECK((context.compiler_model.preserve_vector_output[2] != 0) ==
              (mode == HLSL_EMIT_MODE_RECOMPILE));
        CHECK(context.compiler_model.replacement_count == 0);
        free_d3dcompiler_model(&context);
    }
    static const int registers[4] = {3, 6, 4, 5};
    for (int item = 0; item < 4; ++item) {
        for (int operand = 0; operand < instructions[item].operand_count; ++operand) {
            DXBCOperand *value = &instructions[item].operands[operand];
            if (value->type == OPERAND_TYPE_TEMP) {
                value->register_index = registers[value->register_index];
                value->index_values[0] = (uint32_t)value->register_index;
            }
        }
    }
    program.temp_count = 7;
    CHECK(hlsl_compiler_literal_vector_output_matches(&program, 2));
    return 0;
}

static int verify_shifted_literal_vector_output(void) {
    USILProgram program;
    USILInstruction instructions[5];
    init_literal_vector_output_program(&program, instructions);
    instructions[1].saturate = false;
    instructions[0].operands[1].register_index = 1;
    instructions[0].operands[1].index_values[0] = 1;
    set_swizzle(&instructions[0].operands[2], 1, 2, 3, 1);
    set_swizzle(&instructions[1].operands[3], 1, 2, 3, 1);
    CHECK(hlsl_compiler_literal_vector_output_matches(&program, 2));
    for (int item = 0; item < 5; ++item) {
        const USILInstruction saved = instructions[item];
        instructions[item].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
        instructions[item] = saved;
        instructions[item].saturate = true;
        CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
        instructions[item] = saved;
        instructions[item].opcode = USIL_OP_NOP;
        CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
        instructions[item] = saved;
    }
    for (int item = 0; item < 2; ++item) {
        DXBCOperand *base = &instructions[item].operands[item ? 3 : 2];
        const DXBCOperand saved = *base;
        for (int lane = 0; lane < 3; ++lane) {
            base->swizzle[lane] = 0;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            *base = saved;
        }
    }
    return 0;
}

static int verify_clamped_literal_vector_output(void) {
    USILProgram program;
    USILInstruction instructions[5];
    init_literal_vector_output_program(&program, instructions);
    instructions[1].opcode = USIL_OP_MAX;
    instructions[1].operand_count = 3;
    instructions[1].saturate = false;
    instructions[1].operands[1] = instructions[1].operands[3];
    init_half_vector(&instructions[1].operands[2], false);
    memset(
        instructions[1].operands[2].imm_values, 0, sizeof(instructions[1].operands[2].imm_values));
    memset(instructions[1].operands[2].immediate_words,
        0,
        sizeof(instructions[1].operands[2].immediate_words));
    for (int model = 4; model <= 5; ++model) {
        program.shader_model_major = (uint8_t)model;
        CHECK(hlsl_compiler_literal_vector_output_matches(&program, 2));
        for (int item = 1; item < 5; ++item) {
            const USILInstruction saved = instructions[item];
            instructions[item].precise_mask = MASK_X;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            instructions[item] = saved;
            instructions[item].saturate = true;
            CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
            instructions[item] = saved;
            for (int operand = 0; operand < saved.operand_count; ++operand) {
                instructions[item].operands[operand].min_precision = 1;
                CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
                instructions[item].operands[operand] = saved.operands[operand];
            }
        }
    }
    instructions[1].operands[2].immediate_words[0] = 1;
    CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
    instructions[1].operands[2].immediate_words[0] = 0;
    instructions[2].operands[3].swizzle[1] = 2;
    CHECK(!hlsl_compiler_literal_vector_output_matches(&program, 2));
    return 0;
}

static int verify_unpacked_blend_difference(void) {
    USILProgram program;
    USILInstruction instructions[4];
    init_blend_difference_program(&program, instructions);
    program.temp_count = 4;
    set_swizzle(&instructions[0].operands[1], 0, 1, 2, 0);
    instructions[1].operands[0].destination_mask = MASK_XYZ;
    for (int operand = 1; operand < 4; ++operand) {
        set_swizzle(&instructions[1].operands[operand], 0, 1, 2, 0);
    }
    instructions[2].operands[1].register_index = 3;
    instructions[2].operands[1].index_values[0] = 3;
    set_replicate(&instructions[2].operands[1], 2);
    set_swizzle(&instructions[2].operands[2], 0, 1, 2, 0);
    for (int model = 4; model <= 5; ++model) {
        program.shader_model_major = (uint8_t)model;
        CHECK(hlsl_compiler_blend_difference_preserves_product(&program, 1));
        for (int item = 0; item < 3; ++item) {
            const USILInstruction saved = instructions[item];
            instructions[item].precise_mask = MASK_X;
            CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
            instructions[item] = saved;
            instructions[item].saturate = true;
            CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
            instructions[item] = saved;
            for (int operand = 0; operand < saved.operand_count; ++operand) {
                instructions[item].operands[operand].min_precision = 1;
                CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
                instructions[item].operands[operand] = saved.operands[operand];
            }
        }
    }
    for (int collision = 0; collision < 3; ++collision) {
        instructions[2].operands[1].register_index = collision;
        instructions[2].operands[1].index_values[0] = (unsigned)collision;
        CHECK(!hlsl_compiler_blend_difference_preserves_product(&program, 1));
    }
    return 0;
}

static int verify_lobe_response_inverse(void) {
    DXBCContainer container;
    USILProgram program;
    DXBCDocument document;
    DXBCStageContract contract;
    DXBCDocumentDiagnostic document_diagnostic;
    DXBCStageContractDiagnostic contract_diagnostic;
    dxbc_document_init(&document);
    dxbc_stage_contract_init(&contract);
    CHECK(dxbc_document_parse(
        &document, COMPILER_LOBE_FIXTURE, sizeof(COMPILER_LOBE_FIXTURE), &document_diagnostic));
    CHECK(dxbc_document_decode_semantic(&document, &container));
    CHECK(dxbc_stage_contract_decode(&document, &container, &contract, &contract_diagnostic));
    CHECK(usil_translate_with_stage_contract(&program, &container, &contract));
    CHECK(hlsl_compiler_lobe_response_matches(&program, 0));
    CHECK(!hlsl_compiler_lobe_response_matches(NULL, 0));
    CHECK(!hlsl_compiler_lobe_response_matches(&program, -1));
    CHECK(!hlsl_compiler_lobe_response_matches(&program, INT_MAX));
    CHECK(!hlsl_compiler_lobe_response_matches(&program, 1));
    for (int index = 0; index < 84; ++index) {
        const USILInstruction saved = program.instructions[index];
        program.instructions[index].opcode = USIL_OP_NOP;
        CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
        program.instructions[index] = saved;
        program.instructions[index].saturate = !saved.saturate;
        CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
        program.instructions[index] = saved;
        program.instructions[index].precise_mask = MASK_X;
        CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
        program.instructions[index] = saved;
        program.instructions[index].operand_count--;
        CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
        program.instructions[index] = saved;
        program.instructions[index].operands[0].destination_mask ^= MASK_X;
        CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
        program.instructions[index] = saved;
        for (int operand = 0; operand < saved.operand_count; ++operand) {
            DXBCOperand *value = &program.instructions[index].operands[operand];
            value->min_precision = 1;
            CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
            *value = saved.operands[operand];
            value->has_neg = !value->has_neg;
            CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
            *value = saved.operands[operand];
            value->has_abs = true;
            CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
            *value = saved.operands[operand];
            uint32_t extension = 0;
            value->extended_token_count = 1;
            value->extended_tokens = &extension;
            CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
            *value = saved.operands[operand];
            if (value->type == OPERAND_TYPE_IMMEDIATE32) {
                value->immediate_words[0] ^= 1u;
                value->imm_values[0] ^= 1u;
                CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
            } else {
                value->index_values[0] ^= 1u;
                CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
            }
            *value = saved.operands[operand];
        }
    }
    const USILProgram saved_program = program;
    program.instruction_count = INT_MAX;
    CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
    program = saved_program;
    program.instruction_count = 83;
    CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
    program = saved_program;
    program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
    CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
    program = saved_program;
    program.shader_model_major = 3;
    CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
    program = saved_program;
    program.shader_model_minor = 1;
    CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
    program = saved_program;
    program.shader_model_major = 4;
    CHECK(hlsl_compiler_lobe_response_matches(&program, 0));
    program = saved_program;
    program.cbuffer_count = 0;
    CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
    program = saved_program;
    const int old_size = program.cbuffers[0].size;
    program.cbuffers[0].size = 5;
    CHECK(!hlsl_compiler_lobe_response_matches(&program, 0));
    program.cbuffers[0].size = old_size;
    for (int live = 0; live < 7; ++live) {
        static const int registers[7] = {0, 2, 3, 4, 0, 1, 3};
        static const int lanes[7] = {3, 0, 3, 0, 0, 3, 1};
        const USILInstruction saved = program.instructions[84];
        init_instruction(&program.instructions[84], USIL_OP_MOV, 2);
        init_register_operand(&program.instructions[84].operands[0], OPERAND_TYPE_OUTPUT, 0);
        program.instructions[84].operands[0].destination_mask = MASK_X;
        init_register_operand(
            &program.instructions[84].operands[1], OPERAND_TYPE_TEMP, registers[live]);
        set_replicate(&program.instructions[84].operands[1], lanes[live]);
        CHECK(hlsl_compiler_lobe_response_matches(&program, 0) == (live >= 4));
        program.instructions[84] = saved;
    }
    for (int raw = 0; raw < 2; ++raw) {
        for (int conflict = 0; conflict < 8; ++conflict) {
            HLSLEmitterContext context = {0};
            const size_t count = (size_t)program.instruction_count;
            bool *skipped = calloc(count, sizeof(*skipped));
            int *semantic_claims = malloc(count * sizeof(*semantic_claims));
            LoopOptimizationInfo *loops = calloc(count, sizeof(*loops));
            CHECK(skipped && semantic_claims && loops);
            HLSLTempLaneFlags zero[5] = {{false}};
            HLSLTempLaneFlags typed[5] = {{false}};
            if (conflict == 4) {
                typed[0][0] = true;
            }
            for (size_t item = 0; item < count; ++item) {
                semantic_claims[item] = -1;
            }
            if (conflict == 1 || conflict == 2) {
                semantic_claims[conflict == 1 ? 34 : 5] = 0;
            }
            context.program = &program;
            context.skip_instruction = skipped;
            context.loop_info = conflict == 5 ? NULL : loops;
            context.cbuffer_layouts_built = true;
            context.semantic_program.claim_owner = semantic_claims;
            context.temp_state_count = 5;
            context.has_int_temp = zero;
            context.has_ftoi_temp = typed;
            context.has_deferred_float = zero;
            context.has_write_redirect = zero;
            context.use_uint_temps = raw != 0;
            context.emit_mode = conflict == 6 ? HLSL_EMIT_MODE_READABLE
                                              : (conflict == 7 ? HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE
                                                               : HLSL_EMIT_MODE_RECOMPILE);
            context.sampler_names[0] = "controlled_sampler";
            context.readable_screen_pos_helper = conflict == 3 ? "dxbc_lobe_energy" : NULL;
            CHECK(analyze_d3dcompiler_model(&context));
            if (context.compiler_model.lobe_starts[21] != (conflict == 0 ? 1 : 0)) {
                fprintf(stderr,
                    "lobe registration raw=%d conflict=%d plan=%d match=%d\n",
                    raw,
                    conflict,
                    context.compiler_model.lobe_starts[21],
                    hlsl_compiler_lobe_response_matches(&program, 0));
            }
            CHECK(context.compiler_model.lobe_starts[21] == (conflict == 0 ? 1 : 0));
            for (int item = 0; item < 84; ++item) {
                const bool common = (item >= 5 && item <= 9) || (item >= 14 && item <= 20);
                CHECK(skipped[item] == (conflict == 0 && !common && item != 21));
                CHECK((context.compiler_model.claim_owner[item] >= 0) == (conflict == 0));
            }
            free_d3dcompiler_model(&context);
            CHECK(!context.compiler_model.lobe_starts);
            free(skipped);
            free(semantic_claims);
            free(loops);
        }
    }
    /* Rebase both coefficient families and permute every temporary. The
     * pattern must depend on roles and reaching values, not physical IDs. */
    USILProgram renamed = program;
    const size_t renamed_count = (size_t)program.instruction_count + 1;
    USILInstruction *renamed_instructions = calloc(renamed_count, sizeof(*renamed_instructions));
    CHECK(renamed_instructions);
    memcpy(renamed_instructions + 1,
        program.instructions,
        (size_t)program.instruction_count * sizeof(*renamed_instructions));
    init_instruction(&renamed_instructions[0], USIL_OP_NOP, 0);
    static const int permutation[5] = {7, 9, 11, 6, 8};
    for (size_t index = 1; index < renamed_count; ++index) {
        USILInstruction *instruction = &renamed_instructions[index];
        for (int item = 0; item < instruction->operand_count; ++item) {
            DXBCOperand *operand = &instruction->operands[item];
            if (operand->type == OPERAND_TYPE_TEMP) {
                CHECK(operand->register_index >= 0 && operand->register_index < 5);
                operand->register_index = permutation[operand->register_index];
                operand->index_values[0] = (uint32_t)operand->register_index;
            } else if (operand->type == OPERAND_TYPE_CONSTANT_BUFFER) {
                operand->register_index = 5;
                operand->index_values[0] = 5;
                operand->rel_offset0 += operand->rel_offset0 < 3 ? 17 : 37;
                operand->index_values[1] = (uint32_t)operand->rel_offset0;
            }
        }
    }
    USILConstantBuffer rebased_buffer = program.cbuffers[0];
    rebased_buffer.reg_idx = 5;
    rebased_buffer.size = 64;
    renamed.cbuffers = &rebased_buffer;
    renamed.cbuffer_count = 1;
    renamed.cbuffer_alloc = 1;
    renamed.instructions = renamed_instructions;
    renamed.instruction_count = (int)renamed_count;
    renamed.instruction_alloc = (int)renamed_count;
    renamed.temp_count = 13;
    CHECK(hlsl_compiler_lobe_response_matches(&renamed, 1));
    rebased_buffer.size = 42;
    CHECK(!hlsl_compiler_lobe_response_matches(&renamed, 1));
    free(renamed_instructions);
    /* The controlled HLSL was independently compiled, rather than assembled
     * from the recognizer's descriptor table. Exercise full emission as well. */
    StringBuilder emitted;
    sb_init(&emitted);
    CHECK(hlsl_emit(&program, &emitted, NULL, NULL, NULL));
    CHECK(strstr(emitted.buf, "dxbc_lobe_energy") != NULL);
    CHECK(strstr(emitted.buf, "pow(dxbc_lobe_angle, dxbc_lobe_exponent)") != NULL);
    sb_free(&emitted);
    usil_free(&program);
    dxbc_free(&container);
    dxbc_stage_contract_free(&contract);
    dxbc_document_free(&document);
    return 0;
}

static int verify_tent_registration(USILProgram *program, int conflict, bool raw, bool expected) {
    const size_t count = (size_t)program->instruction_count;
    bool *skipped = calloc(count, sizeof(*skipped));
    int *claims = malloc(count * sizeof(*claims));
    LoopOptimizationInfo *loops = calloc(count, sizeof(*loops));
    CHECK(skipped && claims && loops);
    for (size_t index = 0; index < count; ++index) {
        claims[index] = -1;
    }
    HLSLTempLaneFlags zero[6] = {{false}};
    HLSLTempLaneFlags typed[6] = {{false}};
    HLSLTempLaneNames redirects[6] = {{{0}}};
    HLSLTempLaneStorage storage[6] = {{0}};
    bool decomposed[6] = {false};
    HLSLEmitterContext ctx = {0};
    ctx.program = program;
    ctx.skip_instruction = skipped;
    ctx.loop_info = conflict == 7 ? NULL : loops;
    ctx.semantic_program.claim_owner = claims;
    ctx.cbuffer_layouts_built = true;
    ctx.temp_state_count = conflict == 9 ? 5 : 6;
    ctx.has_int_temp = conflict == 12 ? NULL : zero;
    ctx.has_ftoi_temp = conflict == 8 ? typed : zero;
    ctx.has_write_redirect = conflict == 10 ? typed : zero;
    ctx.has_deferred_float = zero;
    ctx.write_redirects = redirects;
    ctx.write_redirect_storage = storage;
    ctx.has_decomposition = decomposed;
    ctx.use_uint_temps = raw;
    ctx.emit_mode = conflict == 4   ? HLSL_EMIT_MODE_READABLE
                    : conflict == 5 ? HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE
                                    : HLSL_EMIT_MODE_RECOMPILE;
    ctx.sampler_names[0] = "s0";
    if (conflict == 1)
        claims[10] = 0;
    if (conflict == 2)
        ctx.readable_screen_pos_helper = "dxbc_tent_filter";
    if (conflict == 3)
        ctx.readable_screen_pos_helper = "dxbc_tent_weights";
    if (conflict == 8 || conflict == 10)
        typed[0][1] = true;
    if (conflict == 10)
        storage[0][1] = 255u;
    if (conflict == 11)
        decomposed[1] = true;
    if (conflict != 6)
        CHECK(build_control_flow_graph(&ctx));
    CHECK(analyze_d3dcompiler_model(&ctx));
    CHECK((ctx.compiler_model.tent_starts[4] != 0) == expected);
    for (size_t index = 0; index < count; ++index) {
        CHECK(skipped[index] == (expected && index > 4 && index < 43));
        CHECK(
            (ctx.compiler_model.claim_owner[index] >= 0) == (expected && index >= 4 && index < 43));
    }
    free_d3dcompiler_model(&ctx);
    CHECK(!ctx.compiler_model.tent_starts);
    free_control_flow_graph(&ctx);
    free(skipped);
    free(claims);
    free(loops);
    return 0;
}

static int verify_tent_filter_inverse(void) {
    DXBCDocument document;
    DXBCContainer container;
    DXBCStageContract contract;
    USILProgram program;
    DXBCDocumentDiagnostic diagnostic = {0};
    DXBCStageContractDiagnostic failure = {0};
    dxbc_document_init(&document);
    dxbc_stage_contract_init(&contract);
    CHECK(dxbc_document_parse(
        &document, COMPILER_TENT_FIXTURE, sizeof(COMPILER_TENT_FIXTURE), &diagnostic));
    CHECK(dxbc_document_decode_semantic(&document, &container));
    CHECK(dxbc_stage_contract_decode(&document, &container, &contract, &failure));
    CHECK(usil_translate_with_stage_contract(&program, &container, &contract));
    CHECK(hlsl_compiler_tent_filter_matches(&program, 4));
    CHECK(!hlsl_compiler_tent_filter_matches(NULL, 4));
    CHECK(!hlsl_compiler_tent_filter_matches(&program, -1));
    CHECK(!hlsl_compiler_tent_filter_matches(&program, INT_MAX));
    CHECK(!hlsl_compiler_tent_filter_matches(&program, 5));
    for (int index = 4; index < 43; ++index) {
        const USILInstruction saved_instruction = program.instructions[index];
        for (int mutation = 0; mutation < 7; ++mutation) {
            USILInstruction *instruction = &program.instructions[index];
            if (mutation == 0)
                instruction->opcode = USIL_OP_NOP;
            if (mutation == 1)
                --instruction->operand_count;
            if (mutation == 2)
                instruction->precise_mask = MASK_X;
            if (mutation == 3)
                instruction->saturate = true;
            if (mutation == 4)
                instruction->operands[0].destination_mask ^= MASK_X;
            if (mutation == 5)
                instruction->has_texel_offset = true;
            if (mutation == 6)
                instruction->sync_flags = 1u;
            CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
            *instruction = saved_instruction;
        }
        for (int operand = 0; operand < saved_instruction.operand_count; ++operand) {
            DXBCOperand *value = &program.instructions[index].operands[operand];
            const DXBCOperand saved = *value;
            uint32_t extension = 0x141u;
            for (int mutation = 0; mutation < 9; ++mutation) {
                if (mutation == 0)
                    value->has_neg = !value->has_neg;
                if (mutation == 1)
                    value->has_abs = true;
                if (mutation == 2)
                    value->min_precision = 1;
                if (mutation == 3)
                    value->type = OPERAND_TYPE_INPUT;
                if (mutation == 4)
                    value->extended_tokens = &extension;
                if (mutation == 5) {
                    value->extended_tokens = &extension;
                    value->extended_token_count = 1;
                }
                if (mutation == 6)
                    value->rel_op0 = value;
                if (mutation == 7)
                    value->rel_op1 = value;
                if (mutation == 8)
                    value->rel_op2 = value;
                CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
                *value = saved;
            }
            if (value->type == OPERAND_TYPE_IMMEDIATE32) {
                for (int lane = 0; lane < 4; ++lane) {
                    value->imm_values[lane] ^= 1u;
                    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
                    *value = saved;
                    value->immediate_words[lane] ^= 1u;
                    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
                    *value = saved;
                }
            } else {
                for (int mutation = 0; mutation < 5; ++mutation) {
                    if (mutation == 0)
                        value->register_index_dim = 3;
                    if (mutation == 1)
                        value->index_has_immediate[0] = false;
                    if (mutation == 2)
                        value->index_value_exceeds_int[0] = true;
                    if (mutation == 3)
                        value->index_representations[0] = 1;
                    if (mutation == 4)
                        value->index_values[0] ^= 1u;
                    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
                    *value = saved;
                }
            }
            if (operand > 0 && value->type != OPERAND_TYPE_IMMEDIATE32) {
                const bool scalar = value->swizzle_mode == 2;
                for (int lane = 0; lane < (scalar ? 1 : 4); ++lane) {
                    value->swizzle[lane] ^= 1u;
                    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
                    *value = saved;
                }
            }
        }
    }
    const USILProgram saved_program = program;
    for (int mutation = 0; mutation < 13; ++mutation) {
        if (mutation == 0)
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        if (mutation == 1)
            program.shader_model_major = 4;
        if (mutation == 2)
            program.shader_model_minor = 1;
        if (mutation == 3)
            program.has_stage_contract = false;
        if (mutation == 4)
            program.has_parsed_signature_authority = false;
        if (mutation == 5)
            program.global_flags |= 2u;
        if (mutation == 6)
            program.instruction_alloc = 42;
        if (mutation == 7)
            program.instruction_count = 42;
        if (mutation == 8)
            program.temp_count = 5;
        if (mutation == 9)
            program.texture_alloc = 0;
        if (mutation == 10)
            program.sampler_alloc = 0;
        if (mutation == 11)
            program.cbuffer_alloc = 0;
        if (mutation == 12)
            program.indexable_temp_count = 1;
        CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
        program = saved_program;
    }
    USILConstantBuffer duplicate_buffers[2] = {program.cbuffers[0], program.cbuffers[0]};
    USILTexture duplicate_textures[2] = {program.textures[0], program.textures[0]};
    USILSampler duplicate_samplers[2] = {program.samplers[0], program.samplers[0]};
    for (int duplicate = 0; duplicate < 3; ++duplicate) {
        if (duplicate == 0) {
            program.cbuffers = duplicate_buffers;
            program.cbuffer_count = program.cbuffer_alloc = 2;
        } else if (duplicate == 1) {
            program.textures = duplicate_textures;
            program.texture_count = program.texture_alloc = 2;
        } else {
            program.samplers = duplicate_samplers;
            program.sampler_count = program.sampler_alloc = 2;
        }
        CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
        program = saved_program;
    }
    for (int alias = 1; alias < 6; ++alias) {
        const size_t bytes = (size_t)program.instruction_count * sizeof(*program.instructions);
        USILInstruction *aliased = malloc(bytes);
        CHECK(aliased);
        memcpy(aliased, program.instructions, bytes);
        USILProgram candidate = program;
        candidate.instructions = aliased;
        for (int index = 4; index < 43; ++index) {
            for (int operand = 0; operand < aliased[index].operand_count; ++operand) {
                DXBCOperand *value = &aliased[index].operands[operand];
                if (value->type == OPERAND_TYPE_TEMP && value->register_index == alias) {
                    value->register_index = 0;
                    value->index_values[0] = 0;
                }
            }
        }
        CHECK(!hlsl_compiler_tent_filter_matches(&candidate, 4));
        free(aliased);
    }
    /* Independently rebase all six work registers and every static binding. */
    USILProgram rebased = program;
    const size_t rebased_count = (size_t)program.instruction_count + 1u;
    USILInstruction *rebased_instructions = calloc(rebased_count, sizeof(*rebased_instructions));
    CHECK(rebased_instructions);
    memcpy(rebased_instructions + 1,
        program.instructions,
        (size_t)program.instruction_count * sizeof(*program.instructions));
    init_instruction(&rebased_instructions[0], USIL_OP_NOP, 0);
    static const int remapped[6] = {7, 9, 6, 5, 8, 4};
    for (size_t index = 1; index < rebased_count; ++index) {
        for (int operand = 0; operand < rebased_instructions[index].operand_count; ++operand) {
            DXBCOperand *value = &rebased_instructions[index].operands[operand];
            if (value->type == OPERAND_TYPE_TEMP) {
                value->register_index = remapped[value->register_index];
                value->index_values[0] = (uint32_t)value->register_index;
            } else if (value->type == OPERAND_TYPE_CONSTANT_BUFFER) {
                value->register_index = 2;
                value->index_values[0] = 2;
                value->rel_offset0 += 13;
                value->index_values[1] += 13u;
            } else if (value->type == OPERAND_TYPE_RESOURCE ||
                       value->type == OPERAND_TYPE_SAMPLER) {
                value->register_index = value->type == OPERAND_TYPE_RESOURCE ? 7 : 3;
                value->index_values[0] = (uint32_t)value->register_index;
            }
        }
    }
    USILConstantBuffer rebased_buffer = program.cbuffers[0];
    rebased_buffer.reg_idx = 2;
    rebased_buffer.size += 13;
    USILTexture rebased_texture = program.textures[0];
    rebased_texture.reg_idx = 7;
    USILSampler rebased_sampler = program.samplers[0];
    rebased_sampler.reg_idx = 3;
    rebased.cbuffers = &rebased_buffer;
    rebased.textures = &rebased_texture;
    rebased.samplers = &rebased_sampler;
    rebased.cbuffer_count = rebased.cbuffer_alloc = 1;
    rebased.texture_count = rebased.texture_alloc = 1;
    rebased.sampler_count = rebased.sampler_alloc = 1;
    rebased.instructions = rebased_instructions;
    rebased.instruction_count = rebased.instruction_alloc = (int)rebased_count;
    rebased.temp_count = 10;
    CHECK(hlsl_compiler_tent_filter_matches(&rebased, 5));
    free(rebased_instructions);
    const USILTexture saved_texture = program.textures[0];
    program.textures[0].return_types[0] = 4;
    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
    program.textures[0] = saved_texture;
    strcpy(program.textures[0].dimension, "3d");
    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
    program.textures[0] = saved_texture;
    program.textures[0].sample_count = 4;
    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
    program.textures[0] = saved_texture;
    program.samplers[0].mode = 0;
    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
    program.samplers[0].mode = 1;
    const int buffer_size = program.cbuffers[0].size;
    program.cbuffers[0].size = 0;
    CHECK(!hlsl_compiler_tent_filter_matches(&program, 4));
    program.cbuffers[0].size = buffer_size;
    for (int raw = 0; raw < 2; ++raw) {
        for (int conflict = 0; conflict < 13; ++conflict) {
            CHECK(verify_tent_registration(&program, conflict, raw != 0, conflict == 0) == 0);
        }
    }
    /* An external consumer at the branch join rejects every removed work lane.
     * The retained result and untouched coordinate lanes remain usable. */
    const USILInstruction old_consumer = program.instructions[46];
    for (int reg = 0; reg < 6; ++reg) {
        for (int lane = 0; lane < 4; ++lane) {
            init_instruction(&program.instructions[46], USIL_OP_MOV, 2);
            init_register_operand(&program.instructions[46].operands[0], OPERAND_TYPE_OUTPUT, 0);
            program.instructions[46].operands[0].destination_mask = MASK_X;
            init_register_operand(&program.instructions[46].operands[1], OPERAND_TYPE_TEMP, reg);
            set_replicate(&program.instructions[46].operands[1], lane);
            CHECK(verify_tent_registration(&program, 0, false, reg == 0 && lane != 2) == 0);
        }
    }
    program.instructions[46] = old_consumer;
    StringBuilder output;
    sb_init(&output);
    CHECK(hlsl_emit(&program, &output, NULL, NULL, NULL));
    CHECK(strstr(output.buf, "float dxbc_tent_filter(") != NULL);
    CHECK(strstr(output.buf, "dxbc_tent_filter(r0.yzw,") != NULL);
    sb_free(&output);
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&container);
    dxbc_document_free(&document);
    return 0;
}

static int verify_cfg_lane_liveness(void) {
    for (int mutation = 0; mutation < 4; ++mutation) {
        USILInstruction instructions[7] = {0};
        init_instruction(&instructions[0], USIL_OP_IF, 1);
        init_register_operand(
            &instructions[0].operands[0], OPERAND_TYPE_TEMP, mutation == 2 ? 0 : 1);
        set_replicate(&instructions[0].operands[0], 0);
        for (int index = 1; index <= 3; index += 2) {
            init_instruction(&instructions[index], USIL_OP_MOV, 2);
            init_register_operand(&instructions[index].operands[0], OPERAND_TYPE_TEMP, 0);
            instructions[index].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[index].operands[1], OPERAND_TYPE_INPUT, 0);
            set_replicate(&instructions[index].operands[1], 0);
        }
        init_instruction(&instructions[2], USIL_OP_ELSE, 0);
        init_instruction(&instructions[4], USIL_OP_ENDIF, 0);
        init_instruction(&instructions[5], USIL_OP_MOV, 2);
        init_register_operand(&instructions[5].operands[0], OPERAND_TYPE_OUTPUT, 0);
        instructions[5].operands[0].destination_mask = MASK_X;
        init_register_operand(&instructions[5].operands[1], OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[5].operands[1], mutation == 3 ? 1 : 0);
        init_instruction(&instructions[6], USIL_OP_RET, 0);
        if (mutation == 1) {
            init_instruction(&instructions[3], USIL_OP_NOP, 0);
        }
        USILProgram program;
        init_program(&program, instructions, 7, 2);
        HLSLEmitterContext ctx = {0};
        ctx.program = &program;
        CHECK(build_control_flow_graph(&ctx));
        CHECK(hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, mutation == 3 ? 3u : 1u) ==
              (mutation == 0));
        CHECK(hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 1, 0, 1u));
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 5, 0, mutation == 3 ? 2u : 1u));
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(NULL, 0, 0, 1u));
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, -1, 0, 1u));
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, -1, 1u));
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 2, 1u));
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 7, 0, 1u));
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, 16u));
        CHECK(hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, 0u));
        program.indexable_temp_count = 1;
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, 1u));
        program.indexable_temp_count = 0;
        --ctx.cfg.instruction_count;
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, 1u));
        ++ctx.cfg.instruction_count;
        const int entry = ctx.cfg.instruction_block[0];
        ctx.cfg.blocks[entry].has_ambiguous_flow = true;
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, 1u));
        free_control_flow_graph(&ctx);
    }
    for (int overwrite = 0; overwrite < 2; ++overwrite) {
        USILInstruction instructions[6] = {0};
        init_instruction(&instructions[0], USIL_OP_LOOP, 0);
        init_instruction(&instructions[1], USIL_OP_MOV, 2);
        init_register_operand(
            &instructions[1].operands[0], overwrite ? OPERAND_TYPE_TEMP : OPERAND_TYPE_OUTPUT, 0);
        instructions[1].operands[0].destination_mask = MASK_X;
        init_register_operand(
            &instructions[1].operands[1], overwrite ? OPERAND_TYPE_INPUT : OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[1].operands[1], 0);
        init_instruction(&instructions[2], USIL_OP_NOP, 0);
        init_instruction(&instructions[3], USIL_OP_BREAKC, 1);
        init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_INPUT, 0);
        set_replicate(&instructions[3].operands[0], 0);
        init_instruction(&instructions[4], USIL_OP_ENDLOOP, 0);
        init_instruction(&instructions[5], USIL_OP_RET, 0);
        USILProgram program;
        init_program(&program, instructions, 6, 1);
        HLSLEmitterContext ctx = {0};
        ctx.program = &program;
        CHECK(build_control_flow_graph(&ctx));
        CHECK(ctx.cfg.instruction_block[1] == ctx.cfg.instruction_block[2]);
        CHECK(hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 2, 0, 1u) == (overwrite != 0));
        free_control_flow_graph(&ctx);
    }
    for (int skip_write = 0; skip_write < 2; ++skip_write) {
        USILInstruction instructions[10] = {0};
        init_instruction(&instructions[0], USIL_OP_SWITCH, 1);
        init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_INPUT, 0);
        set_replicate(&instructions[0].operands[0], 0);
        init_instruction(&instructions[1], USIL_OP_CASE, 1);
        instructions[1].operands[0].type = OPERAND_TYPE_IMMEDIATE32;
        instructions[1].operands[0].imm_value_count = 1;
        instructions[1].operands[0].immediate_word_count = 1;
        for (int index = 2; index <= 5; index += 3) {
            init_instruction(&instructions[index], USIL_OP_MOV, 2);
            init_register_operand(&instructions[index].operands[0], OPERAND_TYPE_TEMP, 0);
            instructions[index].operands[0].destination_mask = MASK_X;
            init_register_operand(&instructions[index].operands[1], OPERAND_TYPE_INPUT, 1);
            set_replicate(&instructions[index].operands[1], 0);
        }
        init_instruction(&instructions[3], USIL_OP_BREAK, 0);
        init_instruction(&instructions[4], USIL_OP_DEFAULT, 0);
        init_instruction(&instructions[6], USIL_OP_BREAK, 0);
        init_instruction(&instructions[7], USIL_OP_ENDSWITCH, 0);
        init_instruction(&instructions[8], USIL_OP_MOV, 2);
        init_register_operand(&instructions[8].operands[0], OPERAND_TYPE_OUTPUT, 0);
        instructions[8].operands[0].destination_mask = MASK_X;
        init_register_operand(&instructions[8].operands[1], OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[8].operands[1], 0);
        init_instruction(&instructions[9], USIL_OP_RET, 0);
        if (skip_write)
            init_instruction(&instructions[5], USIL_OP_NOP, 0);
        USILProgram program;
        init_program(&program, instructions, 10, 1);
        HLSLEmitterContext ctx = {0};
        ctx.program = &program;
        CHECK(build_control_flow_graph(&ctx));
        CHECK(hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, 1u) == (skip_write == 0));
        free_control_flow_graph(&ctx);
    }
    /* Relative addresses are reads even when attached to a different register. */
    {
        USILInstruction instructions[2] = {0};
        init_instruction(&instructions[0], USIL_OP_MOV, 2);
        init_register_operand(&instructions[0].operands[0], OPERAND_TYPE_TEMP, 1);
        instructions[0].operands[0].destination_mask = MASK_X;
        init_cbuffer_operand(&instructions[0].operands[1], 0, 0);
        DXBCOperand address;
        init_register_operand(&address, OPERAND_TYPE_TEMP, 0);
        set_replicate(&address, 0);
        instructions[0].operands[1].rel_op1 = &address;
        init_instruction(&instructions[1], USIL_OP_RET, 0);
        USILProgram program;
        init_program(&program, instructions, 2, 2);
        HLSLEmitterContext ctx = {0};
        ctx.program = &program;
        CHECK(build_control_flow_graph(&ctx));
        CHECK(!hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, 1u));
        CHECK(hlsl_compiler_temp_lanes_dead_in_cfg(&ctx, 0, 0, 2u));
        free_control_flow_graph(&ctx);
    }
    return 0;
}

static int verify_displacement_add_order(void) {
    for (int model = 4; model <= 5; ++model) {
        USILInstruction instructions[7] = {0};
        for (int index = 0; index < 2; ++index) {
            init_instruction(&instructions[index], USIL_OP_MOV, 2);
            init_register_operand(&instructions[index].operands[0], OPERAND_TYPE_TEMP, index);
            instructions[index].operands[0].destination_mask = MASK_XYZ;
            init_register_operand(&instructions[index].operands[1], OPERAND_TYPE_INPUT, index);
        }
        init_instruction(&instructions[2], USIL_OP_DP3, 3);
        init_register_operand(&instructions[2].operands[0], OPERAND_TYPE_TEMP, 1);
        instructions[2].operands[0].destination_mask = MASK_W;
        for (int operand = 1; operand <= 2; ++operand) {
            init_register_operand(&instructions[2].operands[operand], OPERAND_TYPE_TEMP, 0);
        }
        init_instruction(&instructions[3], USIL_OP_SQRT, 2);
        init_register_operand(&instructions[3].operands[0], OPERAND_TYPE_TEMP, 1);
        instructions[3].operands[0].destination_mask = MASK_W;
        init_register_operand(&instructions[3].operands[1], OPERAND_TYPE_TEMP, 1);
        set_replicate(&instructions[3].operands[1], 3);
        init_instruction(&instructions[4], USIL_OP_MAD, 4);
        init_register_operand(&instructions[4].operands[0], OPERAND_TYPE_TEMP, 0);
        instructions[4].operands[0].destination_mask = MASK_W;
        init_cbuffer_operand(&instructions[4].operands[1], 4, 2);
        set_replicate(&instructions[4].operands[1], 2);
        uint32_t negate = UINT32_C(0x41);
        instructions[4].operands[1].has_neg = true;
        instructions[4].operands[1].extended_token_count = 1;
        instructions[4].operands[1].extended_tokens = &negate;
        init_register_operand(&instructions[4].operands[2], OPERAND_TYPE_TEMP, 1);
        set_replicate(&instructions[4].operands[2], 3);
        init_register_operand(&instructions[4].operands[3], OPERAND_TYPE_TEMP, 0);
        set_replicate(&instructions[4].operands[3], 1);
        init_instruction(&instructions[5], USIL_OP_ADD, 3);
        init_register_operand(&instructions[5].operands[0], OPERAND_TYPE_TEMP, 2);
        instructions[5].operands[0].destination_mask = MASK_XYZ;
        init_register_operand(&instructions[5].operands[1], OPERAND_TYPE_TEMP, 0);
        set_swizzle(&instructions[5].operands[1], 0, 3, 2, 0);
        init_register_operand(&instructions[5].operands[2], OPERAND_TYPE_TEMP, 1);
        init_instruction(&instructions[6], USIL_OP_RET, 0);
        USILConstantBuffer buffer = {.reg_idx = 4, .size = 8};
        USILProgram program;
        init_program(&program, instructions, 7, 3);
        program.shader_model_major = (uint8_t)model;
        snprintf(program.shader_type_model, sizeof(program.shader_type_model), "vs_%d_0", model);
        program.has_stage_contract = true;
        program.has_parsed_signature_authority = true;
        program.cbuffer_count = program.cbuffer_alloc = 1;
        program.cbuffers = &buffer;
        HLSLEmitterContext ctx = {.program = &program, .emit_mode = HLSL_EMIT_MODE_RECOMPILE};
        CHECK(build_control_flow_graph(&ctx) && compute_dominance(&ctx.cfg) &&
              build_hlsl_ssa_graph(&ctx));
        CHECK(hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
        CHECK(analyze_d3dcompiler_model(&ctx));
        CHECK(compiler_model_swaps_binary_operands(&ctx, 5));
        free_d3dcompiler_model(&ctx);
        for (int instruction = 2; instruction <= 5; ++instruction) {
            instructions[instruction].precise_mask = 1;
            CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
            instructions[instruction].precise_mask = 0;
            instructions[instruction].saturate = true;
            CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
            instructions[instruction].saturate = false;
        }
        for (unsigned mutation = 0; mutation < 7; ++mutation) {
            const USILInstruction saved = instructions[4];
            if (mutation == 0) {
                instructions[4].operands[1].has_neg = false;
            }
            if (mutation == 1) {
                instructions[4].operands[1].has_abs = true;
            }
            if (mutation == 2) {
                instructions[4].operands[1].min_precision = 1;
            }
            if (mutation == 3) {
                instructions[4].operands[1].index_values[1] = 8;
            }
            if (mutation == 4) {
                instructions[4].operands[3].swizzle[0] = 2;
            }
            if (mutation == 5) {
                instructions[4].operands[2].has_abs = true;
            }
            if (mutation == 6) {
                instructions[4].operands[0].destination_mask = MASK_Z;
            }
            CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
            instructions[4] = saved;
        }
        const DXBCOperand destination = instructions[5].operands[0];
        instructions[5].operands[0].register_index = 0;
        instructions[5].operands[0].index_values[0] = 0;
        CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
        instructions[5].operands[0] = destination;
        ctx.emit_mode = HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
        CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
        ctx.emit_mode = HLSL_EMIT_MODE_RECOMPILE;
        program.has_stage_contract = false;
        CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
        program.has_stage_contract = true;
        program.has_parsed_signature_authority = false;
        CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
        program.has_parsed_signature_authority = true;
        const int block = ctx.cfg.instruction_block[4];
        ctx.cfg.instruction_block[4] = -1;
        CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
        ctx.cfg.instruction_block[4] = block;
        const size_t slot = ((size_t)5 * DXBC_MAX_OPERANDS + 1) * 4 + 1;
        const int variable = ctx.ssa.operand_ssa_vars[slot];
        ctx.ssa.operand_ssa_vars[slot] = -1;
        CHECK(!hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
        ctx.ssa.operand_ssa_vars[slot] = variable;
        CHECK(hlsl_compiler_displacement_add_reverses_source(&ctx, 5));
        free_hlsl_ssa_graph(&ctx);
        free_control_flow_graph(&ctx);
    }
    return 0;
}

int main(void) {
    CHECK(verify_displacement_add_order() == 0);
    CHECK(verify_cfg_lane_liveness() == 0);
    CHECK(verify_tent_filter_inverse() == 0);
    CHECK(verify_lobe_response_inverse() == 0);
    CHECK(verify_controlled_sampled_color_output(COMPILER_SAMPLED_COLOR_FIXTURE,
              sizeof(COMPILER_SAMPLED_COLOR_FIXTURE),
              "float4(r0.xyz, 1.0f) + float4(r0.xyz * ") == 0);
    CHECK(verify_controlled_sampled_color_output(COMPILER_SAMPLED_SCALES_FIXTURE,
              sizeof(COMPILER_SAMPLED_SCALES_FIXTURE),
              " + float4(r1.xyz, 0.0f);") == 0);
    CHECK(verify_sampled_color_scales_inverse() == 0);
    CHECK(verify_sampled_color_output_inverse() == 0);
    CHECK(verify_prefixed_sampled_color_output() == 0);
    CHECK(verify_literal_vector_output_inverse() == 0);
    CHECK(verify_inplace_literal_vector_output() == 0);
    CHECK(verify_shifted_literal_vector_output() == 0);
    CHECK(verify_clamped_literal_vector_output() == 0);
    CHECK(verify_unpacked_blend_difference() == 0);
    CHECK(verify_half_gradient_boundary() == 0);
    CHECK(verify_controlled_gradient_boundary() == 0);
    CHECK(verify_blend_difference_inverse() == 0);
    CHECK(verify_half_color_boundary() == 0);
    CHECK(verify_vertex_dot_sum_triplet_inverse() == 0);
    CHECK(verify_packed_vertex_dot_sum() == 0);
    CHECK(verify_dot_sum_triplet_inverse(false, false) == 0);
    CHECK(verify_dot_sum_triplet_inverse(false, true) == 0);
    CHECK(verify_dot_sum_triplet_inverse(true, false) == 0);
    CHECK(verify_dot_sum_triplet_inverse(true, true) == 0);
    CHECK(verify_derivative_product_order() == 0);
    CHECK(verify_threshold_derivative_product_order() == 0);
    CHECK(verify_packed_blend_product_order() == 0);
    CHECK(verify_shared_cbuffer_product_order() == 0);
    CHECK(verify_vector_cubic_order() == 0);
    CHECK(verify_float_truthiness_comparison() == 0);
    CHECK(verify_vertex_float_truthiness_comparison() == 0);
    CHECK(verify_tangent_frame_inverse_is_mutation_safe() == 0);
    CHECK(verify_screen_position_inverses_are_mutation_safe() == 0);
    CHECK(verify_add_screen_position_inverse() == 0);
    CHECK(verify_screen_position_depth_consumer() == 0);
    CHECK(verify_dynamic_screen_position_inverse(false) == 0);
    CHECK(verify_dynamic_screen_position_inverse(true) == 0);
    CHECK(verify_stereo_screen_position_inverse() == 0);
    CHECK(verify_scratch_stereo_screen_inverse() == 0);
    CHECK(verify_split_stereo_screen_inverse() == 0);
    CHECK(verify_paired_screen_position_inverse() == 0);
    CHECK(verify_paired_scratch_screen_inverse() == 0);
    CHECK(verify_interleaved_paired_screen_inverse() == 0);
    CHECK(verify_paired_stereo_screen_position_inverse() == 0);
    CHECK(verify_work_indexed_paired_stereo_inverse() == 0);
    CHECK(verify_interleaved_stereo_screen_inverse() == 0);
    CHECK(verify_aliased_stereo_screen_position_inverse() == 0);
    CHECK(verify_work_indexed_aliased_stereo_inverse() == 0);
    CHECK(verify_interleaved_projection_pack_is_mutation_safe() == 0);
    CHECK(verify_split_matrix_transform_inverse_is_mutation_safe() == 0);
    CHECK(verify_cross_product_order_inverse_is_mutation_safe() == 0);
    CHECK(verify_cross_normalization_copy_inverse() == 0);
    CHECK(verify_quadratic_sh_inverse_is_mutation_safe() == 0);
    CHECK(verify_fresh_destination_order_is_mutation_safe() == 0);
    CHECK(verify_full_width_extrema_input_order() == 0);
    CHECK(verify_modified_input_product_order() == 0);
    CHECK(verify_static_domain_difference_order() == 0);
    return 0;
}
