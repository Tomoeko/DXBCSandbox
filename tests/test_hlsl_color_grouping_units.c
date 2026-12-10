// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_mixed_product.h"
#include "translation/hlsl_packed_complement.h"
#include "translation/hlsl_product_order.h"
#include "translation/hlsl_scalar_lifetime.h"
#include "translation/hlsl_serial_product.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

typedef bool (*Matcher)(HLSLEmitterContext *, int);

typedef struct {
    Matcher matches;
    int (*build)(USILInstruction *);
    int selected;
    int broken_input;
} GraphCase;

static uint32_t negate_token = 65;
static uint32_t absolute_token = 129;

static DXBCOperand temporary(int reg, int mask, const char *swizzle) {
    DXBCOperand operand = {.type = OPERAND_TYPE_TEMP,
        .register_index = reg,
        .register_index_dim = 1,
        .index_has_immediate = {true},
        .index_values = {(uint32_t)reg},
        .destination_mask = (uint8_t)mask,
        .swizzle_mode = 1};
    const char *components = "xyzw";
    for (int lane = 0; lane < 4; ++lane) {
        operand.swizzle[lane] = (uint8_t)(strchr(components, swizzle[lane]) - components);
    }
    return operand;
}

static DXBCOperand literal(uint32_t x, uint32_t y, uint32_t z, uint32_t w, bool scalar) {
    DXBCOperand operand = {.type = OPERAND_TYPE_IMMEDIATE32,
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 3},
        .imm_values = {x, y, z, w},
        .immediate_words = {x, y, z, w},
        .imm_value_count = scalar ? 1 : 4,
        .immediate_word_count = scalar ? 1 : 4};
    return operand;
}

static DXBCOperand negative(DXBCOperand operand) {
    operand.has_neg = true;
    operand.extended_token_count = 1;
    operand.extended_tokens = &negate_token;
    return operand;
}

static DXBCOperand absolute(DXBCOperand operand) {
    operand.has_abs = true;
    operand.extended_token_count = 1;
    operand.extended_tokens = &absolute_token;
    return operand;
}

static USILInstruction operation(USILOpcode opcode,
    int count,
    DXBCOperand destination,
    DXBCOperand first,
    DXBCOperand second,
    DXBCOperand third) {
    return (USILInstruction){
        .opcode = opcode, .operand_count = count, .operands = {destination, first, second, third}};
}

static void initialize_register(USILInstruction *instruction, int reg) {
    *instruction = operation(USIL_OP_MOV,
        2,
        temporary(reg, 240, "xyzw"),
        literal(UINT32_C(0x3f000000),
            UINT32_C(0x3f200000),
            UINT32_C(0x3f600000),
            UINT32_C(0x3f800000),
            false),
        (DXBCOperand){0},
        (DXBCOperand){0});
}

static int response_graph(USILInstruction code[32]) {
    for (int index = 0; index < 4; ++index) {
        initialize_register(code + index, 5 - index);
    }
    for (int lane = 0; lane < 3; ++lane) {
        char selected[5] = "xxxx";
        memset(selected, 'x' + lane, 4);
        const int start = 4 + 3 * lane;
        code[start] = operation(USIL_OP_EXP,
            2,
            temporary(1, 128, "xyzw"),
            negative(temporary(2, 0, selected)),
            (DXBCOperand){0},
            (DXBCOperand){0});
        code[start + 1] = operation(USIL_OP_MAD,
            4,
            temporary(1, 128, "xyzw"),
            temporary(4, 0, selected),
            temporary(1, 0, "wwww"),
            temporary(3, 0, selected));
        code[start + 2] = operation(USIL_OP_MUL,
            3,
            temporary(0, 16 << lane, "xyzw"),
            temporary(1, 0, "wwww"),
            temporary(5, 0, selected),
            (DXBCOperand){0});
    }
    code[13] = operation(USIL_OP_MAX,
        3,
        temporary(5, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        literal(0, 0, 0, 0, false),
        (DXBCOperand){0});
    code[14].opcode = USIL_OP_RET;
    return 15;
}

static int mixed_graph(USILInstruction code[32]) {
    initialize_register(code, 2);
    code[1] = operation(USIL_OP_EXP,
        2,
        temporary(0, 32, "xyzw"),
        temporary(2, 0, "yyyy"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[2] = operation(USIL_OP_LOG,
        2,
        temporary(0, 16, "xyzw"),
        temporary(2, 0, "xxxx"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(0, 240, "xyzw"),
        temporary(0, 0, "xyyy"),
        literal(UINT32_C(0x3e000000),
            UINT32_C(0x3e800000),
            UINT32_C(0x3f000000),
            UINT32_C(0x40000000),
            false),
        (DXBCOperand){0});
    code[4].opcode = USIL_OP_RET;
    return 5;
}

static int interval_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    code[2] = operation(USIL_OP_MUL,
        3,
        temporary(0, 16, "xyzw"),
        temporary(4, 0, "yyyy"),
        temporary(5, 0, "wwww"),
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_DERIV_RTX_COARSE,
        2,
        temporary(1, 16, "xyzw"),
        temporary(0, 0, "xxxx"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_DERIV_RTY_COARSE,
        2,
        temporary(1, 32, "xyzw"),
        temporary(0, 0, "xxxx"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_ADD,
        3,
        temporary(1, 64, "xyzw"),
        temporary(1, 0, "xxxx"),
        temporary(1, 0, "yyyy"),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_MAD,
        4,
        temporary(2, 128, "xyzw"),
        temporary(4, 0, "yyyy"),
        temporary(5, 0, "wwww"),
        negative(temporary(1, 0, "zzzz")));
    code[7] = operation(USIL_OP_DIV,
        3,
        temporary(3, 16, "xyzw"),
        literal(UINT32_C(0x3f800000), 0, 0, 0, true),
        temporary(1, 0, "zzzz"),
        (DXBCOperand){0});
    code[8] = operation(USIL_OP_MUL,
        3,
        temporary(2, 128, "xyzw"),
        temporary(2, 0, "wwww"),
        temporary(3, 0, "xxxx"),
        (DXBCOperand){0});
    code[8].saturate = true;
    code[9].opcode = USIL_OP_RET;
    return 10;
}

static int carrier_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    code[2] = operation(USIL_OP_MOV,
        2,
        temporary(5, 224, "xyzw"),
        literal(0, UINT32_C(0x3f800000), UINT32_C(0x3f380000), UINT32_C(0x3ee00000), false),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(4, 208, "xyzw"),
        temporary(5, 0, "yyxx"),
        temporary(4, 0, "xxzw"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MUL,
        3,
        temporary(4, 208, "xyzw"),
        temporary(5, 0, "xxzw"),
        temporary(4, 0, "xxzw"),
        (DXBCOperand){0});
    code[5].opcode = USIL_OP_RET;
    return 6;
}

static int lifetime_graph(USILInstruction code[32]) {
    initialize_register(code, 2);
    initialize_register(code + 1, 4);
    code[2] = operation(USIL_OP_DP3,
        3,
        temporary(6, 128, "xyzw"),
        temporary(2, 0, "xyzx"),
        temporary(4, 0, "xyzx"),
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_MAD,
        4,
        temporary(6, 16, "xyzw"),
        temporary(2, 0, "wwww"),
        literal(UINT32_C(0x3f000000), 0, 0, 0, true),
        literal(UINT32_C(0x3f000000), 0, 0, 0, true));
    code[4] = operation(USIL_OP_ADD,
        3,
        temporary(6, 48, "xyzw"),
        negative(temporary(6, 0, "xxxx")),
        literal(UINT32_C(0x3e800000), UINT32_C(0x3f400000), 0, 0, false),
        (DXBCOperand){0});
    initialize_register(code + 5, 7);
    code[6] = operation(USIL_OP_ADD,
        3,
        temporary(6, 128, "xyzw"),
        negative(temporary(6, 0, "wwww")),
        literal(UINT32_C(0x3f800000), 0, 0, 0, true),
        (DXBCOperand){0});
    code[7] = operation(USIL_OP_MUL,
        3,
        temporary(5, 16, "xyzw"),
        temporary(6, 0, "wwww"),
        temporary(6, 0, "wwww"),
        (DXBCOperand){0});
    code[8] = operation(USIL_OP_MUL,
        3,
        temporary(5, 16, "xyzw"),
        temporary(5, 0, "xxxx"),
        temporary(5, 0, "xxxx"),
        (DXBCOperand){0});
    code[9] = operation(USIL_OP_MUL,
        3,
        temporary(6, 128, "xyzw"),
        temporary(6, 0, "wwww"),
        temporary(5, 0, "xxxx"),
        (DXBCOperand){0});
    code[10].opcode = USIL_OP_RET;
    return 11;
}

static int packed_sample_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    code[1].opcode = USIL_OP_IF;
    code[1].operand_count = 1;
    code[1].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    code[1].operands[0] = temporary(4, 0, "wwww");
    DXBCOperand resource = temporary(0, 0, "xyzw");
    resource.type = OPERAND_TYPE_RESOURCE;
    DXBCOperand sampler = temporary(0, 0, "xyzw");
    sampler.type = OPERAND_TYPE_SAMPLER;
    code[2] = operation(
        USIL_OP_SAMPLE_L, 5, temporary(0, 176, "xyzw"), temporary(4, 0, "xyzx"), resource, sampler);
    strcpy(code[2].resource_dimension, "cube");
    code[2].operands[4] = literal(UINT32_C(0x3e800000), 0, 0, 0, true);
    DXBCOperand scale = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 2,
        .index_has_immediate = {true, true},
        .index_values = {0, 2},
        .swizzle_mode = 2,
        .swizzle = {2, 2, 2, 2}};
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(0, 176, "xyzw"),
        temporary(0, 0, "xyxw"),
        scale,
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MUL,
        3,
        temporary(1, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(0, 0, "xywx"),
        (DXBCOperand){0});
    code[5].opcode = USIL_OP_ENDIF;
    code[6].opcode = USIL_OP_RET;
    return 7;
}

static int merged_minimum_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    code[2].opcode = USIL_OP_IF;
    code[2].operand_count = 1;
    code[2].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    code[2].operands[0] = temporary(4, 0, "wwww");
    code[3] = operation(USIL_OP_MOV,
        2,
        temporary(1, 32, "xyzw"),
        literal(UINT32_C(0x3e800000), 0, 0, 0, true),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[4].opcode = USIL_OP_ELSE;
    code[5] = operation(USIL_OP_MOV,
        2,
        temporary(1, 32, "xyzw"),
        literal(UINT32_C(0x3f800000), 0, 0, 0, true),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[6].opcode = USIL_OP_ENDIF;
    code[7] = operation(USIL_OP_DP3,
        3,
        temporary(2, 16, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(5, 0, "xyzx"),
        (DXBCOperand){0});
    code[8] = operation(USIL_OP_MOV,
        2,
        temporary(1, 64, "xyzw"),
        temporary(2, 0, "xxxx"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[8].saturate = true;
    code[9] = operation(USIL_OP_MAX,
        3,
        temporary(0, 16, "xyzw"),
        temporary(2, 0, "xxxx"),
        literal(UINT32_C(0x3b800000), 0, 0, 0, true),
        (DXBCOperand){0});
    code[10] = operation(USIL_OP_MIN,
        3,
        temporary(0, 32, "xyzw"),
        temporary(1, 0, "yyyy"),
        temporary(1, 0, "zzzz"),
        (DXBCOperand){0});
    code[11].opcode = USIL_OP_RET;
    return 12;
}

static int retained_scale_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    initialize_register(code + 2, 2);
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(5, 0, "wwww"),
        temporary(4, 0, "xyzx"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        literal(UINT32_C(0x3f400000), UINT32_C(0x3f400000), UINT32_C(0x3f400000), 0, false),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_MUL,
        3,
        temporary(1, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(5, 0, "xyzx"),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_MAX,
        3,
        temporary(3, 112, "xyzw"),
        temporary(5, 0, "xyzx"),
        literal(0, 0, 0, 0, false),
        (DXBCOperand){0});
    code[7] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        temporary(2, 0, "wwww"),
        temporary(3, 0, "xyzx"));
    code[8] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(1, 0, "xyzx"),
        literal(UINT32_C(0x3f200000), UINT32_C(0x3f200000), UINT32_C(0x3f200000), 0, false),
        temporary(0, 0, "xyzx"));
    code[9].opcode = USIL_OP_RET;
    return 10;
}

static int in_place_minimum_graph(USILInstruction code[32]) {
    const int count = merged_minimum_graph(code);
    code[3].operands[0] = temporary(3, 128, "xyzw");
    code[5].operands[0] = temporary(3, 128, "xyzw");
    code[10].operands[0] = temporary(1, 64, "xyzw");
    code[10].operands[1] = temporary(3, 0, "wwww");
    return count;
}

static int buffer_blend_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    initialize_register(code + 2, 2);
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(5, 0, "xyzx"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MAX,
        3,
        temporary(1, 112, "xyzw"),
        temporary(2, 0, "xyzx"),
        literal(0, 0, 0, 0, false),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_MAD,
        4,
        temporary(1, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        literal(UINT32_C(0x3e800000), UINT32_C(0x3f000000), UINT32_C(0x3f400000), 0, false),
        temporary(1, 0, "xyzx"));
    code[6] = operation(USIL_OP_MOV,
        2,
        temporary(3, 128, "xyzw"),
        literal(UINT32_C(0x3f200000), 0, 0, 0, true),
        (DXBCOperand){0},
        (DXBCOperand){0});
    DXBCOperand color = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 1,
        .index_has_immediate = {true, true},
        .index_values = {0, 1},
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 0}};
    code[7] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        literal(UINT32_C(0x3f400000), UINT32_C(0x3f400000), UINT32_C(0x3f400000), 0, false),
        negative(color));
    code[8] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(3, 0, "wwww"),
        temporary(0, 0, "xyzx"),
        color);
    code[9] = operation(USIL_OP_ADD,
        3,
        temporary(1, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        temporary(1, 0, "xyzx"),
        (DXBCOperand){0});
    code[10].opcode = USIL_OP_RET;
    return 11;
}

static int sampled_minimum_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    DXBCOperand resource = temporary(0, 0, "xyzw");
    resource.type = OPERAND_TYPE_RESOURCE;
    DXBCOperand sampler = temporary(0, 0, "xyzw");
    sampler.type = OPERAND_TYPE_SAMPLER;
    code[2] = operation(
        USIL_OP_SAMPLE, 4, temporary(2, 16, "xyzw"), temporary(4, 0, "xyxx"), resource, sampler);
    strcpy(code[2].resource_dimension, "2d");
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(4, 128, "xyzw"),
        temporary(4, 0, "wwww"),
        temporary(2, 0, "xxxx"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_DP3,
        3,
        temporary(2, 32, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(5, 0, "xyzx"),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_MOV,
        2,
        temporary(1, 64, "xyzw"),
        temporary(2, 0, "yyyy"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[5].saturate = true;
    code[6] = operation(USIL_OP_MIN,
        3,
        temporary(1, 64, "xyzw"),
        temporary(4, 0, "wwww"),
        temporary(1, 0, "zzzz"),
        (DXBCOperand){0});
    code[7].opcode = USIL_OP_RET;
    return 8;
}

static int half_blend_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    DXBCOperand color = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 1,
        .index_has_immediate = {true, true},
        .index_values = {0, 1},
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 0}};
    code[2] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        color,
        temporary(4, 0, "xxxx"),
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(1, 112, "xyzw"),
        literal(UINT32_C(0x3f000000), UINT32_C(0x3f000000), UINT32_C(0x3f000000), 0, false),
        color,
        (DXBCOperand){0});
    initialize_register(code + 4, 7);
    code[5] = operation(USIL_OP_MAD,
        4,
        temporary(1, 112, "xyzw"),
        temporary(1, 0, "xyzx"),
        temporary(4, 0, "xxxx"),
        negative(temporary(0, 0, "xyzx")));
    code[6] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(5, 0, "yyyy"),
        temporary(1, 0, "xyzx"),
        temporary(0, 0, "xyzx"));
    code[7].opcode = USIL_OP_RET;
    return 8;
}

