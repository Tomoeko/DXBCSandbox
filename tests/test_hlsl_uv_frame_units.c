// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_uv_frame.h"
#include "translation/usil_validation.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

typedef struct {
    USILInstruction code[128];
    int count;
    int branch;
    int sample;
    int layer;
    int last;
    bool valid;
} FrameBody;

static const char components[] = "xyzw";
static uint32_t negative_token = UINT32_C(0x00000041);

static DXBCOperand source(DXBCOperandType type, int reg, const char *swizzle) {
    DXBCOperand value = {
        .type = type, .register_index = reg, .register_index_dim = 1, .swizzle_mode = 1};
    value.index_has_immediate[0] = true;
    value.index_values[0] = (unsigned)reg;
    for (int lane = 0; lane < 4; ++lane) {
        value.swizzle[lane] = (uint8_t)(strchr(components, swizzle[lane]) - components);
    }
    return value;
}

static DXBCOperand read_temp(int reg, const char *swizzle) {
    return source(OPERAND_TYPE_TEMP, reg, swizzle);
}

static DXBCOperand input(int reg, const char *swizzle) {
    return source(OPERAND_TYPE_INPUT, reg, swizzle);
}

static DXBCOperand write_temp(int reg, const char *mask) {
    DXBCOperand value = source(OPERAND_TYPE_TEMP, reg, "xyzw");
    value.swizzle_mode = 0;
    for (const char *lane = mask; *lane; ++lane) {
        value.destination_mask |= (uint8_t)(16u << (strchr(components, *lane) - components));
    }
    return value;
}

static DXBCOperand buffer(int row, const char *swizzle) {
    DXBCOperand value = source(OPERAND_TYPE_CONSTANT_BUFFER, 0, swizzle);
    value.register_index_dim = 2;
    value.index_has_immediate[1] = true;
    value.index_values[1] = (unsigned)row;
    value.rel_offset0 = row;
    return value;
}

static DXBCOperand scalar(uint32_t bits) {
    DXBCOperand value = {.type = OPERAND_TYPE_IMMEDIATE32,
        .swizzle_mode = 2,
        .imm_value_count = 1,
        .immediate_word_count = 1};
    value.imm_values[0] = value.immediate_words[0] = bits;
    return value;
}

static DXBCOperand vector(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    return (DXBCOperand){.type = OPERAND_TYPE_IMMEDIATE32,
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 3},
        .imm_values = {x, y, z, w},
        .immediate_words = {x, y, z, w},
        .imm_value_count = 4,
        .immediate_word_count = 4};
}

static DXBCOperand negative(DXBCOperand value) {
    value.has_neg = true;
    value.extended_tokens = &negative_token;
    value.extended_token_count = 1;
    return value;
}

static void append(FrameBody *body, USILOpcode opcode, const DXBCOperand *operands, int count) {
    if (body->count >= (int)(sizeof(body->code) / sizeof(body->code[0]))) {
        body->valid = false;
        return;
    }
    USILInstruction *instruction = body->code + body->count;
    *instruction = (USILInstruction){.opcode = opcode,
        .operand_count = count,
        .source_instruction_index = (unsigned)body->count};
    for (int index = 0; index < count; ++index) {
        instruction->operands[index] = operands[index];
    }
    if (opcode == USIL_OP_IF || opcode == USIL_OP_BREAKC) {
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    }
    snprintf(instruction->original_asm,
        sizeof(instruction->original_asm),
        "synthetic coordinate operation %d",
        body->count++);
}

static void flow(FrameBody *body, USILOpcode opcode) {
    append(body, opcode, NULL, 0);
}

static void unary(FrameBody *body, USILOpcode opcode, DXBCOperand out, DXBCOperand value) {
    const DXBCOperand operands[] = {out, value};
    append(body, opcode, operands, 2);
}

static void binary(
    FrameBody *body, USILOpcode opcode, DXBCOperand out, DXBCOperand left, DXBCOperand right) {
    const DXBCOperand operands[] = {out, left, right};
    append(body, opcode, operands, 3);
}

static void ternary(FrameBody *body,
    USILOpcode opcode,
    DXBCOperand out,
    DXBCOperand first,
    DXBCOperand second,
    DXBCOperand third) {
    const DXBCOperand operands[] = {out, first, second, third};
    append(body, opcode, operands, 4);
}