static int packed_blend_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    initialize_register(code + 2, 2);
    initialize_register(code + 3, 0);
    code[4] = operation(USIL_OP_MAD,
        4,
        temporary(0, 208, "xyzw"),
        temporary(0, 0, "xxxx"),
        temporary(4, 0, "xxyz"),
        temporary(5, 0, "xxyz"));
    code[5] = operation(USIL_OP_MUL,
        3,
        temporary(0, 208, "xyzw"),
        temporary(0, 0, "xxzw"),
        temporary(2, 0, "xxyz"),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_MAD,
        4,
        temporary(2, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(5, 0, "xxxx"),
        negative(temporary(4, 0, "xyzx")));
    code[7] = operation(USIL_OP_MAD,
        4,
        temporary(2, 112, "xyzw"),
        temporary(5, 0, "zzzz"),
        temporary(2, 0, "xyzx"),
        temporary(4, 0, "xyzx"));
    code[8].opcode = USIL_OP_RET;
    return 9;
}

static int normal_blend_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    initialize_register(code + 2, 6);
    initialize_register(code + 3, 2);
    initialize_register(code + 4, 0);
    code[5] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        negative(temporary(2, 0, "yyyy")),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        negative(temporary(2, 0, "xxxx")),
        temporary(5, 0, "xyzx"),
        temporary(0, 0, "xyzx"));
    code[7] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(2, 0, "zzzz"),
        temporary(6, 0, "xyzx"),
        temporary(0, 0, "xyzx"));
    code[8] = operation(USIL_OP_DP3,
        3,
        temporary(1, 128, "xyzw"),
        temporary(0, 0, "xyzx"),
        temporary(0, 0, "xyzx"),
        (DXBCOperand){0});
    code[9] = operation(USIL_OP_RSQ,
        2,
        temporary(1, 128, "xyzw"),
        temporary(1, 0, "wwww"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[10] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(1, 0, "wwww"),
        temporary(0, 0, "xyzx"),
        (DXBCOperand){0});
    code[11].opcode = USIL_OP_RET;
    return 12;
}

static int retained_sample_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    DXBCOperand resource = temporary(0, 0, "xyzw");
    resource.type = OPERAND_TYPE_RESOURCE;
    DXBCOperand sampler = temporary(0, 0, "xyzw");
    sampler.type = OPERAND_TYPE_SAMPLER;
    code[2] = operation(
        USIL_OP_SAMPLE, 4, temporary(0, 240, "xyzw"), temporary(4, 0, "xyxx"), resource, sampler);
    strcpy(code[2].resource_dimension, "2d");
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(1, 32, "xyzw"),
        temporary(0, 0, "xxxx"),
        literal(UINT32_C(0x3f200000), 0, 0, 0, true),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_DP3,
        3,
        temporary(1, 64, "xyzw"),
        temporary(5, 0, "xyzx"),
        literal(UINT32_C(0x3e800000), UINT32_C(0x3f000000), UINT32_C(0x3e800000), 0, false),
        (DXBCOperand){0});
    code[4].saturate = true;
    code[5] = operation(USIL_OP_MUL,
        3,
        temporary(1, 128, "xyzw"),
        temporary(4, 0, "xxxx"),
        temporary(4, 0, "yyyy"),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_DERIV_RTX_COARSE,
        2,
        temporary(2, 16, "xyzw"),
        temporary(1, 0, "wwww"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[7] = operation(USIL_OP_DERIV_RTY_COARSE,
        2,
        temporary(2, 32, "xyzw"),
        temporary(1, 0, "wwww"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[8] = operation(USIL_OP_ADD,
        3,
        temporary(2, 64, "xyzw"),
        absolute(temporary(2, 0, "xxxx")),
        absolute(temporary(2, 0, "yyyy")),
        (DXBCOperand){0});
    code[9] = operation(USIL_OP_MAD,
        4,
        temporary(1, 32, "xyzw"),
        temporary(1, 0, "yyyy"),
        temporary(2, 0, "zzzz"),
        literal(UINT32_C(0x3e000000), 0, 0, 0, true));
    code[10].opcode = USIL_OP_RET;
    return 11;
}

static bool lifetime_match(HLSLEmitterContext *ctx, int index) {
    DXBCOperand preserved;
    return hlsl_scalar_lifetime_fence(ctx, index, &preserved);
}

static int direct_sample_minimum_graph(USILInstruction code[32]) {
    const int count = sampled_minimum_graph(code);
    code[6].operands[1] = temporary(2, 0, "xxxx");
    return count;
}

static int dominating_sample_minimum_graph(USILInstruction code[32]) {
    const int count = direct_sample_minimum_graph(code);
    memmove(code + 6, code + 3, (size_t)(count - 3) * sizeof(*code));
    code[3] = operation(USIL_OP_IF,
        1,
        temporary(4, 0, "xxxx"),
        (DXBCOperand){0},
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[3].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    initialize_register(code + 4, 6);
    code[5] = (USILInstruction){.opcode = USIL_OP_ENDIF};
    return count + 3;
}

static int vertex_buffer_blend_graph(USILInstruction code[32]) {
    const int count = buffer_blend_graph(code);
    memmove(code + 5, code + 4, (size_t)(count - 4) * sizeof(*code));
    code[4] = operation(USIL_OP_MAD,
        4,
        temporary(2, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(5, 0, "wwww"),
        temporary(2, 0, "xyzx"));
    return count + 1;
}

static int vertex_final_blend_graph(USILInstruction code[32]) {
    vertex_buffer_blend_graph(code);
    code[7] = operation(USIL_OP_MAD,
        4,
        temporary(1, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        literal(UINT32_C(0x3f200000), UINT32_C(0x3f200000), UINT32_C(0x3f200000), 0, false),
        temporary(1, 0, "xyzx"));
    code[8] = (USILInstruction){.opcode = USIL_OP_RET};
    return 9;
}

static int light_product_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    DXBCOperand color = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 2,
        .index_has_immediate = {true, true},
        .index_values = {0, 2},
        .swizzle_mode = 1,
        .swizzle = {0, 0, 1, 2}};
    code[2] = operation(USIL_OP_MUL,
        3,
        temporary(0, 208, "xyzw"),
        temporary(4, 0, "xxxx"),
        color,
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(0, 208, "xyzw"),
        temporary(5, 0, "xxyz"),
        temporary(0, 0, "xxzw"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MUL,
        3,
        temporary(0, 208, "xyzw"),
        temporary(4, 0, "yyyy"),
        temporary(0, 0, "xxzw"),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_MUL,
        3,
        temporary(2, 112, "xyzw"),
        temporary(4, 0, "zzzz"),
        temporary(0, 0, "xzwx"),
        (DXBCOperand){0});
    code[6].opcode = USIL_OP_RET;
    return 7;
}

static int interval_complement_graph(USILInstruction code[32]) {
    initialize_register(code, 3);
    code[1] = operation(USIL_OP_ADD,
        3,
        temporary(3, 80, "xyzw"),
        negative(temporary(3, 0, "xxyx")),
        literal(UINT32_C(0x3f800000), 0, UINT32_C(0x3ec00000), 0, false),
        (DXBCOperand){0});
    code[2].opcode = USIL_OP_RET;
    return 3;
}

static int packed_sample_minimum_graph(USILInstruction code[32]) {
    const int count = sampled_minimum_graph(code);
    code[2].operands[0] = temporary(1, 16, "xyzw");
    code[3].operands[0] = temporary(1, 16, "xyzw");
    code[3].operands[1] = temporary(1, 0, "xxxx");
    code[3].operands[2] = temporary(4, 0, "wwww");
    code[6].operands[0] = temporary(0, 32, "xyzw");
    code[6].operands[1] = temporary(1, 0, "xxxx");
    return count;
}

static int serial_root_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    for (int node = 1; node <= 4; ++node) {
        code[node] = operation(USIL_OP_MUL,
            3,
            temporary(node == 4 ? 4 : 1, node == 4 ? 128 : 16, "xyzw"),
            temporary(4, 0, "wwww"),
            temporary(node == 1 ? 4 : 1, 0, node == 1 ? "wwww" : "xxxx"),
            (DXBCOperand){0});
    }
    code[5].opcode = USIL_OP_RET;
    return 6;
}

static int complement_blend_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    code[1] = operation(USIL_OP_ADD,
        3,
        temporary(0, 16, "xyzw"),
        negative(temporary(4, 0, "yyyy")),
        literal(UINT32_C(0x3f800000), 0, 0, 0, true),
        (DXBCOperand){0});
    code[2] = operation(USIL_OP_MAD,
        4,
        temporary(0, 16, "xyzw"),
        temporary(4, 0, "xxxx"),
        literal(UINT32_C(0x3ec00000), 0, 0, 0, true),
        temporary(0, 0, "xxxx"));
    code[2].saturate = true;
    code[3].opcode = USIL_OP_RET;
    return 4;
}

static int sampled_alpha_graph(USILInstruction code[32]) {
    retained_sample_graph(code);
    code[2].opcode = USIL_OP_SAMPLE_L;
    code[2].operand_count = 5;
    code[2].operands[4] = literal(UINT32_C(0x3f000000), 0, 0, 0, true);
    code[3].operands[0] = temporary(1, 128, "xyzw");
    code[3].operands[1] = temporary(0, 0, "wwww");
    code[4] = code[2];
    code[4].opcode = USIL_OP_SAMPLE;
    code[4].operand_count = 4;
    code[4].operands[0] = temporary(0, 128, "xyzw");
    code[5] = operation(USIL_OP_MUL,
        3,
        temporary(0, 128, "xyzw"),
        temporary(4, 0, "yyyy"),
        temporary(0, 0, "wwww"),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_ADD,
        3,
        temporary(2, 224, "xyzw"),
        negative(temporary(5, 0, "xxyz")),
        literal(0, UINT32_C(0x3f800000), UINT32_C(0x3f800000), UINT32_C(0x3f800000), false),
        (DXBCOperand){0});
    code[7] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        negative(temporary(0, 0, "xyzx")),
        literal(UINT32_C(0x3fc00000), UINT32_C(0x3fc00000), UINT32_C(0x3fc00000), 0, false),
        literal(UINT32_C(0x3f800000), UINT32_C(0x3f800000), UINT32_C(0x3f800000), 0, false));
    code[8] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        negative(temporary(2, 0, "yzwy")),
        temporary(0, 0, "xyzx"),
        literal(UINT32_C(0x3f800000), UINT32_C(0x3f800000), UINT32_C(0x3f800000), 0, false));
    code[9] = operation(USIL_OP_MUL,
        3,
        temporary(1, 128, "xyzw"),
        temporary(1, 0, "wwww"),
        temporary(0, 0, "wwww"),
        (DXBCOperand){0});
    code[10] = (USILInstruction){.opcode = USIL_OP_RET};
    return 11;
}

static int difference_blend_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    code[2] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        negative(temporary(4, 0, "xyzx")),
        temporary(5, 0, "xyzx"),
        literal(UINT32_C(0x3f800000), UINT32_C(0x3f800000), UINT32_C(0x3f800000), 0, false));
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(1, 128, "xyzw"),
        temporary(4, 0, "wwww"),
        temporary(5, 0, "wwww"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_ADD,
        3,
        temporary(0, 112, "xyzw"),
        negative(temporary(4, 0, "xyzx")),
        temporary(0, 0, "xyzx"),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(1, 0, "wwww"),
        temporary(0, 0, "xyzx"),
        temporary(4, 0, "xyzx"));
    code[6].opcode = USIL_OP_RET;
    return 7;
}

static int blend_scale_graph(USILInstruction code[32]) {
    vertex_final_blend_graph(code);
    code[3].operands[2] =
        literal(UINT32_C(0x3f200000), UINT32_C(0x3f200000), UINT32_C(0x3f200000), 0, false);
    code[7].operands[2] = temporary(5, 0, "xyzx");
    return 9;
}

static int separated_blend_scale_graph(USILInstruction code[32]) {
    blend_scale_graph(code);
    code[7] = operation(USIL_OP_IF,
        1,
        temporary(4, 0, "wwww"),
        (DXBCOperand){0},
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[7].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    initialize_register(code + 8, 6);
    code[9] = (USILInstruction){.opcode = USIL_OP_ENDIF};
    initialize_register(code + 10, 3);
    code[11] = operation(USIL_OP_MAD,
        4,
        temporary(3, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        temporary(5, 0, "xyzx"),
        temporary(3, 0, "xyzx"));
    code[12] = operation(USIL_OP_ADD,
        3,
        temporary(1, 112, "xyzw"),
        temporary(3, 0, "xyzx"),
        temporary(1, 0, "xyzx"),
        (DXBCOperand){0});
    code[13].opcode = USIL_OP_RET;
    return 14;
}

static int canonical_sample_graph(USILInstruction code[32]) {
    const int count = packed_sample_graph(code);
    code[2].operands[0] = temporary(0, 112, "xyzw");
    code[3].operands[0] = temporary(0, 112, "xyzw");
    code[3].operands[1] = temporary(0, 0, "xyzx");
    code[4].operands[1] = temporary(4, 0, "xzwx");
    code[4].operands[2] = temporary(0, 0, "xyzx");
    return count;
}

static int fog_blend_scale_graph(USILInstruction code[32]) {
    const int count = buffer_blend_graph(code);
    code[3].operands[2] =
        literal(UINT32_C(0x3f200000), UINT32_C(0x3f200000), UINT32_C(0x3f200000), 0, false);
    code[7].operands[2] = temporary(5, 0, "xyzx");
    return count;
}

static int retained_fog_scale_graph(USILInstruction code[32]) {
    retained_scale_graph(code);
    code[8] = operation(USIL_OP_MUL,
        3,
        temporary(1, 112, "xyzw"),
        temporary(1, 0, "xyzx"),
        literal(UINT32_C(0x3ec00000), UINT32_C(0x3ec00000), UINT32_C(0x3ec00000), 0, false),
        (DXBCOperand){0});
    initialize_register(code + 9, 3);
    code[10] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(3, 0, "wwww"),
        temporary(1, 0, "xyzx"),
        temporary(0, 0, "xyzx"));
    code[11].opcode = USIL_OP_RET;
    return 12;
}

static int selected_normal_sum_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    initialize_register(code + 2, 2);
    code[3] = operation(USIL_OP_MOVC,
        4,
        temporary(3, 224, "xyzw"),
        temporary(2, 0, "wwww"),
        literal(0, UINT32_C(0x3f000000), UINT32_C(0x3f400000), UINT32_C(0x3f000000), false),
        temporary(5, 0, "xxyz"));
    code[4] = operation(USIL_OP_ADD,
        3,
        temporary(0, 112, "xyzw"),
        temporary(4, 0, "yzxy"),
        temporary(3, 0, "yzwy"),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_DP3,
        3,
        temporary(1, 128, "xyzw"),
        temporary(0, 0, "xyzx"),
        temporary(0, 0, "xyzx"),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_RSQ,
        2,
        temporary(1, 128, "xyzw"),
        temporary(1, 0, "wwww"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[7] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(1, 0, "wwww"),
        temporary(0, 0, "xyzx"),
        (DXBCOperand){0});
    code[8].opcode = USIL_OP_RET;
    return 9;
}

static int normal_weight_graph(USILInstruction code[32]) {
    selected_normal_sum_graph(code);
    initialize_register(code + 2, 0);
    DXBCOperand resource = temporary(0, 0, "xyzw");
    resource.type = OPERAND_TYPE_RESOURCE;
    DXBCOperand sampler = temporary(0, 0, "xyzw");
    sampler.type = OPERAND_TYPE_SAMPLER;
    code[3] = operation(
        USIL_OP_SAMPLE, 4, temporary(2, 16, "xyzw"), temporary(4, 0, "xyxx"), resource, sampler);
    strcpy(code[3].resource_dimension, "2d");
    code[4] = operation(USIL_OP_MUL,
        3,
        temporary(2, 16, "xyzw"),
        temporary(2, 0, "xxxx"),
        temporary(4, 0, "wwww"),
        (DXBCOperand){0});
    code[8] = code[7];
    code[7] = code[6];
    code[6] = code[5];
    code[5] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(0, 0, "xyzx"),
        temporary(5, 0, "wwww"),
        temporary(4, 0, "xyzx"));
    code[9].opcode = USIL_OP_RET;
    return 10;
}