static void branch(FrameBody *body, DXBCOperand condition) {
    append(body, USIL_OP_IF, &condition, 1);
}

static void sample(
    FrameBody *body, USILOpcode opcode, int out, DXBCOperand coordinate, int texture) {
    DXBCOperand operands[] = {write_temp(out, "xyzw"),
        coordinate,
        source(OPERAND_TYPE_RESOURCE, texture, "xyzw"),
        source(OPERAND_TYPE_SAMPLER, 0, "xyzw"),
        scalar(0),
        scalar(0)};
    int count = opcode == USIL_OP_SAMPLE ? 4 : 5;
    if (opcode == USIL_OP_SAMPLE_D) {
        operands[4] = read_temp(8, "xyxx");
        operands[5] = read_temp(10, "xyxx");
        count = 6;
    }
    append(body, opcode, operands, count);
}

/* This body is independently assembled over a small synthetic parsed interface.
 * Its 1/256 step and register identities are controlled test data. It is not a
 * receipt for the interface fixture's original native instruction stream. */
static FrameBody *make_body(void) {
    FrameBody *body = calloc(1, sizeof(*body));
    if (!body) {
        return NULL;
    }
    body->valid = true;
    unary(body, USIL_OP_SQRT, write_temp(0, "xyz"), input(3, "xyzx"));
    unary(body, USIL_OP_MOV, write_temp(4, "xyz"), input(2, "xyzx"));
    unary(body, USIL_OP_MOV, write_temp(9, "xy"), input(0, "xyxx"));
    unary(body, USIL_OP_MOV, write_temp(6, "zw"), input(0, "xxxy"));
    unary(body, USIL_OP_DERIV_RTX, write_temp(8, "xy"), read_temp(6, "zwzz"));
    unary(body, USIL_OP_DERIV_RTY, write_temp(10, "xy"), read_temp(6, "zwzz"));
    body->branch = body->count;
    branch(body, buffer(8, "xxxx"));
    branch(body, buffer(8, "yyyy"));
    binary(body,
        USIL_OP_ADD,
        write_temp(3, "z"),
        negative(buffer(6, "yyyy")),
        scalar(UINT32_C(0x3f800000)));
    binary(body, USIL_OP_MUL, write_temp(3, "z"), read_temp(3, "zzzz"), buffer(6, "xxxx"));
    unary(body, USIL_OP_MOV, write_temp(6, "y"), scalar(UINT32_C(0x3f800000)));
    ternary(body,
        USIL_OP_MAD,
        write_temp(15, "xyz"),
        read_temp(3, "zzzz"),
        read_temp(4, "xyzx"),
        read_temp(6, "zwyz"));
    binary(
        body, USIL_OP_MUL, write_temp(4, "xy"), negative(read_temp(4, "xyxx")), buffer(2, "xyxx"));
    binary(body,
        USIL_OP_MUL,
        write_temp(4, "xyz"),
        read_temp(4, "xyzx"),
        vector(UINT32_C(0x3b800000), UINT32_C(0x3b800000), UINT32_C(0xbb800000), 0));
    binary(body, USIL_OP_DIV, write_temp(4, "w"), read_temp(4, "zzzz"), buffer(6, "xxxx"));
    binary(body, USIL_OP_MUL, write_temp(3, "z"), buffer(6, "xxxx"), scalar(UINT32_C(0x43800000)));
    unary(body, USIL_OP_MOV, write_temp(11, "w"), scalar(0));
    unary(body, USIL_OP_MOV, write_temp(13, "w"), scalar(0));
    unary(body, USIL_OP_MOV, write_temp(16, "xyz"), read_temp(15, "xyzx"));
    unary(body, USIL_OP_MOV, write_temp(22, "w"), scalar(0));
    flow(body, USIL_OP_LOOP);
    unary(body, USIL_OP_ITOF, write_temp(21, "w"), read_temp(22, "wwww"));
    binary(body, USIL_OP_GE, write_temp(21, "w"), read_temp(21, "wwww"), read_temp(3, "zzzz"));
    const DXBCOperand stop = read_temp(21, "wwww");
    append(body, USIL_OP_BREAKC, &stop, 1);
    binary(body, USIL_OP_ADD, write_temp(17, "xyz"), read_temp(4, "xywx"), read_temp(16, "xyzx"));
    sample(body, USIL_OP_SAMPLE_L, 18, read_temp(17, "xyxx"), 1);
    binary(body, USIL_OP_GE, write_temp(21, "w"), read_temp(18, "xxxx"), read_temp(17, "zzzz"));
    branch(body, stop);
    unary(body, USIL_OP_MOV, write_temp(13, "w"), read_temp(11, "wwww"));
    unary(body, USIL_OP_MOV, write_temp(16, "xyz"), read_temp(17, "xyzx"));
    unary(body, USIL_OP_MOV, write_temp(11, "w"), read_temp(18, "xxxx"));
    flow(body, USIL_OP_BREAK);
    flow(body, USIL_OP_ENDIF);
    binary(body, USIL_OP_IADD, write_temp(22, "w"), read_temp(22, "wwww"), scalar(1));
    unary(body, USIL_OP_MOV, write_temp(13, "w"), read_temp(11, "wwww"));
    unary(body, USIL_OP_MOV, write_temp(16, "xyz"), read_temp(17, "xyzx"));
    unary(body, USIL_OP_MOV, write_temp(11, "w"), read_temp(18, "xxxx"));
    flow(body, USIL_OP_ENDLOOP);
    binary(body,
        USIL_OP_ADD,
        write_temp(3, "z"),
        read_temp(11, "wwww"),
        negative(read_temp(16, "zzzz")));
    binary(body,
        USIL_OP_ADD,
        write_temp(11, "w"),
        read_temp(13, "wwww"),
        negative(read_temp(16, "zzzz")));
    binary(body, USIL_OP_ADD, write_temp(11, "w"), read_temp(4, "wwww"), read_temp(11, "wwww"));
    binary(body,
        USIL_OP_ADD,
        write_temp(11, "w"),
        read_temp(3, "zzzz"),
        negative(read_temp(11, "wwww")));
    binary(body, USIL_OP_DIV, write_temp(3, "z"), read_temp(3, "zzzz"), read_temp(11, "wwww"));
    ternary(body,
        USIL_OP_MAD,
        write_temp(4, "xy"),
        read_temp(3, "zzzz"),
        negative(read_temp(4, "xyxx")),
        read_temp(16, "xyxx"));
    binary(body,
        USIL_OP_ADD,
        write_temp(4, "zw"),
        negative(read_temp(6, "zzzw")),
        read_temp(4, "xxxy"));
    binary(body, USIL_OP_ADD, write_temp(6, "xy"), read_temp(4, "zwzz"), input(0, "xyxx"));
    unary(body, USIL_OP_MOV, write_temp(6, "zw"), read_temp(4, "xxxy"));
    flow(body, USIL_OP_ELSE);
    unary(body, USIL_OP_MOV, write_temp(6, "xy"), input(0, "xyxx"));
    flow(body, USIL_OP_ENDIF);
    flow(body, USIL_OP_ELSE);
    branch(body, buffer(8, "yyyy"));
    sample(body, USIL_OP_SAMPLE_L, 4, read_temp(6, "zwzz"), 1);
    binary(
        body, USIL_OP_ADD, write_temp(3, "z"), read_temp(4, "xxxx"), negative(buffer(6, "yyyy")));
    binary(body, USIL_OP_MUL, write_temp(3, "z"), read_temp(3, "zzzz"), buffer(6, "xxxx"));
    ternary(body,
        USIL_OP_MAD,
        write_temp(6, "zw"),
        read_temp(3, "zzzz"),
        read_temp(9, "yyyx"),
        read_temp(6, "zzzw"));
    ternary(body,
        USIL_OP_MAD,
        write_temp(6, "xy"),
        read_temp(3, "zzzz"),
        read_temp(9, "yxyy"),
        input(0, "xyxx"));
    flow(body, USIL_OP_ELSE);
    unary(body, USIL_OP_MOV, write_temp(6, "xy"), input(0, "xyxx"));
    flow(body, USIL_OP_ENDIF);
    flow(body, USIL_OP_ENDIF);
    body->sample = body->count;
    sample(body, USIL_OP_SAMPLE_D, 20, read_temp(6, "zwzz"), 0);
    binary(body, USIL_OP_MUL, write_temp(23, "xyzw"), read_temp(20, "xwyz"), buffer(0, "xwyz"));
    binary(body, USIL_OP_LT, write_temp(24, "x"), scalar(0), input(2, "wwww"));
    body->layer = body->count;
    branch(body, buffer(8, "zzzz"));
    binary(body, USIL_OP_IEQ, write_temp(25, "xyzw"), buffer(8, "wwww"), vector(1, 2, 3, 4));
    ternary(body,
        USIL_OP_MOVC,
        write_temp(26, "zw"),
        read_temp(25, "xxxx"),
        input(0, "zzzw"),
        read_temp(6, "xxxy"));
    ternary(body,
        USIL_OP_MOVC,
        write_temp(26, "zw"),
        read_temp(25, "yyyy"),
        input(1, "xxxy"),
        read_temp(26, "zzzw"));
    ternary(body,
        USIL_OP_MOVC,
        write_temp(26, "zw"),
        read_temp(25, "zzzz"),
        input(1, "zzzw"),
        read_temp(26, "zzzw"));
    ternary(body,
        USIL_OP_MOVC,
        write_temp(27, "yz"),
        read_temp(25, "wwww"),
        scalar(0),
        read_temp(26, "zzwz"));
    ternary(body,
        USIL_OP_MAD,
        write_temp(26, "xy"),
        read_temp(27, "yzxx"),
        buffer(4, "xyxx"),
        buffer(4, "zwzz"));
    sample(body, USIL_OP_SAMPLE, 28, read_temp(26, "xyxx"), 2);
    sample(body, USIL_OP_SAMPLE, 29, read_temp(6, "zwzz"), 3);
    binary(body, USIL_OP_ADD, write_temp(23, "xyzw"), read_temp(23, "xyzw"), read_temp(28, "xyzw"));
    binary(body, USIL_OP_MUL, write_temp(23, "xyzw"), read_temp(23, "xyzw"), read_temp(29, "xxxx"));
    flow(body, USIL_OP_ENDIF);
    binary(body, USIL_OP_ADD, write_temp(31, "xyz"), input(3, "xyzx"), input(4, "xyzx"));
    binary(body, USIL_OP_ADD, write_temp(31, "xyz"), read_temp(31, "xyzx"), read_temp(0, "xyzx"));
    DXBCOperand output = write_temp(0, "xyz");
    output.type = OPERAND_TYPE_OUTPUT;
    binary(body, USIL_OP_MUL, output, read_temp(23, "xzwy"), read_temp(31, "xyzx"));
    binary(body, USIL_OP_XOR, write_temp(23, "y"), read_temp(23, "yyyy"), input(2, "wwww"));
    output = write_temp(0, "w");
    output.type = OPERAND_TYPE_OUTPUT;
    unary(body, USIL_OP_MOV, output, read_temp(23, "yyyy"));
    flow(body, USIL_OP_RET);
    body->last = body->count - 1;
    return body;
}