static bool normal_weight_match(HLSLEmitterContext *ctx, int index) {
    DXBCOperand weight;
    return hlsl_product_order_normal_weight(ctx, index, &weight);
}

static int direct_normal_weight_graph(USILInstruction code[32]) {
    const int count = normal_weight_graph(code);
    memmove(code + 4, code + 5, (size_t)(count - 5) * sizeof(*code));
    return count - 1;
}

static int light_intensity_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    DXBCOperand resource = temporary(0, 0, "xyzw");
    resource.type = OPERAND_TYPE_RESOURCE;
    DXBCOperand sampler = temporary(0, 0, "xyzw");
    sampler.type = OPERAND_TYPE_SAMPLER;
    code[1] = operation(
        USIL_OP_SAMPLE, 4, temporary(2, 128, "xyzw"), temporary(4, 0, "xyxx"), resource, sampler);
    strcpy(code[1].resource_dimension, "2d");
    code[2] = code[1];
    code[2].operands[0] = temporary(3, 16, "xyzw");
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(2, 128, "xyzw"),
        temporary(2, 0, "wwww"),
        temporary(3, 0, "xxxx"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MUL,
        3,
        temporary(4, 128, "xyzw"),
        temporary(4, 0, "wwww"),
        temporary(2, 0, "wwww"),
        (DXBCOperand){0});
    DXBCOperand color = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 1,
        .index_has_immediate = {true, true},
        .index_values = {0, 1},
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 0}};
    code[5] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(4, 0, "wwww"),
        color,
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_DP3,
        3,
        temporary(1, 128, "xyzw"),
        temporary(0, 0, "xyzx"),
        literal(UINT32_C(0x3e800000), UINT32_C(0x3f000000), UINT32_C(0x3e800000), 0, false),
        (DXBCOperand){0});
    code[7] = operation(USIL_OP_NE,
        3,
        temporary(2, 16, "xyzw"),
        temporary(1, 0, "wwww"),
        literal(0, 0, 0, 0, true),
        (DXBCOperand){0});
    code[8] = operation(USIL_OP_MAX,
        3,
        temporary(2, 32, "xyzw"),
        temporary(1, 0, "wwww"),
        literal(UINT32_C(0x38d1b717), 0, 0, 0, true),
        (DXBCOperand){0});
    code[9] = operation(USIL_OP_DIV,
        3,
        temporary(2, 32, "xyzw"),
        literal(UINT32_C(0x3f800000), 0, 0, 0, true),
        temporary(2, 0, "yyyy"),
        (DXBCOperand){0});
    code[10].opcode = USIL_OP_RET;
    return 11;
}

static bool light_intensity_match(HLSLEmitterContext *ctx, int index) {
    DXBCOperand value;
    return hlsl_product_order_light_intensity(ctx, index, &value);
}

static int canonical_carrier_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 3);
    code[2] = operation(USIL_OP_MOV,
        2,
        temporary(3, 224, "xyzw"),
        literal(0, UINT32_C(0x3f800000), UINT32_C(0x3f000000), UINT32_C(0x3e800000), false),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(4, 112, "xyzw"),
        temporary(3, 0, "yxxy"),
        temporary(4, 0, "xyzx"),
        (DXBCOperand){0});
    code[4].opcode = USIL_OP_RET;
    return 5;
}

static int delayed_fog_scale_graph(USILInstruction code[32]) {
    separated_blend_scale_graph(code);
    initialize_register(code + 12, 6);
    DXBCOperand color = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 1,
        .index_has_immediate = {true, true},
        .index_values = {0, 1},
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 0}};
    code[13] = operation(USIL_OP_ADD,
        3,
        temporary(3, 112, "xyzw"),
        temporary(3, 0, "xyzx"),
        negative(color),
        (DXBCOperand){0});
    code[14] = operation(USIL_OP_MAD,
        4,
        temporary(3, 112, "xyzw"),
        temporary(4, 0, "wwww"),
        temporary(3, 0, "xyzx"),
        color);
    code[15] = operation(USIL_OP_ADD,
        3,
        temporary(1, 112, "xyzw"),
        temporary(1, 0, "xyzx"),
        temporary(3, 0, "xyzx"),
        (DXBCOperand){0});
    code[16].opcode = USIL_OP_RET;
    return 17;
}

static int offset_carrier_graph(USILInstruction code[32]) {
    const int count = canonical_carrier_graph(code);
    code[3].operands[0] = temporary(4, 224, "xyzw");
    code[3].operands[1] = temporary(3, 0, "yyxx");
    code[3].operands[2] = temporary(4, 0, "yyzw");
    return count;
}

static int direct_light_intensity_graph(USILInstruction code[32]) {
    const int count = light_intensity_graph(code);
    memmove(code + 2, code + 4, (size_t)(count - 4) * sizeof(*code));
    return count - 2;
}

static int packed_difference_product_graph(USILInstruction code[32]) {
    const int count = difference_blend_graph(code);
    code[3].operands[0] = temporary(4, 128, "xyzw");
    code[3].operands[1] = temporary(4, 0, "wwww");
    code[3].operands[2] = temporary(4, 0, "zzzz");
    code[5].operands[1] = temporary(4, 0, "wwww");
    return count;
}

static int variable_final_blend_graph(USILInstruction code[32]) {
    const int count = vertex_final_blend_graph(code);
    code[3].operands[0] = temporary(5, 112, "xyzw");
    code[6].operands[2] = temporary(5, 0, "wwww");
    code[7].operands[1] = temporary(5, 0, "xyzx");
    return count;
}

static int vector_color_output_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    initialize_register(code + 2, 0);
    code[3] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(5, 0, "xyzx"),
        literal(UINT32_C(0x3f200000), UINT32_C(0x3f200000), UINT32_C(0x3f200000), 0, false),
        temporary(0, 0, "xyzx"));
    DXBCOperand output = temporary(0, 112, "xyzw");
    output.type = OPERAND_TYPE_OUTPUT;
    code[4] = operation(USIL_OP_MAD,
        4,
        output,
        temporary(4, 0, "xyzx"),
        literal(UINT32_C(0x38d1b717), UINT32_C(0x38d1b717), UINT32_C(0x38d1b717), 0, false),
        temporary(0, 0, "xyzx"));
    code[6].opcode = USIL_OP_RET;
    output.destination_mask = 128;
    code[5] = operation(USIL_OP_MOV,
        2,
        output,
        literal(UINT32_C(0x3f800000), 0, 0, 0, true),
        (DXBCOperand){0},
        (DXBCOperand){0});
    return 7;
}

static int shadow_value_graph(USILInstruction code[32]) {
    USILInstruction base[32] = {0};
    light_intensity_graph(base);
    code[0] = base[0];
    code[1] = operation(USIL_OP_IF,
        1,
        temporary(4, 0, "xxxx"),
        (DXBCOperand){0},
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[1].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    initialize_register(code + 2, 5);
    code[3].opcode = USIL_OP_ELSE;
    initialize_register(code + 4, 5);
    code[5].opcode = USIL_OP_ENDIF;
    DXBCOperand selector = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 2,
        .index_has_immediate = {true, true},
        .index_values = {0, 2},
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 3}};
    code[6] = operation(USIL_OP_DP4,
        3,
        temporary(3, 128, "xyzw"),
        temporary(5, 0, "xyzw"),
        selector,
        (DXBCOperand){0});
    code[6].saturate = true;
    memcpy(code + 7, base + 5, 5 * sizeof(*code));
    code[12].opcode = USIL_OP_RET;
    return 13;
}

static bool shadow_value_match(HLSLEmitterContext *ctx, int index) {
    DXBCOperand value;
    return hlsl_product_order_shadow_value(ctx, index, &value);
}

static int shifted_final_blend_graph(USILInstruction code[32]) {
    const int count = variable_final_blend_graph(code);
    code[3].operands[2] = temporary(5, 0, "yzwy");
    return count;
}

static int packed_shadow_value_graph(USILInstruction code[32]) {
    const int count = shadow_value_graph(code);
    code[6] = operation(USIL_OP_MAD,
        4,
        temporary(0, 16, "xyzw"),
        temporary(4, 0, "xxxx"),
        temporary(4, 0, "yyyy"),
        temporary(4, 0, "zzzz"));
    code[7].operands[0] = temporary(0, 224, "xyzw");
    code[7].operands[2].swizzle[0] = 0;
    code[7].operands[2].swizzle[1] = 0;
    code[7].operands[2].swizzle[2] = 1;
    code[7].operands[2].swizzle[3] = 2;
    code[8].operands[1] = temporary(0, 0, "yzwy");
    return count;
}

static int packed_difference_graph(USILInstruction code[32]) {
    initialize_register(code, 1);
    initialize_register(code + 1, 4);
    initialize_register(code + 2, 6);
    initialize_register(code + 3, 7);
    code[4] = operation(USIL_OP_MAD,
        4,
        temporary(6, 112, "xyzw"),
        negative(temporary(1, 0, "yzwy")),
        temporary(4, 0, "yyyy"),
        temporary(6, 0, "xyzx"));
    code[5] = operation(USIL_OP_MAD,
        4,
        temporary(6, 112, "xyzw"),
        temporary(4, 0, "zzzz"),
        temporary(6, 0, "xyzx"),
        temporary(7, 0, "xyzx"));
    code[6].opcode = USIL_OP_RET;
    return 7;
}

static int transferred_difference_graph(USILInstruction code[32]) {
    const int count = packed_difference_graph(code);
    code[4].operands[2] = temporary(4, 0, "xxxx");
    code[5].operands[0] = temporary(4, 112, "xyzw");
    code[5].operands[1] = temporary(6, 0, "wwww");
    code[5].operands[3] = temporary(4, 0, "yzwy");
    return count;
}