static HLSLEmitterContext *analysis(USILProgram *program, HLSLTempLaneFlags flags[32]) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    if (ctx) {
        ctx->use_uint_temps = true;
        ctx->has_int_temp = flags;
        ctx->has_ftoi_temp = flags;
        ctx->has_write_redirect = flags;
        ctx->has_deferred_float = flags;
    }
    return ctx;
}

static bool declined(USILProgram *program) {
    HLSLTempLaneFlags flags[32] = {{false}};
    HLSLEmitterContext *ctx = analysis(program, flags);
    CHECK(ctx && hlsl_uv_frame_prepare(ctx) && !ctx->uv_frame);
    test_hlsl_analysis_destroy(ctx);
    return true;
}

static bool check_rejections(USILProgram *program, FrameBody *body) {
    const int branch_index = body->branch;
    const int modified[] = {branch_index + 42, branch_index + 52, branch_index + 50};
    const int operands[] = {1, 1, 3};
    for (size_t index = 0; index < sizeof(modified) / sizeof(modified[0]); ++index) {
        DXBCOperand *operand = &body->code[modified[index]].operands[operands[index]];
        const DXBCOperand saved = *operand;
        *operand = input(1, "xyxx");
        CHECK(declined(program));
        *operand = saved;
    }
    DXBCOperand *external = &body->code[branch_index + 2].operands[1];
    const DXBCOperand saved_external = *external;
    *external = negative(read_temp(0, "zzzz"));
    CHECK(declined(program));
    *external = saved_external;
    for (int index = branch_index; index < body->sample; ++index) {
        body->code[index].precise_mask = 1;
        CHECK(declined(program));
        body->code[index].precise_mask = 0;
    }
    const int output_index = body->last - 2;
    CHECK(body->code[output_index].opcode == USIL_OP_XOR);
    DXBCOperand *live = &body->code[output_index - 1].operands[2];
    const DXBCOperand saved_live = *live;
    *live = read_temp(4, "xyzx");
    CHECK(declined(program));
    *live = saved_live;
    DXBCOperand *destination = &body->code[body->layer + 9].operands[0];
    const DXBCOperand saved_destination = *destination;
    *destination = write_temp(0, "xyzw");
    destination->type = OPERAND_TYPE_OUTPUT;
    CHECK(declined(program));
    *destination = saved_destination;
    DXBCOperand *mode = &body->code[body->layer + 1].operands[2];
    const DXBCOperand saved_mode = *mode;
    mode->imm_values[3] = mode->immediate_words[3] = 7;
    CHECK(declined(program));
    *mode = saved_mode;
    DXBCOperand *unit = &body->code[branch_index + 4].operands[1];
    const DXBCOperand saved_unit = *unit;
    *unit = scalar(UINT32_C(0x3f000000));
    CHECK(declined(program));
    *unit = saved_unit;
    DXBCOperand *precision = &body->code[branch_index + 20].operands[1];
    precision->min_precision = 1;
    CHECK(declined(program));
    precision->min_precision = 0;
    program->has_parsed_signature_authority = false;
    CHECK(declined(program));
    program->has_parsed_signature_authority = true;
    HLSLTempLaneFlags flags[32] = {{false}};
    HLSLEmitterContext *ctx = analysis(program, flags);
    CHECK(ctx);
    ctx->use_uint_temps = false;
    CHECK(hlsl_uv_frame_prepare(ctx) && !ctx->uv_frame);
    ctx->use_uint_temps = true;
    flags[6][2] = true;
    CHECK(hlsl_uv_frame_prepare(ctx) && !ctx->uv_frame);
    flags[6][2] = false;
    CHECK(hlsl_uv_frame_prepare(ctx) && ctx->uv_frame);
    StringBuilder incomplete;
    sb_init(&incomplete);
    sb_append(&incomplete, "// synthetic incomplete source\n");
    ctx->sb = &incomplete;
    hlsl_uv_frame_entry(ctx);
    hlsl_uv_frame_instruction(ctx, -1);
    hlsl_uv_frame_finish(ctx);
    CHECK(!hlsl_uv_frame_rewrite(ctx));
    CHECK(!strcmp(incomplete.buf, "// synthetic incomplete source\n"));
    sb_free(&incomplete);
    hlsl_uv_frame_dispose(ctx);
    test_hlsl_analysis_destroy(ctx);
    return true;
}