static int fog_coordinate_graph(USILInstruction code[32]) {
    initialize_register(code, 0);
    DXBCOperand input = temporary(0, 0, "zzzz");
    input.type = OPERAND_TYPE_INPUT;
    DXBCOperand projection = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 1,
        .index_has_immediate = {true, true},
        .index_values = {0, 1},
        .swizzle_mode = 2,
        .swizzle = {1, 1, 1, 1}};
    code[1] =
        operation(USIL_OP_DIV, 3, temporary(0, 128, "xyzw"), input, projection, (DXBCOperand){0});
    code[2] = operation(USIL_OP_ADD,
        3,
        temporary(0, 128, "xyzw"),
        negative(temporary(0, 0, "wwww")),
        literal(UINT32_C(0x3f800000), 0, 0, 0, true),
        (DXBCOperand){0});
    for (int lane = 0; lane < 4; ++lane) {
        projection.swizzle[lane] = 2;
    }
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(0, 128, "xyzw"),
        temporary(0, 0, "wwww"),
        projection,
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MAX,
        3,
        temporary(0, 240, "xyzw"),
        temporary(0, 0, "xyzw"),
        literal(0, 0, 0, 0, false),
        (DXBCOperand){0});
    code[5].opcode = USIL_OP_RET;
    return 6;
}

static bool fog_coordinate_match(HLSLEmitterContext *ctx, int index) {
    DXBCOperand value;
    return hlsl_product_order_fog_coordinate(ctx, index, &value);
}

static int temporary_half_blend_graph(USILInstruction code[32]) {
    const int count = half_blend_graph(code);
    code[2].operands[1] = temporary(5, 0, "xyzx");
    code[3].operands[1] = temporary(5, 0, "xyzx");
    code[3].operands[2] =
        literal(UINT32_C(0x3f000000), UINT32_C(0x3f000000), UINT32_C(0x3f000000), 0, false);
    return count;
}

static int vector_normal_graph(USILInstruction code[32]) {
    initialize_register(code, 0);
    initialize_register(code + 1, 1);
    code[2] = operation(USIL_OP_RSQ,
        2,
        temporary(2, 240, "xyzw"),
        temporary(1, 0, "xyzw"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(0, 240, "xyzw"),
        temporary(0, 0, "xyzw"),
        temporary(2, 0, "xyzw"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MAX,
        3,
        temporary(0, 240, "xyzw"),
        temporary(0, 0, "xyzw"),
        literal(0, 0, 0, 0, false),
        (DXBCOperand){0});
    code[5].opcode = USIL_OP_RET;
    return 6;
}

static int product_input_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    DXBCOperand scale = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .rel_offset0 = 1,
        .index_has_immediate = {true, true},
        .index_values = {0, 1},
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 3}};
    const DXBCOperand unit = literal(UINT32_C(0x3f800000),
        UINT32_C(0x3f800000),
        UINT32_C(0x3f800000),
        UINT32_C(0x3f800000),
        false);
    code[1] = operation(USIL_OP_MUL,
        3,
        temporary(0, 240, "xyzw"),
        temporary(4, 0, "xyzw"),
        scale,
        (DXBCOperand){0});
    code[2] =
        operation(USIL_OP_MAD, 4, temporary(1, 240, "xyzw"), temporary(4, 0, "xyzw"), scale, unit);
    code[3] = operation(
        USIL_OP_DIV, 3, temporary(1, 240, "xyzw"), unit, temporary(1, 0, "xyzw"), (DXBCOperand){0});
    code[4].opcode = USIL_OP_RET;
    return 5;
}

static bool product_input_match(HLSLEmitterContext *ctx, int index) {
    DXBCOperand value;
    return hlsl_product_order_product_input(ctx, index, &value);
}

static int light_scale_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    code[2] = operation(USIL_OP_MAD,
        4,
        temporary(1, 128, "xyzw"),
        temporary(5, 0, "wwww"),
        literal(UINT32_C(0x3f400000), 0, 0, 0, true),
        literal(UINT32_C(0x3e800000), 0, 0, 0, true));
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(5, 16, "xyzw"),
        temporary(4, 0, "yyyy"),
        temporary(5, 0, "xxxx"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(5, 0, "xxxx"),
        temporary(4, 0, "xyzx"),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(1, 0, "wwww"),
        temporary(0, 0, "xyzx"),
        (DXBCOperand){0});
    code[6].opcode = USIL_OP_RET;
    return 7;
}

static int phi_shadow_value_graph(USILInstruction code[32]) {
    const int count = packed_shadow_value_graph(code);
    code[2] = operation(USIL_OP_MOV,
        2,
        temporary(5, 64, "xyzw"),
        literal(UINT32_C(0x3e800000), 0, 0, 0, true),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MOV,
        2,
        temporary(5, 64, "xyzw"),
        literal(UINT32_C(0x3f800000), 0, 0, 0, true),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[6].operands[3] = temporary(5, 0, "zzzz");
    return count;
}

static int saturated_dot_minimum_graph(USILInstruction code[32]) {
    const int count = merged_minimum_graph(code);
    code[8] = operation(USIL_OP_DP3,
        3,
        temporary(1, 64, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(5, 0, "xyzx"),
        (DXBCOperand){0});
    code[8].saturate = true;
    return count;
}

static int terminal_scale_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    initialize_register(code + 2, 2);
    initialize_register(code + 3, 1);
    code[4] = operation(USIL_OP_MUL,
        3,
        temporary(1, 112, "xyzw"),
        temporary(1, 0, "yzwy"),
        literal(UINT32_C(0x3f200000), UINT32_C(0x3f200000), UINT32_C(0x3f200000), 0, false),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_MAX,
        3,
        temporary(2, 112, "xyzw"),
        temporary(2, 0, "xyzx"),
        literal(0, 0, 0, 0, false),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(5, 0, "wwww"),
        temporary(2, 0, "xyzx"));
    code[7] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(1, 0, "xyzx"),
        temporary(5, 0, "xyzx"),
        temporary(0, 0, "xyzx"));
    code[8].opcode = USIL_OP_RET;
    return 9;
}

static int contiguous_carrier_pair_graph(USILInstruction code[32]) {
    const int count = carrier_graph(code);
    code[3].operands[0] = temporary(4, 112, "xyzw");
    code[3].operands[1] = temporary(5, 0, "yxxy");
    code[3].operands[2] = temporary(4, 0, "xyzx");
    code[4].operands[0] = temporary(4, 112, "xyzw");
    code[4].operands[1] = temporary(5, 0, "xzwx");
    code[4].operands[2] = temporary(4, 0, "xyzx");
    return count;
}

static int fog_final_blend_graph(USILInstruction code[32]) {
    initialize_register(code, 4);
    initialize_register(code + 1, 5);
    initialize_register(code + 2, 2);
    code[3] = operation(USIL_OP_MUL,
        3,
        temporary(2, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(2, 0, "xyzx"),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_MAX,
        3,
        temporary(1, 112, "xyzw"),
        temporary(5, 0, "xyzx"),
        literal(0, 0, 0, 0, false),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(5, 0, "xyzx"),
        temporary(4, 0, "wwww"),
        temporary(1, 0, "xyzx"));
    code[6] = operation(USIL_OP_MUL,
        3,
        temporary(1, 112, "xyzw"),
        temporary(2, 0, "xyzx"),
        literal(UINT32_C(0x3f200000), UINT32_C(0x3f200000), UINT32_C(0x3f200000), 0, false),
        (DXBCOperand){0});
    USILInstruction fog[32] = {0};
    fog_coordinate_graph(fog);
    memcpy(code + 7, fog + 1, 4 * sizeof(*code));
    code[10].operands[0] = temporary(0, 128, "xyzw");
    code[11] = operation(USIL_OP_MAD,
        4,
        temporary(0, 128, "xyzw"),
        temporary(0, 0, "wwww"),
        literal(UINT32_C(0x3f400000), 0, 0, 0, true),
        literal(UINT32_C(0x3e000000), 0, 0, 0, true));
    code[11].saturate = true;
    code[12] = operation(USIL_OP_MAD,
        4,
        temporary(0, 112, "xyzw"),
        temporary(0, 0, "wwww"),
        temporary(1, 0, "xyzx"),
        temporary(0, 0, "xyzx"));
    code[13].opcode = USIL_OP_RET;
    return 14;
}

static int shifted_fog_final_blend_graph(USILInstruction code[32]) {
    const int count = fog_final_blend_graph(code);
    code[3].operands[2] = temporary(2, 0, "yzwy");
    return count;
}

static int literal_fog_final_blend_graph(USILInstruction code[32]) {
    const int count = fog_final_blend_graph(code);
    code[3].operands[2] =
        literal(UINT32_C(0x3f200000), UINT32_C(0x3f200000), UINT32_C(0x3f200000), 0, false);
    code[6].operands[1] = temporary(5, 0, "xyzx");
    code[6].operands[2] = temporary(2, 0, "xyzx");
    return count;
}

static int masked_derivative_graph(USILInstruction code[32]) {
    initialize_register(code, 0);
    initialize_register(code + 1, 2);
    initialize_register(code + 2, 3);
    initialize_register(code + 3, 4);
    code[4] = operation(USIL_OP_AND,
        3,
        temporary(0, 48, "xyzw"),
        temporary(0, 0, "xyxx"),
        temporary(2, 0, "zzzz"),
        (DXBCOperand){0});
    code[5] = operation(USIL_OP_ADD,
        3,
        temporary(0, 128, "xyzw"),
        temporary(0, 0, "yyyy"),
        literal(0xbe800000, 0, 0, 0, true),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_DERIV_RTX_COARSE,
        2,
        temporary(1, 16, "xyzw"),
        temporary(0, 0, "yyyy"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[7] = operation(USIL_OP_DERIV_RTY_COARSE,
        2,
        temporary(0, 32, "xyzw"),
        temporary(0, 0, "yyyy"),
        (DXBCOperand){0},
        (DXBCOperand){0});
    code[8] = operation(USIL_OP_ADD,
        3,
        temporary(0, 32, "xyzw"),
        absolute(temporary(1, 0, "xxxx")),
        absolute(temporary(0, 0, "yyyy")),
        (DXBCOperand){0});
    code[9] = operation(USIL_OP_MUL,
        3,
        temporary(3, 112, "xyzw"),
        temporary(3, 0, "xyzx"),
        temporary(0, 0, "yyyy"),
        (DXBCOperand){0});
    code[10] = operation(USIL_OP_MAD,
        4,
        temporary(3, 112, "xyzw"),
        temporary(4, 0, "xyzx"),
        temporary(4, 0, "xyzx"),
        temporary(3, 0, "xyzx"));
    code[11] = operation(USIL_OP_MUL,
        3,
        temporary(0, 112, "xyzw"),
        temporary(0, 0, "xxxx"),
        temporary(3, 0, "xyzx"),
        (DXBCOperand){0});
    code[12].opcode = USIL_OP_RET;
    return 13;
}

static bool masked_derivative_rejected(USILProgram *graph) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(graph);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    DXBCOperand value = {.register_index = 123};
    DXBCOperand mask = {.register_index = 124};
    CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask) && value.register_index == 123 &&
          mask.register_index == 124);
    test_hlsl_analysis_destroy(ctx);
    return true;
}

static bool check_masked_derivative(const USILProgram *parsed) {
    USILInstruction code[32] = {0};
    USILProgram graph = *parsed;
    graph.instructions = code;
    graph.instruction_count = masked_derivative_graph(code);
    graph.instruction_alloc = 32;
    graph.temp_count = 8;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&graph);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    DXBCOperand value = {.register_index = 123};
    DXBCOperand mask = {.register_index = 124};
    CHECK(!hlsl_scalar_lifetime_mask(NULL, 10, &value, &mask));
    CHECK(!hlsl_scalar_lifetime_mask(ctx, -1, &value, &mask));
    CHECK(!hlsl_scalar_lifetime_mask(ctx, graph.instruction_count, &value, &mask));
    CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, NULL, &mask));
    CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, &value, NULL));
    CHECK(value.register_index == 123 && mask.register_index == 124);
    CHECK(hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask));
    CHECK(value.register_index == 0 && value.destination_mask == 16 && mask.register_index == 2 &&
          mask.destination_mask == 64);
    ctx->use_uint_temps = false;
    CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask));
    ctx->use_uint_temps = true;
    for (int node = 4; node <= 11; ++node) {
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask));
        ctx->skip_instruction[node] = false;
        code[node].precise_mask = 1;
        CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask));
        code[node].precise_mask = 0;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask));
        ctx->cfg.instruction_block[node] = block;
    }
    const int checked[] = {4, 5, 6, 7, 10, 11};
    for (unsigned entry = 0; entry < sizeof(checked) / sizeof(*checked); ++entry) {
        USILInstruction *node = code + checked[entry];
        node->saturate = true;
        CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask));
        node->saturate = false;
        for (int operand = 0; operand < node->operand_count; ++operand) {
            node->operands[operand].min_precision = 1;
            CHECK(!hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask));
            node->operands[operand].min_precision = 0;
        }
    }
    CHECK(hlsl_scalar_lifetime_mask(ctx, 10, &value, &mask));
    test_hlsl_analysis_destroy(ctx);

    /* Rebuild SSA for each changed identity or intervening write. */
    const int changed_nodes[] = {4, 5, 6, 7, 9, 10, 11, 11};
    const int changed_operands[] = {2, 1, 1, 1, 0, 0, 1, 2};
    const DXBCOperand replacements[] = {temporary(2, 0, "xyzw"),
        temporary(0, 0, "xxxx"),
        temporary(0, 0, "xxxx"),
        temporary(0, 0, "xxxx"),
        temporary(2, 112, "xyzw"),
        temporary(2, 112, "xyzw"),
        temporary(0, 0, "yyyy"),
        temporary(4, 0, "xyzx")};
    for (unsigned entry = 0; entry < sizeof(changed_nodes) / sizeof(*changed_nodes); ++entry) {
        DXBCOperand *operand = &code[changed_nodes[entry]].operands[changed_operands[entry]];
        const DXBCOperand saved = *operand;
        *operand = replacements[entry];
        CHECK(masked_derivative_rejected(&graph));
        *operand = saved;
    }
    const USILInstruction initialized = code[1];
    code[1].operands[0] = temporary(6, 240, "xyzw");
    CHECK(masked_derivative_rejected(&graph));
    code[1] = initialized;
    for (unsigned readable = 0; readable < 2; ++readable) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = readable ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        StringBuilder repeated;
        sb_init(&source);
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&graph, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "r0.x = r0.x | (r0.x & r2.z);"));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        CHECK(hlsl_emit_with_options(&graph, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    return true;
}

static bool check_packed_product_difference(const USILProgram *parsed) {
    USILInstruction code[32] = {0};
    initialize_register(code, 1);
    initialize_register(code + 1, 4);
    code[2] = operation(USIL_OP_MUL,
        3,
        temporary(5, 112, "xyzw"),
        temporary(1, 0, "xzwx"),
        temporary(4, 0, "yzwy"),
        (DXBCOperand){0});
    code[3] = operation(USIL_OP_MAD,
        4,
        temporary(1, 112, "xyzw"),
        negative(temporary(4, 0, "yzwy")),
        temporary(1, 0, "xzwx"),
        temporary(1, 0, "xzwx"));
    code[4] = operation(USIL_OP_MAD,
        4,
        temporary(1, 112, "xyzw"),
        temporary(4, 0, "xxxx"),
        temporary(1, 0, "xyzx"),
        temporary(5, 0, "xyzx"));
    code[5].opcode = USIL_OP_RET;
    USILProgram graph = *parsed;
    graph.instructions = code;
    graph.instruction_count = 6;
    graph.instruction_alloc = 32;
    graph.temp_count = 8;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&graph);
    CHECK(ctx && hlsl_product_order_explicit_blend(ctx, 3));
    for (int node = 2; node <= 4; ++node) {
        code[node].saturate = true;
        CHECK(!hlsl_product_order_explicit_blend(ctx, 3));
        code[node].saturate = false;
        code[node].precise_mask = 1;
        CHECK(!hlsl_product_order_explicit_blend(ctx, 3));
        code[node].precise_mask = 0;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_product_order_explicit_blend(ctx, 3));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_product_order_explicit_blend(ctx, 3));
        ctx->cfg.instruction_block[node] = block;
    }
    test_hlsl_analysis_destroy(ctx);
    const int changed_nodes[] = {2, 2, 3, 3, 4, 4};
    const int changed_operands[] = {1, 2, 2, 3, 1, 3};
    for (unsigned entry = 0; entry < sizeof(changed_nodes) / sizeof(*changed_nodes); ++entry) {
        DXBCOperand *operand = &code[changed_nodes[entry]].operands[changed_operands[entry]];
        const DXBCOperand saved = *operand;
        *operand = temporary(6, 0, "xyzx");
        ctx = test_hlsl_analysis_create(&graph);
        CHECK(ctx && !hlsl_product_order_explicit_blend(ctx, 3));
        test_hlsl_analysis_destroy(ctx);
        *operand = saved;
    }
    for (unsigned readable = 0; readable < 2; ++readable) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = readable ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&graph, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "mad(-r4.yzw, r1.xzw, r1.xzw)"));
        sb_free(&source);
    }
    return true;
}

static int lighting_weight_graph(USILInstruction code[32]) {
    initialize_register(code, 0);
    initialize_register(code + 1, 1);
    initialize_register(code + 2, 5);
    code[3] = operation(USIL_OP_AND,
        3,
        temporary(6, 16, "xyzw"),
        temporary(5, 0, "xxxx"),
        literal(UINT32_MAX, 0, 0, 0, true),
        (DXBCOperand){0});
    code[4] = operation(USIL_OP_DP4,
        3,
        temporary(1, 128, "xyzw"),
        temporary(5, 0, "xyzw"),
        temporary(5, 0, "xyzw"),
        (DXBCOperand){0});
    code[4].saturate = true;
    code[5] = operation(USIL_OP_MIN,
        3,
        temporary(2, 112, "xyzw"),
        temporary(5, 0, "xyzx"),
        literal(0x3f800000, 0x3f800000, 0x3f800000, 0, false),
        (DXBCOperand){0});
    code[6] = operation(USIL_OP_DP3,
        3,
        temporary(1, 16, "xyzw"),
        temporary(0, 0, "xyzx"),
        temporary(1, 0, "xyzx"),
        (DXBCOperand){0});
    code[7] = operation(USIL_OP_MAX,
        3,
        temporary(1, 32, "xyzw"),
        temporary(1, 0, "wwww"),
        literal(0x3f000000, 0, 0, 0, true),
        (DXBCOperand){0});
    code[8] = operation(USIL_OP_MAD,
        4,
        temporary(1, 16, "xyzw"),
        temporary(1, 0, "xxxx"),
        literal(0x3f000000, 0, 0, 0, true),
        literal(0x3f000000, 0, 0, 0, true));
    code[9] = operation(USIL_OP_ADD,
        3,
        temporary(1, 16, "xyzw"),
        negative(temporary(1, 0, "xxxx")),
        literal(0x3f400000, 0, 0, 0, true),
        (DXBCOperand){0});
    code[10] = operation(USIL_OP_MUL,
        3,
        temporary(1, 16, "xyzw"),
        temporary(1, 0, "xxxx"),
        literal(0x40800000, 0, 0, 0, true),
        (DXBCOperand){0});
    code[10].saturate = true;
    code[11] = operation(USIL_OP_MAD,
        4,
        temporary(2, 128, "xyzw"),
        temporary(1, 0, "xxxx"),
        literal(0xc0000000, 0, 0, 0, true),
        literal(0x40400000, 0, 0, 0, true));
    code[12] = operation(USIL_OP_MUL,
        3,
        temporary(1, 16, "xyzw"),
        temporary(1, 0, "xxxx"),
        temporary(1, 0, "xxxx"),
        (DXBCOperand){0});
    code[13] = operation(USIL_OP_MUL,
        3,
        temporary(1, 240, "xyzw"),
        temporary(1, 0, "xyyy"),
        temporary(2, 0, "wxyz"),
        (DXBCOperand){0});
    code[14] = operation(USIL_OP_MAD,
        4,
        temporary(2, 112, "xyzw"),
        temporary(2, 0, "xyzx"),
        literal(0x3f000000, 0x3f000000, 0x3f000000, 0, false),
        negative(temporary(1, 0, "yzwy")));
    code[15] = operation(USIL_OP_MAD,
        4,
        temporary(1, 112, "xyzw"),
        temporary(1, 0, "xxxx"),
        temporary(2, 0, "xyzx"),
        temporary(1, 0, "yzwy"));
    code[16].opcode = USIL_OP_RET;
    return 17;
}