static bool check_identifiers(USILProgram *program, FrameBody *body) {
    USILInstruction *comment = body->code + body->layer + 3;
    char saved[sizeof(comment->original_asm)];
    memcpy(saved, comment->original_asm, sizeof(saved));
    snprintf(comment->original_asm,
        sizeof(comment->original_asm),
        "opaque r6.zw = quoted(\"v0.zw\"); dxbc_recovered_uv_data_0");
    HLSLEmitNames names = {.entry_point = "dxbc_recovered_uv_data_0"};
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder text;
    sb_init(&text);
    sb_append(&text, "// synthetic prefix\n");
    CHECK(hlsl_emit_with_options(program, &text, NULL, NULL, &names, &options));
    CHECK(!strncmp(text.buf, "// synthetic prefix\n", strlen("// synthetic prefix\n")));
    CHECK(strstr(text.buf, "struct dxbc_recovered_uv_state_1"));
    CHECK(strstr(text.buf, comment->original_asm));
    CHECK(strstr(text.buf, "float4 dxbc_recovered_uv_data_0("));
    sb_free(&text);
    memcpy(comment->original_asm, saved, sizeof(saved));
    return true;
}

static bool check_register_ids(const USILProgram *interface) {
    uint32_t state = UINT32_C(0x71d5a3c9);
    for (int trial = 0; trial < 3; ++trial) {
        unsigned permutation[32];
        for (unsigned index = 0; index < 32; ++index) {
            permutation[index] = index;
        }
        for (unsigned remaining = 32; remaining > 1; --remaining) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            const unsigned selected = state % remaining;
            const unsigned saved = permutation[remaining - 1];
            permutation[remaining - 1] = permutation[selected];
            permutation[selected] = saved;
        }
        FrameBody *body = make_body();
        CHECK(body && body->valid);
        for (int index = 0; index < body->count; ++index) {
            USILInstruction *instruction = body->code + index;
            for (int item = 0; item < instruction->operand_count; ++item) {
                DXBCOperand *operand = instruction->operands + item;
                if (operand->type == OPERAND_TYPE_TEMP) {
                    operand->register_index = (int)permutation[operand->register_index];
                    operand->index_values[0] = (unsigned)operand->register_index;
                }
            }
        }
        USILProgram program = *interface;
        program.instructions = body->code;
        program.instruction_count = program.instruction_alloc = body->count;
        program.temp_count = 32;
        HLSLTempLaneFlags flags[32] = {{false}};
        HLSLEmitterContext *ctx = analysis(&program, flags);
        CHECK(ctx && hlsl_uv_frame_prepare(ctx) && ctx->uv_frame);
        hlsl_uv_frame_dispose(ctx);
        test_hlsl_analysis_destroy(ctx);
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        StringBuilder text;
        sb_init(&text);
        CHECK(hlsl_emit_with_options(&program, &text, NULL, NULL, NULL, &options));
        CHECK(strstr(text.buf, "struct dxbc_recovered_uv_state_0"));
        sb_free(&text);
        free(body);
    }
    return true;
}