static bool check_lighting_weight(const USILProgram *parsed, bool clamped) {
    USILInstruction code[32] = {0};
    USILProgram graph = *parsed;
    graph.instructions = code;
    graph.instruction_count = lighting_weight_graph(code);
    if (clamped) {
        memmove(code + 8, code + 7, 10 * sizeof(*code));
        ++graph.instruction_count;
        code[4] = operation(USIL_OP_MAD,
            4,
            temporary(1, 128, "xyzw"),
            temporary(5, 0, "xxxx"),
            temporary(5, 0, "yyyy"),
            temporary(5, 0, "zzzz"));
        code[7] = operation(USIL_OP_MIN,
            3,
            temporary(1, 32, "xyzw"),
            temporary(1, 0, "wwww"),
            literal(0x3f800000, 0, 0, 0, true),
            (DXBCOperand){0});
        code[8].operands[1] = temporary(1, 0, "yyyy");
    }
    const int clamp = clamped ? 8 : 7;
    const int tail = clamp + 4;
    graph.instruction_alloc = 32;
    graph.temp_count = 8;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&graph);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    DXBCOperand value = {.register_index = 123};
    CHECK(!hlsl_product_order_lighting_weight(NULL, clamp, &value));
    CHECK(!hlsl_product_order_lighting_weight(ctx, -1, &value));
    CHECK(!hlsl_product_order_lighting_weight(ctx, graph.instruction_count, &value));
    CHECK(!hlsl_product_order_lighting_weight(ctx, clamp, NULL));
    CHECK(value.register_index == 123);
    CHECK(hlsl_product_order_lighting_weight(ctx, clamp, &value) && value.register_index == 1 &&
          value.destination_mask == 32);
    CHECK(hlsl_product_order_lighting_weight(ctx, tail, &value) && value.register_index == 2 &&
          value.destination_mask == 240);
    for (int selected = clamp; selected <= tail; selected += 4) {
        ctx->use_uint_temps = false;
        CHECK(!hlsl_product_order_lighting_weight(ctx, selected, &value));
        ctx->use_uint_temps = true;
        for (int node = 4; node <= clamp + 8; ++node) {
            code[node].precise_mask = 1;
            CHECK(!hlsl_product_order_lighting_weight(ctx, selected, &value));
            code[node].precise_mask = 0;
            code[node].saturate = !code[node].saturate;
            CHECK(!hlsl_product_order_lighting_weight(ctx, selected, &value));
            code[node].saturate = !code[node].saturate;
            ctx->skip_instruction[node] = true;
            CHECK(!hlsl_product_order_lighting_weight(ctx, selected, &value));
            ctx->skip_instruction[node] = false;
            const int block = ctx->cfg.instruction_block[node];
            ctx->cfg.instruction_block[node] = -1;
            CHECK(!hlsl_product_order_lighting_weight(ctx, selected, &value));
            ctx->cfg.instruction_block[node] = block;
            code[node].operands[0].min_precision = 1;
            CHECK(!hlsl_product_order_lighting_weight(ctx, selected, &value));
            code[node].operands[0].min_precision = 0;
        }
    }
    test_hlsl_analysis_destroy(ctx);
    const int changed_nodes[] = {7, 8, 9, 10, 11, 12, 13, 13, 14, 14, 15, 15, 15};
    const int changed_operands[] = {1, 1, 1, 1, 1, 2, 1, 2, 1, 3, 1, 2, 3};
    for (unsigned entry = 0; entry < sizeof(changed_nodes) / sizeof(*changed_nodes); ++entry) {
        DXBCOperand *operand =
            &code[changed_nodes[entry] + (clamped ? 1 : 0)].operands[changed_operands[entry]];
        const DXBCOperand saved = *operand;
        *operand = temporary(5, 0, "xyzw");
        ctx = test_hlsl_analysis_create(&graph);
        CHECK(ctx);
        ctx->use_uint_temps = true;
        value.register_index = 123;
        CHECK(
            !hlsl_product_order_lighting_weight(ctx, clamp, &value) && value.register_index == 123);
        CHECK(
            !hlsl_product_order_lighting_weight(ctx, tail, &value) && value.register_index == 123);
        test_hlsl_analysis_destroy(ctx);
        *operand = saved;
    }
    for (unsigned readable = 0; readable < 2; ++readable) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = readable ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&graph, &source, NULL, NULL, NULL, &options));
        CHECK(
            strstr(source.buf, "{ r1.y = r1.y + 1u; }") && strstr(source.buf, "{ r2 = r2 + 1u; }"));
        sb_free(&source);
    }
    return true;
}

static bool check_graphs(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_serial_product_sm%u.dxbc.b64",
        DXBC_COLOR_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    CHECK(check_masked_derivative(&fixture.program));
    CHECK(check_packed_product_difference(&fixture.program));
    CHECK(check_lighting_weight(&fixture.program, false));
    CHECK(check_lighting_weight(&fixture.program, true));
    /* These hand-authored IR graphs exercise recognizers with a parsed stage
     * contract. They are not counted as native compiler roundtrip evidence. */
    const GraphCase cases[] = {{hlsl_product_order_reverses_response_clamp, response_graph, 13, 12},
        {hlsl_mixed_product_matches, mixed_graph, 3, 3},
        {hlsl_product_order_preserves_shared, interval_graph, 2, 4},
        {hlsl_product_order_reverses_color_carrier, carrier_graph, 3, 4},
        {lifetime_match, lifetime_graph, 4, 6},
        {hlsl_product_order_reverses_packed_sample, packed_sample_graph, 4, 4},
        {hlsl_product_order_reverses_merged_minimum, merged_minimum_graph, 10, 10},
        {hlsl_product_order_fences_retained_scale, retained_scale_graph, 4, 7},
        {hlsl_product_order_reverses_merged_minimum, in_place_minimum_graph, 10, 10},
        {hlsl_product_order_reverses_buffer_blend_product, buffer_blend_graph, 3, 7},
        {hlsl_product_order_reverses_merged_minimum, sampled_minimum_graph, 6, 6},
        {hlsl_product_order_fences_half_blend, half_blend_graph, 3, 5},
        {hlsl_product_order_reverses_packed_blend_product, packed_blend_graph, 5, 7},
        {hlsl_product_order_fences_normal_blend, normal_blend_graph, 5, 6},
        {lifetime_match, retained_sample_graph, 3, 6},
        {hlsl_product_order_reverses_merged_minimum, direct_sample_minimum_graph, 6, 6},
        {hlsl_product_order_reverses_buffer_blend_product, vertex_buffer_blend_graph, 3, 5},
        {hlsl_product_order_reverses_final_blend, vertex_final_blend_graph, 3, 7},
        {hlsl_product_order_reverses_light_product, light_product_graph, 3, 3},
        {hlsl_packed_complement_matches, interval_complement_graph, 1, 1},
        {hlsl_product_order_reverses_merged_minimum, dominating_sample_minimum_graph, 9, 9},
        {hlsl_product_order_reverses_merged_minimum, packed_sample_minimum_graph, 6, 6},
        {hlsl_serial_product_fence, serial_root_graph, 1, 2},
        {lifetime_match, complement_blend_graph, 1, 1},
        {lifetime_match, sampled_alpha_graph, 3, 9},
        {hlsl_product_order_fences_difference_blend, difference_blend_graph, 2, 4},
        {hlsl_product_order_fences_blend_scale, blend_scale_graph, 3, 7},
        {hlsl_product_order_fences_blend_scale, separated_blend_scale_graph, 3, 12},
        {hlsl_product_order_reverses_packed_sample, canonical_sample_graph, 4, 4},
        {hlsl_product_order_fences_blend_scale, fog_blend_scale_graph, 3, 9},
        {hlsl_product_order_fences_retained_scale, retained_fog_scale_graph, 4, 8},
        {hlsl_product_order_reverses_selected_normal_sum, selected_normal_sum_graph, 4, 5},
        {normal_weight_match, normal_weight_graph, 4, 6},
        {normal_weight_match, direct_normal_weight_graph, 3, 5},
        {light_intensity_match, light_intensity_graph, 4, 3},
        {hlsl_product_order_reverses_color_carrier, canonical_carrier_graph, 3, 3},
        {hlsl_product_order_fences_blend_scale, delayed_fog_scale_graph, 3, 13},
        {hlsl_product_order_reverses_color_carrier, offset_carrier_graph, 3, 3},
        {light_intensity_match, direct_light_intensity_graph, 2, 2},
        {hlsl_product_order_reverses_difference_product, packed_difference_product_graph, 3, 5},
        {hlsl_product_order_reverses_final_blend, variable_final_blend_graph, 3, 7},
        {hlsl_product_order_preserves_color_output, vector_color_output_graph, 4, 4},
        {shadow_value_match, shadow_value_graph, 6, 8},
        {hlsl_product_order_reverses_final_blend, shifted_final_blend_graph, 3, 7},
        {shadow_value_match, packed_shadow_value_graph, 6, 8},
        {hlsl_product_order_explicit_blend, packed_difference_graph, 4, 4},
        {hlsl_product_order_explicit_blend, transferred_difference_graph, 4, 4},
        {fog_coordinate_match, fog_coordinate_graph, 3, 2},
        {hlsl_product_order_fences_half_blend, temporary_half_blend_graph, 3, 5},
        {hlsl_product_order_fences_vector_normal, vector_normal_graph, 4, 3},
        {product_input_match, product_input_graph, 1, 2},
        {hlsl_product_order_reverses_light_scale, light_scale_graph, 3, 4},
        {shadow_value_match, phi_shadow_value_graph, 6, 8},
        {hlsl_product_order_reverses_merged_minimum, saturated_dot_minimum_graph, 10, 10},
        {hlsl_product_order_fences_retained_scale, terminal_scale_graph, 4, 7},
        {hlsl_product_order_reverses_color_carrier, contiguous_carrier_pair_graph, 3, 3},
        {hlsl_product_order_reverses_color_carrier, contiguous_carrier_pair_graph, 4, 4},
        {hlsl_product_order_reverses_final_blend, fog_final_blend_graph, 3, 12},
        {hlsl_product_order_reverses_final_blend, shifted_fog_final_blend_graph, 3, 12},
        {hlsl_product_order_fences_blend_scale, literal_fog_final_blend_graph, 3, 12},
        {hlsl_product_order_reverses_final_blend, literal_fog_final_blend_graph, 6, 12}};
    for (unsigned kind = 0; kind < sizeof(cases) / sizeof(*cases); ++kind) {
        const GraphCase *test = cases + kind;
        USILInstruction code[32] = {0};
        USILProgram graph = fixture.program;
        graph.instructions = code;
        graph.instruction_count = test->build(code);
        graph.instruction_alloc = 32;
        graph.temp_count = 8;
        USILConstantBuffer buffer = {.reg_idx = 0, .size = 4};
        graph.cbuffers = &buffer;
        graph.cbuffer_count = graph.cbuffer_alloc = 1;
        HLSLEmitterContext *ctx = test_hlsl_analysis_create(&graph);
        CHECK(ctx);
        ctx->use_uint_temps = true;
        if (!test->matches(ctx, test->selected)) {
            fprintf(stderr, "Graph case %u, shader model %u did not match\n", kind, model);
        }
        CHECK(ctx && test->matches(ctx, test->selected));
        if (kind == 11) {
            buffer.dynamic_indexed = true;
            CHECK(test->matches(ctx, test->selected));
            buffer.dynamic_indexed = false;
        }
        if (kind == 34) {
            DXBCOperand value = {.register_index = 123};
            CHECK(!hlsl_product_order_light_intensity(ctx, -1, &value) &&
                  value.register_index == 123);
            CHECK(!hlsl_product_order_light_intensity(ctx, test->selected, NULL));
            CHECK(hlsl_product_order_light_intensity(ctx, test->selected, &value) &&
                  value.register_index == 4 && value.destination_mask == 128);
            buffer.size = 0;
            CHECK(!test->matches(ctx, test->selected));
            buffer.size = 4;
        }
        if (kind == 42) {
            DXBCOperand value = {.register_index = 123};
            CHECK(!hlsl_product_order_shadow_value(ctx, -1, &value) && value.register_index == 123);
            CHECK(!hlsl_product_order_shadow_value(ctx, test->selected, NULL));
            CHECK(hlsl_product_order_shadow_value(ctx, test->selected, &value) &&
                  value.register_index == 3 && value.destination_mask == 128);
            buffer.size = 0;
            CHECK(!test->matches(ctx, test->selected));
            buffer.size = 4;
        }
        if (kind == 47) {
            DXBCOperand value = {.register_index = 123};
            CHECK(
                !hlsl_product_order_fog_coordinate(ctx, -1, &value) && value.register_index == 123);
            CHECK(!hlsl_product_order_fog_coordinate(ctx, test->selected, NULL));
            CHECK(hlsl_product_order_fog_coordinate(ctx, test->selected, &value) &&
                  value.register_index == 0 && value.destination_mask == 128);
            buffer.size = 1;
            CHECK(!test->matches(ctx, test->selected));
            buffer.size = 4;
        }
        if (kind == 50) {
            DXBCOperand value = {.register_index = 123};
            CHECK(
                !hlsl_product_order_product_input(ctx, -1, &value) && value.register_index == 123);
            CHECK(!hlsl_product_order_product_input(ctx, test->selected, NULL));
            CHECK(hlsl_product_order_product_input(ctx, test->selected, &value) &&
                  value.register_index == 4 && value.destination_mask == 240);
            const DXBCOperand saved_sum = code[2].operands[0];
            const DXBCOperand saved_divisor = code[3].operands[2];
            code[2].operands[0] = temporary(4, 240, "xyzw");
            code[3].operands[2] = temporary(4, 0, "xyzw");
            HLSLEmitterContext *overwritten = test_hlsl_analysis_create(&graph);
            CHECK(overwritten);
            overwritten->use_uint_temps = true;
            value.register_index = 123;
            CHECK(!hlsl_product_order_product_input(overwritten, test->selected, &value) &&
                  value.register_index == 123);
            test_hlsl_analysis_destroy(overwritten);
            code[2].operands[0] = saved_sum;
            code[3].operands[2] = saved_divisor;
            buffer.size = 0;
            CHECK(!test->matches(ctx, test->selected));
            buffer.size = 4;
        }
        if (kind == 48) {
            const DXBCOperand saved_half = code[3].operands[0];
            const DXBCOperand saved_input = code[5].operands[1];
            code[3].operands[0] = temporary(5, 112, "xyzw");
            code[5].operands[1] = temporary(5, 0, "xyzx");
            HLSLEmitterContext *in_place = test_hlsl_analysis_create(&graph);
            CHECK(in_place);
            in_place->use_uint_temps = true;
            CHECK(test->matches(in_place, test->selected));
            test_hlsl_analysis_destroy(in_place);
            const DXBCOperand saved_full_input = code[2].operands[1];
            code[2].operands[1] = temporary(5, 0, "zyxx");
            HLSLEmitterContext *different_color = test_hlsl_analysis_create(&graph);
            CHECK(different_color);
            different_color->use_uint_temps = true;
            CHECK(!test->matches(different_color, test->selected));
            test_hlsl_analysis_destroy(different_color);
            code[2].operands[1] = saved_full_input;
            code[3].operands[0] = saved_half;
            code[5].operands[1] = saved_input;
        }
        if (kind == 52) {
            const DXBCOperand saved_input = code[4].operands[0];
            code[4].operands[0] = temporary(6, 64, "xyzw");
            HLSLEmitterContext *undefined_edge = test_hlsl_analysis_create(&graph);
            CHECK(undefined_edge);
            undefined_edge->use_uint_temps = true;
            CHECK(!test->matches(undefined_edge, test->selected));
            test_hlsl_analysis_destroy(undefined_edge);
            code[4].operands[0] = saved_input;
        }
        if (kind == 4) {
            DXBCOperand preserved = {.register_index = 123};
            CHECK(!hlsl_scalar_lifetime_fence(ctx, -1, &preserved) &&
                  preserved.register_index == 123);
            CHECK(!hlsl_scalar_lifetime_fence(ctx, test->selected, NULL));
            CHECK(hlsl_scalar_lifetime_fence(ctx, test->selected, &preserved) &&
                  preserved.register_index == 6 && preserved.destination_mask == 128);
            ctx->use_uint_temps = false;
            CHECK(!test->matches(ctx, test->selected));
            ctx->use_uint_temps = true;
        }
        CHECK(!test->matches(NULL, test->selected) && !test->matches(ctx, -1) &&
              !test->matches(ctx, graph.instruction_count));
        USILInstruction *instruction = code + test->selected;
        instruction->precise_mask = 1;
        CHECK(!test->matches(ctx, test->selected));
        instruction->precise_mask = 0;
        const bool saturated = instruction->saturate;
        instruction->saturate = !saturated;
        CHECK(!test->matches(ctx, test->selected));
        instruction->saturate = saturated;
        ctx->skip_instruction[test->selected] = true;
        CHECK(!test->matches(ctx, test->selected));
        ctx->skip_instruction[test->selected] = false;
        const int block = ctx->cfg.instruction_block[test->selected];
        ctx->cfg.instruction_block[test->selected] = -1;
        CHECK(!test->matches(ctx, test->selected));
        ctx->cfg.instruction_block[test->selected] = block;
        CHECK(test->matches(ctx, test->selected));
        const int literal_instruction[] = {13,
            3,
            7,
            2,
            6,
            -1,
            -1,
            4,
            -1,
            7,
            -1,
            3,
            -1,
            -1,
            3,
            -1,
            8,
            6,
            -1,
            1,
            -1,
            -1,
            -1,
            1,
            3,
            2,
            3,
            3,
            -1,
            3,
            4,
            3,
            -1,
            -1,
            6,
            2,
            3,
            2,
            4,
            2,
            7,
            4,
            8,
            7,
            8,
            -1,
            -1,
            2,
            3,
            4,
            2,
            2,
            8,
            -1,
            4,
            2,
            2,
            6,
            6,
            3,
            3};
        const int literal_operand[] = {2,
            2,
            1,
            1,
            2,
            -1,
            -1,
            2,
            -1,
            2,
            -1,
            1,
            -1,
            -1,
            2,
            -1,
            2,
            2,
            -1,
            2,
            -1,
            -1,
            -1,
            2,
            2,
            3,
            2,
            2,
            -1,
            2,
            2,
            2,
            -1,
            -1,
            2,
            1,
            2,
            1,
            2,
            3,
            2,
            2,
            2,
            2,
            2,
            -1,
            -1,
            2,
            2,
            2,
            3,
            2,
            2,
            -1,
            2,
            1,
            1,
            2,
            2,
            2,
            2};
        if (literal_instruction[kind] >= 0) {
            DXBCOperand *constant =
                &code[literal_instruction[kind]].operands[literal_operand[kind]];
            constant->immediate_words[0] ^= 1;
            CHECK(!test->matches(ctx, test->selected));
            constant->immediate_words[0] ^= 1;
        } else if (kind == 5 || kind == 18 || kind == 28) {
            buffer.size = 0;
            CHECK(!test->matches(ctx, test->selected));
            buffer.size = 4;
        } else if (kind == 45 || kind == 46) {
            code[4].operands[1].has_neg = false;
            code[4].operands[1].extended_token_count = 0;
            code[4].operands[1].extended_tokens = NULL;
            CHECK(!test->matches(ctx, test->selected));
            code[4].operands[1] = negative(code[4].operands[1]);
        } else if (kind == 32 || kind == 33) {
            DXBCOperand weight = {.register_index = 123};
            CHECK(!hlsl_product_order_normal_weight(ctx, -1, &weight) &&
                  weight.register_index == 123);
            CHECK(!hlsl_product_order_normal_weight(ctx, test->selected, NULL));
            CHECK(hlsl_product_order_normal_weight(ctx, test->selected, &weight) &&
                  weight.register_index == 5 && weight.destination_mask == 128);
            const int blend = kind == 32 ? 5 : 4;
            code[blend].operands[2].has_abs = true;
            CHECK(!test->matches(ctx, test->selected));
            code[blend].operands[2].has_abs = false;
        } else if (kind == 22) {
            const DXBCOperand saved = code[4].operands[0];
            code[4].operands[0] = temporary(6, 16, "xyzw");
            CHECK(!test->matches(ctx, test->selected));
            code[4].operands[0] = saved;
        } else if (kind == 12 || kind == 13) {
            const int operand = kind == 12 ? 3 : 1;
            const DXBCOperand saved = code[6].operands[operand];
            code[6].operands[operand].has_neg = false;
            code[6].operands[operand].extended_token_count = 0;
            code[6].operands[operand].extended_tokens = NULL;
            CHECK(!test->matches(ctx, test->selected));
            code[6].operands[operand] = saved;
        } else {
            const int clamp = kind == 10 || kind == 15 || kind == 21 ? 5 : 8;
            code[clamp].saturate = false;
            CHECK(!test->matches(ctx, test->selected));
            code[clamp].saturate = true;
        }
        CHECK(test->matches(ctx, test->selected));
        test_hlsl_analysis_destroy(ctx);
        /* Break an input identity, then rebuild analysis rather than editing
         * instructions beneath a stale SSA graph. */
        code[test->broken_input].operands[1] = temporary(6, 0, "xxxx");
        ctx = test_hlsl_analysis_create(&graph);
        CHECK(ctx);
        ctx->use_uint_temps = true;
        if (test->matches(ctx, test->selected)) {
            fprintf(
                stderr, "Graph case %u, shader model %u accepted a broken input\n", kind, model);
        }
        CHECK(ctx && !test->matches(ctx, test->selected));
        test_hlsl_analysis_destroy(ctx);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    return check_graphs(4) && check_graphs(5) ? 0 : 1;
}