static bool check_model(unsigned model) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_uv_frame_interface_sm%u.dxbc.b64",
        DXBC_UV_FRAME_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    FrameBody *body = make_body();
    CHECK(body && body->valid && body->sample - body->branch == 55);
    USILProgram program = fixture.program;
    program.instructions = body->code;
    program.instruction_count = program.instruction_alloc = body->count;
    program.temp_count = 32;
    for (int index = 0; index < body->count; ++index) {
        CHECK(usil_instruction_shape_valid(&program, body->code + index));
    }
    HLSLTempLaneFlags flags[32] = {{false}};
    HLSLEmitterContext *ctx = analysis(&program, flags);
    CHECK(ctx && hlsl_uv_frame_prepare(ctx) && ctx->uv_frame);
    hlsl_uv_frame_dispose(ctx);
    hlsl_uv_frame_dispose(ctx);
    test_hlsl_analysis_destroy(ctx);
    for (int mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder text;
        sb_init(&text);
        CHECK(hlsl_emit_with_options(&program, &text, NULL, NULL, NULL, &options));
        CHECK(strstr(text.buf, "struct dxbc_recovered_uv_state_0"));
        CHECK(strstr(text.buf, "void dxbc_recovered_uv_walk_0(inout float2"));
        CHECK(strstr(text.buf, "void dxbc_recovered_uv_offset_0(inout float2"));
        CHECK(strstr(text.buf, "void dxbc_recovered_uv_layer_0(inout"));
        CHECK(strstr(text.buf, "r23 = asuint(dxbc_recovered_uv_data_0.color.xwyz)"));
        sb_free(&text);
    }
    CHECK(check_rejections(&program, body));
    CHECK(check_identifiers(&program, body));
    CHECK(check_register_ids(&fixture.program));
    free(body);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    hlsl_uv_frame_dispose(NULL);
    hlsl_uv_frame_entry(NULL);
    hlsl_uv_frame_instruction(NULL, -1);
    hlsl_uv_frame_finish(NULL);
    if (!hlsl_uv_frame_prepare(NULL) || !hlsl_uv_frame_rewrite(NULL) || !check_model(4) ||
        !check_model(5)) {
        return 1;
    }
    return 0;
}
