// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_cross_product.h"
#include "translation/hlsl_product_order.h"
#include "translation/hlsl_scalar_value.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

typedef enum {
    MODE_SUM,
    MODE_FUSED_SUM,
    CHROMA_MINIMUM,
    DIRECTIONAL_RESPONSE,
    PACKED_COLOR_RESPONSE,
    VERTEX_MINIMUM
} OrderCase;

enum { BODY_LIMIT = 64 };

typedef struct {
    USILProgram program;
    USILInstruction instructions[BODY_LIMIT];
    DXBCOperand relative_index;
    int first;
    int target;
    int last;
} Body;

static DXBCOperand tuple(int reg, unsigned components) {
    DXBCOperand value = {.type = OPERAND_TYPE_TEMP,
        .register_index = reg,
        .register_index_dim = 1,
        .swizzle_mode = 1};
    value.index_has_immediate[0] = true;
    value.index_values[0] = (unsigned)reg;
    for (int lane = 0; lane < 4; ++lane) {
        value.swizzle[lane] = (uint8_t)((components >> (2 * lane)) & 3u);
    }
    return value;
}

static DXBCOperand scalar(int reg, unsigned lane) {
    DXBCOperand value = tuple(reg, lane * 85u);
    value.swizzle_mode = 2;
    return value;
}

static DXBCOperand destination(int reg, int mask) {
    DXBCOperand value = tuple(reg, 0);
    value.swizzle_mode = 0;
    value.destination_mask = (uint8_t)mask;
    return value;
}

static DXBCOperand buffer(unsigned row, int lane) {
    DXBCOperand value = lane < 0 ? tuple(1, 0xe4u) : scalar(1, (unsigned)lane);
    value.type = OPERAND_TYPE_CONSTANT_BUFFER;
    value.register_index_dim = 2;
    value.index_has_immediate[1] = true;
    value.index_values[1] = row;
    value.rel_offset0 = (int)row;
    return value;
}

static DXBCOperand literal(uint32_t bits) {
    DXBCOperand value = {.type = OPERAND_TYPE_IMMEDIATE32,
        .swizzle_mode = 2,
        .imm_value_count = 1,
        .immediate_word_count = 1};
    value.imm_values[0] = value.immediate_words[0] = bits;
    return value;
}

static bool append(Body *body,
    USILOpcode opcode,
    int count,
    DXBCOperand output,
    DXBCOperand first,
    DXBCOperand second,
    DXBCOperand third,
    int negative) {
    CHECK(body->program.instruction_count < BODY_LIMIT);
    const int index = body->program.instruction_count++;
    USILInstruction *instruction = body->instructions + index;
    *instruction = (USILInstruction){
        .opcode = opcode, .operand_count = count, .source_instruction_index = (unsigned)index};
    instruction->operands[0] = output;
    instruction->operands[1] = first;
    instruction->operands[2] = second;
    instruction->operands[3] = third;
    if (negative >= 0) {
        DXBCOperand *operand = instruction->operands + negative;
        operand->has_neg = true;
        operand->immediate_words[0] = UINT32_C(0x41);
        operand->extended_tokens = operand->immediate_words;
        operand->extended_token_count = 1;
    }
    snprintf(instruction->original_asm, sizeof(instruction->original_asm), "synthetic %d", index);
    return true;
}

static bool make_mode(Body *body, bool fused) {
    const DXBCOperand unused = {0};
    body->first = body->program.instruction_count;
    if (fused) {
        CHECK(append(body,
            USIL_OP_MUL,
            3,
            destination(4, 112),
            tuple(1, 0xe4u),
            tuple(2, 0xe4u),
            unused,
            -1));
    }
    const int left = fused ? 4 : 1;
    const int right = fused ? 3 : 2;
    if (fused) {
        CHECK(append(body,
            USIL_OP_MAD,
            4,
            destination(6, 112),
            tuple(1, 0xe4u),
            tuple(2, 0xe4u),
            tuple(right, 0xe4u),
            -1));
    } else {
        CHECK(append(body,
            USIL_OP_ADD,
            3,
            destination(6, 112),
            tuple(left, 0xe4u),
            tuple(right, 0xe4u),
            unused,
            -1));
    }
    body->target = body->program.instruction_count;
    CHECK(append(body,
        USIL_OP_MUL,
        3,
        destination(7, 112),
        tuple(left, 0xe4u),
        tuple(right, 0xe4u),
        unused,
        -1));
    DXBCOperand modes = literal(0);
    modes.swizzle_mode = 1;
    modes.imm_value_count = modes.immediate_word_count = 4;
    for (int lane = 0; lane < 4; ++lane) {
        modes.swizzle[lane] = (uint8_t)lane;
        modes.imm_values[lane] = modes.immediate_words[lane] = lane < 3 ? (unsigned)lane + 1u : 0u;
    }
    CHECK(append(body, USIL_OP_IEQ, 3, destination(8, 112), buffer(0, 0), modes, unused, -1));
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(9, 112),
        scalar(8, 0),
        tuple(6, 0xe4u),
        tuple(left, 0xe4u),
        -1));
    CHECK(append(body,
        USIL_OP_MAD,
        4,
        destination(10, 112),
        tuple(right, 0xe4u),
        tuple(left, 0xe4u),
        tuple(6, 0xe4u),
        1));
    CHECK(append(body,
        USIL_OP_MAX,
        3,
        destination(10, 112),
        tuple(right, 0xe4u),
        tuple(10, 0xe4u),
        unused,
        -1));
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(11, 112),
        scalar(8, 1),
        tuple(10, 0xe4u),
        tuple(9, 0xe4u),
        -1));
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(11, 112),
        scalar(8, 2),
        tuple(7, 0xe4u),
        tuple(11, 0xe4u),
        -1));
    CHECK(append(body,
        USIL_OP_ADD,
        3,
        destination(11, 112),
        tuple(right, 0xe4u),
        tuple(11, 0xe4u),
        unused,
        1));
    CHECK(append(body,
        USIL_OP_MAD,
        4,
        destination(12, 112),
        tuple(3, 0xe4u),
        tuple(11, 0xe4u),
        tuple(right, 0xe4u),
        -1));
    body->last = body->program.instruction_count - 1;
    return true;
}

static bool make_chroma(Body *body) {
    const DXBCOperand unused = {0};
    CHECK(append(body, USIL_OP_MOV, 2, destination(6, 240), tuple(1, 0xe4u), unused, unused, -1));
    body->first = body->program.instruction_count;
    CHECK(append(body, USIL_OP_LT, 3, destination(5, 16), scalar(6, 3), scalar(2, 0), unused, -1));
    CHECK(append(body, USIL_OP_MOV, 2, destination(6, 112), tuple(2, 0x34u), unused, unused, -1));
    CHECK(append(body, USIL_OP_MOV, 2, destination(2, 176), tuple(6, 0x07u), unused, unused, -1));
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(6, 240),
        scalar(5, 0),
        tuple(6, 0xe4u),
        tuple(2, 0xe4u),
        -1));
    body->target = body->program.instruction_count;
    CHECK(append(body, USIL_OP_MIN, 3, destination(5, 32), scalar(6, 1), scalar(6, 3), unused, -1));
    CHECK(append(body, USIL_OP_ADD, 3, destination(5, 32), scalar(5, 1), scalar(6, 0), unused, 1));
    CHECK(append(body, USIL_OP_ADD, 3, destination(5, 64), scalar(6, 1), scalar(6, 3), unused, 1));
    body->last = body->program.instruction_count - 1;
    return true;
}

static bool make_response(Body *body) {
    const DXBCOperand unused = {0};
    body->first = body->program.instruction_count;
    CHECK(append(body, USIL_OP_DIV, 3, destination(3, 16), scalar(1, 0), scalar(2, 0), unused, -1));
    body->instructions[body->first].saturate = true;
    CHECK(append(
        body, USIL_OP_MOVC, 4, destination(4, 16), scalar(1, 1), literal(0), scalar(2, 1), -1));
    CHECK(append(
        body, USIL_OP_MAD, 4, destination(5, 16), scalar(4, 0), scalar(1, 2), scalar(4, 0), 3));
    CHECK(append(
        body, USIL_OP_MAD, 4, destination(5, 16), buffer(1, 2), scalar(5, 0), scalar(4, 0), -1));
    body->target = body->program.instruction_count;
    CHECK(append(body, USIL_OP_MUL, 3, destination(4, 16), scalar(3, 0), scalar(4, 0), unused, -1));
    CHECK(append(body, USIL_OP_MUL, 3, destination(7, 16), scalar(4, 0), buffer(1, 2), unused, -1));
    body->last = body->program.instruction_count - 1;
    return true;
}

static bool make_packed_response(Body *body) {
    const DXBCOperand unused = {0};
    body->first = body->target = body->program.instruction_count;
    CHECK(append(
        body, USIL_OP_MUL, 3, destination(1, 176), tuple(1, 0xe4u), tuple(2, 0x84u), unused, -1));
    CHECK(append(body,
        USIL_OP_MAD,
        4,
        destination(6, 112),
        tuple(1, 0x34u),
        tuple(3, 0xe4u),
        tuple(1, 0x34u),
        3));
    CHECK(append(body,
        USIL_OP_MAD,
        4,
        destination(1, 176),
        buffer(1, 1),
        tuple(6, 0x84u),
        tuple(1, 0xe4u),
        -1));
    body->last = body->program.instruction_count - 1;
    return true;
}

static bool make_vertex_minimum(Body *body) {
    const DXBCOperand unused = {0};
    DXBCOperand vertex = tuple(1, 0xe4u);
    vertex.type = OPERAND_TYPE_INPUT;
    DXBCOperand weight = tuple(1, 9u);
    weight.type = OPERAND_TYPE_INPUT;
    body->first = body->program.instruction_count;
    CHECK(append(body, USIL_OP_MUL, 3, destination(8, 112), tuple(1, 0xe4u), vertex, unused, -1));
    CHECK(append(
        body, USIL_OP_MAD, 4, destination(9, 112), tuple(1, 0xe4u), vertex, tuple(4, 0xe4u), 1));
    CHECK(append(
        body, USIL_OP_MAD, 4, destination(10, 176), weight, tuple(9, 0x84u), tuple(8, 0x84u), -1));
    body->target = body->program.instruction_count;
    CHECK(append(
        body, USIL_OP_MIN, 3, destination(10, 176), tuple(2, 0x84u), tuple(10, 0xe4u), unused, -1));
    CHECK(append(
        body, USIL_OP_MUL, 3, destination(11, 112), scalar(3, 0), buffer(0, -1), unused, -1));
    CHECK(append(
        body, USIL_OP_MAD, 4, destination(12, 112), tuple(4, 0xe4u), vertex, tuple(10, 0x34u), 3));
    CHECK(append(body,
        USIL_OP_MAD,
        4,
        destination(10, 176),
        tuple(11, 0x84u),
        tuple(12, 0x84u),
        tuple(10, 0xe4u),
        -1));
    body->last = body->program.instruction_count - 1;
    return true;
}

static bool initialize_body(const USILProgram *interface, bool raw, Body *body) {
    *body = (Body){0};
    /* Borrow the parsed interface, not its instructions or a native receipt. */
    body->program = *interface;
    body->program.instructions = body->instructions;
    body->program.instruction_count = 0;
    body->program.instruction_alloc = BODY_LIMIT;
    body->program.temp_count = 16;
    const DXBCOperand unused = {0};
    for (int reg = 1; reg <= 14; ++reg) {
        CHECK(append(body,
            USIL_OP_MOV,
            2,
            destination(reg, 240),
            buffer((unsigned)reg % 2, -1),
            unused,
            unused,
            -1));
    }
    if (raw) {
        CHECK(
            append(body, USIL_OP_AND, 3, destination(0, 16), scalar(1, 0), literal(7), unused, -1));
    }
    return true;
}

static bool make_body(const USILProgram *interface, OrderCase kind, bool raw, Body *body) {
    CHECK(initialize_body(interface, raw, body));
    const DXBCOperand unused = {0};
    CHECK(kind == CHROMA_MINIMUM          ? make_chroma(body)
          : kind == DIRECTIONAL_RESPONSE  ? make_response(body)
          : kind == PACKED_COLOR_RESPONSE ? make_packed_response(body)
          : kind == VERTEX_MINIMUM        ? make_vertex_minimum(body)
                                          : make_mode(body, kind == MODE_FUSED_SUM));
    DXBCOperand output = destination(0, 240);
    output.type = OPERAND_TYPE_OUTPUT;
    CHECK(append(body,
        USIL_OP_MOV,
        2,
        output,
        tuple(kind == CHROMA_MINIMUM          ? 6
              : kind == DIRECTIONAL_RESPONSE  ? 7
              : kind == PACKED_COLOR_RESPONSE ? 1
              : kind == VERTEX_MINIMUM        ? 10
                                              : 12,
            0xe4u),
        unused,
        unused,
        -1));
    CHECK(append(body, USIL_OP_RET, 0, unused, unused, unused, unused, -1));
    return true;
}

static bool matches(HLSLEmitterContext *ctx, OrderCase kind, int index) {
    return kind == CHROMA_MINIMUM ? hlsl_product_order_reverses_chroma_minimum(ctx, index)
           : kind == DIRECTIONAL_RESPONSE
               ? hlsl_product_order_reverses_directional_response(ctx, index)
           : kind == PACKED_COLOR_RESPONSE
               ? hlsl_product_order_reverses_packed_color_response(ctx, index)
           : kind == VERTEX_MINIMUM ? hlsl_product_order_reverses_vertex_minimum(ctx, index)
                                    : hlsl_product_order_reverses_mode_blend(ctx, index);
}

static bool check_case(unsigned model, OrderCase kind, bool raw) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_color_power_sm%u.dxbc.b64",
        DXBC_BLEND_ORDER_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    Body body;
    CHECK(make_body(&fixture.program, kind, raw, &body));
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&body.program);
    if (!ctx || !matches(ctx, kind, body.target)) {
        fprintf(stderr, "case=%d model=%u raw=%d\n", kind, model, raw);
    }
    CHECK(ctx && matches(ctx, kind, body.target));
    CHECK(!matches(NULL, kind, body.target) && !matches(ctx, kind, -1) &&
          !matches(ctx, kind, body.program.instruction_count));
    if (kind == MODE_SUM) {
        CHECK(matches(ctx, kind, body.first));
    }
    if (kind == MODE_SUM || kind == MODE_FUSED_SUM) {
        CHECK(matches(ctx, kind, body.target + 4));
    }
    for (int node = body.first; node <= body.last; ++node) {
        USILInstruction *instruction = body.instructions + node;
        const bool saturation = instruction->saturate;
        instruction->precise_mask = 1;
        CHECK(!matches(ctx, kind, body.target));
        instruction->precise_mask = 0;
        instruction->saturate = !saturation;
        CHECK(!matches(ctx, kind, body.target));
        instruction->saturate = saturation;
        ctx->skip_instruction[node] = true;
        CHECK(!matches(ctx, kind, body.target));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!matches(ctx, kind, body.target));
        ctx->cfg.instruction_block[node] = block;
    }
    CHECK(matches(ctx, kind, body.target));
    if (kind == MODE_SUM || kind == MODE_FUSED_SUM) {
        DXBCOperand *modes = body.instructions[body.target + 1].operands + 2;
        modes->imm_values[2] = modes->immediate_words[2] = 4;
        CHECK(!matches(ctx, kind, body.target));
        modes->imm_values[2] = modes->immediate_words[2] = 3;
        const int variable =
            ctx->ssa.operand_ssa_vars[((size_t)body.target * DXBC_MAX_OPERANDS + 1u) * 4u];
        CHECK(variable >= 0);
        const int definition = ctx->ssa.ssa_var_defs[variable];
        ctx->ssa.ssa_var_defs[variable] = HLSL_DEFINITION_UNKNOWN;
        CHECK(!matches(ctx, kind, body.target));
        ctx->ssa.ssa_var_defs[variable] = definition;
    }
    body.program.has_parsed_signature_authority = false;
    CHECK(!matches(ctx, kind, body.target));
    body.program.has_parsed_signature_authority = true;
    test_hlsl_analysis_destroy(ctx);

    for (unsigned mutation = 0; mutation < 4; ++mutation) {
        const int offset = kind == CHROMA_MINIMUM          ? (int)mutation - 1
                           : kind == VERTEX_MINIMUM        ? (int)mutation - 3
                           : kind == DIRECTIONAL_RESPONSE  ? (int)mutation - 2
                           : kind == PACKED_COLOR_RESPONSE ? (mutation < 3 ? (int)mutation : 1)
                                                           : (int)mutation + 2;
        USILInstruction *instruction = body.instructions + body.target + offset;
        const int operand = kind == DIRECTIONAL_RESPONSE && mutation == 3    ? 2
                            : kind == PACKED_COLOR_RESPONSE && mutation == 3 ? 3
                                                                             : 1;
        DXBCOperand *source = instruction->operands + operand;
        const DXBCOperand saved = *source;
        *source = scalar(12, 2);
        ctx = test_hlsl_analysis_create(&body.program);
        CHECK(ctx && !matches(ctx, kind, body.target));
        test_hlsl_analysis_destroy(ctx);
        *source = saved;
    }
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    StringBuilder repeated;
    sb_init(&source);
    sb_init(&repeated);
    CHECK(hlsl_emit_with_options(&body.program, &source, NULL, NULL, NULL, &options));
    CHECK(hlsl_emit_with_options(&body.program, &repeated, NULL, NULL, NULL, &options));
    CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
    static const char *expressions[2][6] = {{"r2.xyz + r1.xyz",
                                                "r3.xyz * r4.xyz",
                                                "min(r6.w, r6.y)",
                                                "r4.x * r3.x",
                                                "r2.xyz * r1.xyw",
                                                "min(r10.xyw, r2.xyz)"},
        {"asfloat(r2.xyz) + asfloat(r1.xyz)",
            "asfloat(r3.xyz) * asfloat(r4.xyz)",
            "min(asfloat(r6.w), asfloat(r6.y))",
            "asfloat(r4.x) * asfloat(r3.x)",
            "asfloat(r2.xyz) * asfloat(r1.xyw)",
            "min(asfloat(r10.xyw), asfloat(r2.xyz))"}};
    CHECK(strstr(source.buf, expressions[raw][kind]));
    sb_free(&repeated);
    sb_free(&source);
    if (kind == MODE_SUM && raw) {
        Body reversed;
        CHECK(make_body(&fixture.program, kind, true, &reversed));
        USILInstruction *product = reversed.instructions + reversed.target;
        const DXBCOperand left = product->operands[1];
        product->operands[1] = product->operands[2];
        product->operands[2] = left;
        ctx = test_hlsl_analysis_create(&reversed.program);
        CHECK(ctx);
        CHECK(!hlsl_product_order_reverses_mode_blend(ctx, reversed.target));
        CHECK(hlsl_product_order_reverses_mode_blend(ctx, reversed.target + 4));
        ctx->skip_instruction[reversed.target + 4] = true;
        CHECK(!hlsl_product_order_reverses_mode_blend(ctx, reversed.target + 4));
        test_hlsl_analysis_destroy(ctx);
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&reversed.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "max(asfloat(r10.xyz), asfloat(r2.xyz))"));
        sb_free(&source);
        Body shifted;
        CHECK(make_body(&fixture.program, kind, true, &shifted));
        USILInstruction *comparison = shifted.instructions + shifted.target + 1;
        comparison->operands[0] = destination(8, 224);
        DXBCOperand *modes = comparison->operands + 2;
        for (unsigned lane = 0; lane < 4; ++lane) {
            modes->imm_values[lane] = modes->immediate_words[lane] = lane;
        }
        shifted.instructions[shifted.target + 2].operands[1] = scalar(8, 1);
        shifted.instructions[shifted.target + 5].operands[1] = scalar(8, 2);
        shifted.instructions[shifted.target + 6].operands[1] = scalar(8, 3);
        ctx = test_hlsl_analysis_create(&shifted.program);
        CHECK(ctx && hlsl_product_order_reverses_mode_blend(ctx, shifted.first));
        CHECK(hlsl_product_order_reverses_mode_blend(ctx, shifted.target));
        CHECK(hlsl_product_order_reverses_mode_blend(ctx, shifted.target + 4));
        modes->imm_values[0] = modes->immediate_words[0] = 1;
        CHECK(!hlsl_product_order_reverses_mode_blend(ctx, shifted.first));
        modes->imm_values[0] = modes->immediate_words[0] = 0;
        test_hlsl_analysis_destroy(ctx);
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&shifted.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "asfloat(r2.xyz) + asfloat(r1.xyz)"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

typedef enum { BRANCH_ADJACENT, BRANCH_SEPARATED, BRANCH_ORDERED } BranchLayout;

static bool make_branch_body(const USILProgram *interface, BranchLayout layout, Body *body) {
    CHECK(initialize_body(interface, true, body));
    const DXBCOperand unused = {0};
    const DXBCOperand base = tuple(2, layout == BRANCH_ORDERED ? 0x39u : 0xe4u);
    const USILInstruction *sample = NULL;
    for (int node = 0; node < interface->instruction_count; ++node) {
        if (interface->instructions[node].opcode == USIL_OP_SAMPLE) {
            sample = interface->instructions + node;
            break;
        }
    }
    CHECK(sample && sample->operand_count == 4);
    body->first = body->program.instruction_count;
    CHECK(append(body, USIL_OP_IF, 1, scalar(1, 0), unused, unused, unused, -1));
    body->instructions[body->first].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    CHECK(
        append(body, USIL_OP_MUL, 3, destination(7, 112), tuple(3, 9u), tuple(2, 18u), unused, -1));
    CHECK(append(body,
        USIL_OP_MAD,
        4,
        destination(8, 112),
        tuple(2, 9u),
        tuple(3, 18u),
        tuple(7, 0xe4u),
        3));
    CHECK(append(body,
        USIL_OP_SAMPLE,
        4,
        destination(9, 240),
        sample->operands[1],
        sample->operands[2],
        sample->operands[3],
        -1));
    CHECK(append(body, USIL_OP_MUL, 3, destination(4, 16), scalar(9, 0), buffer(1, 2), unused, -1));
    const int remap = body->program.instruction_count;
    CHECK(append(body,
        USIL_OP_ADD,
        3,
        destination(5, 16),
        scalar(4, 0),
        literal(UINT32_C(0x3fa00000)),
        unused,
        1));
    body->instructions[remap].saturate = true;
    body->instructions[remap].operands[1].has_abs = true;
    body->instructions[remap].operands[1].immediate_words[0] = UINT32_C(0xc1);
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(6, 16),
        buffer(0, 1),
        scalar(5, 0),
        literal(UINT32_C(0x3f800000)),
        -1));
    CHECK(append(body, USIL_OP_MOV, 2, destination(9, 112), tuple(8, 0xe4u), unused, unused, -1));
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(10, 112),
        buffer(0, layout == BRANCH_ORDERED ? 3 : 0),
        tuple(9, 0xe4u),
        base,
        -1));
    if (layout == BRANCH_ORDERED) {
        CHECK(append(
            body, USIL_OP_MOVC, 4, destination(11, 112), buffer(1, 0), tuple(9, 0xe4u), base, -1));
    }
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(9, 112),
        buffer(layout == BRANCH_ORDERED ? 1 : 0, 1),
        tuple(9, 0xe4u),
        base,
        -1));
    CHECK(append(body, USIL_OP_ELSE, 0, unused, unused, unused, unused, -1));
    if (layout == BRANCH_ORDERED) {
        CHECK(append(body, USIL_OP_MOV, 2, destination(7, 112), literal(0), unused, unused, -1));
    }
    CHECK(append(body, USIL_OP_MOV, 2, destination(10, 112), base, unused, unused, -1));
    if (layout == BRANCH_ORDERED) {
        CHECK(append(body, USIL_OP_MOV, 2, destination(11, 112), base, unused, unused, -1));
    }
    CHECK(append(body, USIL_OP_MOV, 2, destination(9, 112), base, unused, unused, -1));
    body->last = body->program.instruction_count;
    CHECK(append(body, USIL_OP_MOV, 2, destination(8, 112), literal(0), unused, unused, -1));
    if (layout == BRANCH_SEPARATED) {
        CHECK(append(
            body, USIL_OP_MOV, 2, destination(11, 112), tuple(2, 0xe4u), unused, unused, -1));
    }
    CHECK(append(body, USIL_OP_MOV, 2, destination(4, 16), literal(0), unused, unused, -1));
    CHECK(append(body,
        USIL_OP_MOV,
        2,
        destination(6, 16),
        literal(UINT32_C(0x3f800000)),
        unused,
        unused,
        -1));
    body->target = body->program.instruction_count;
    CHECK(append(body, USIL_OP_ENDIF, 0, unused, unused, unused, unused, -1));
    CHECK(append(body,
        USIL_OP_MAD,
        4,
        destination(12, 112),
        tuple(8, 0xe4u),
        scalar(6, 0),
        scalar(4, 0),
        -1));
    DXBCOperand output = destination(0, 240);
    output.type = OPERAND_TYPE_OUTPUT;
    CHECK(append(body, USIL_OP_MOV, 2, output, tuple(12, 0xe4u), unused, unused, -1));
    CHECK(append(body, USIL_OP_RET, 0, unused, unused, unused, unused, -1));
    return true;
}

static bool check_branch_scale(unsigned model, BranchLayout layout) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_color_power_sm%u.dxbc.b64",
        DXBC_BLEND_ORDER_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    for (unsigned mutation = 0; mutation < 7; ++mutation) {
        Body body;
        CHECK(make_branch_body(&fixture.program, layout, &body));
        if (mutation == 1 || mutation == 2 || mutation == 6) {
            const int node = mutation == 6 ? body.last : body.target - (mutation == 1 ? 1 : 2);
            body.instructions[node].operands[1] = literal(1);
        } else if (mutation == 3) {
            body.instructions[body.first + 5].operands[1] = scalar(2, 0);
        } else if (mutation == 4) {
            body.instructions[body.first + 4].operands[1] = scalar(3, 0);
        } else if (mutation == 5) {
            body.instructions[body.first + 6].operands[1].index_has_immediate[1] = false;
        }
        HLSLEmitterContext *ctx = test_hlsl_analysis_create(&body.program);
        CHECK(ctx);
        HLSLTempLaneFlags flags[16] = {{false}};
        ctx->has_int_temp = flags;
        ctx->has_ftoi_temp = flags;
        ctx->has_deferred_float = flags;
        ctx->has_write_redirect = flags;
        ctx->use_uint_temps = true;
        int claims[BODY_LIMIT];
        for (int node = 0; node < BODY_LIMIT; ++node) {
            claims[node] = -1;
        }
        ctx->compiler_model.claim_owner = claims;
        CHECK(hlsl_cross_product_prepare(ctx) && ctx->cross_product_plan);
        DXBCOperand value = {.register_index = 73, .destination_mask = 48};
        CHECK(!hlsl_product_order_branch_scale(NULL, body.target, &value));
        CHECK(!hlsl_product_order_branch_scale(ctx, -1, &value));
        CHECK(!hlsl_product_order_branch_scale(ctx, body.target, NULL));
        CHECK(hlsl_product_order_branch_scale(ctx, body.target, &value) == (mutation == 0));
        CHECK(mutation == 0 ? value.register_index == 4 && value.destination_mask == 16
                            : value.register_index == 73 && value.destination_mask == 48);
        if (layout == BRANCH_ORDERED) {
            HLSLVectorFallbackOrder order = {.count = 73};
            CHECK(!hlsl_product_order_vector_fallbacks(NULL, body.target, &order));
            CHECK(!hlsl_product_order_vector_fallbacks(ctx, -1, &order));
            CHECK(!hlsl_product_order_vector_fallbacks(ctx, body.target, NULL));
            CHECK(hlsl_product_order_vector_fallbacks(ctx, body.target, &order) == (mutation == 0));
            if (!mutation) {
                const int expected[5] = {7, 10, 11, 9, 8};
                CHECK(order.count == 5);
                for (unsigned item = 0; item < order.count; ++item) {
                    CHECK(order.registers[item] == expected[item]);
                }
            } else {
                CHECK(order.count == 73);
            }
        }
        if (!mutation) {
            int other = 73;
            const int block = ctx->cfg.instruction_block[body.target + 1];
            CHECK(!hlsl_scalar_join_definition(NULL, block, 4, 0, body.target - 2, &other));
            CHECK(!hlsl_scalar_join_definition(ctx, -1, 4, 0, body.target - 2, &other));
            CHECK(!hlsl_scalar_join_definition(ctx, block, 4, 4, body.target - 2, &other));
            CHECK(other == 73);
            CHECK(hlsl_scalar_join_definition(ctx, block, 4, 0, body.target - 2, &other));
            CHECK(other == body.first + 4);
        }
        hlsl_cross_product_dispose(ctx);
        test_hlsl_analysis_destroy(ctx);
        /* The deliberately malformed cbuffer reference is a matcher guard,
         * not a program submitted to the full emitter. */
        if (mutation == 5) {
            continue;
        }
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&body.program, &source, NULL, NULL, NULL, &options));
        CHECK((strstr(source.buf, "r4.x & ~r4.x") != NULL) == (mutation == 0));
        if (!mutation) {
            const char *first = strstr(source.buf, "uint4 r10 = (uint4)0;");
            const char *second = strstr(source.buf, "uint4 r9 = (uint4)0;");
            const char *third = strstr(source.buf, "uint4 r8 = (uint4)0;");
            CHECK(first && second && third && first < second && second < third);
            if (layout == BRANCH_ORDERED) {
                const char *start = strstr(source.buf, "uint4 r7 = (uint4)0;");
                const char *middle = strstr(source.buf, "uint4 r11 = (uint4)0;");
                CHECK(start && middle && start < first && first < middle && middle < second);
            }
        }
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool make_threshold_body(const USILProgram *interface, bool copied, Body *body) {
    CHECK(initialize_body(interface, true, body));
    const DXBCOperand unused = {0};
    body->first = body->program.instruction_count;
    CHECK(append(body, USIL_OP_LT, 3, destination(4, 16), buffer(1, 2), scalar(1, 0), unused, -1));
    CHECK(append(body,
        USIL_OP_AND,
        3,
        destination(4, 16),
        scalar(4, 0),
        literal(UINT32_C(0x3f800000)),
        unused,
        -1));
    CHECK(append(body, USIL_OP_MUL, 3, destination(5, 32), scalar(4, 0), scalar(6, 3), unused, -1));
    CHECK(append(body, USIL_OP_ADD, 3, destination(1, 16), scalar(1, 0), buffer(1, 2), unused, 2));
    const int division = body->program.instruction_count;
    CHECK(append(body, USIL_OP_DIV, 3, destination(1, 16), scalar(1, 0), buffer(1, 3), unused, -1));
    body->instructions[division].saturate = true;
    DXBCOperand *absolute = body->instructions[division].operands + 1;
    absolute->has_abs = true;
    absolute->immediate_words[0] = UINT32_C(0x81);
    absolute->extended_tokens = absolute->immediate_words;
    absolute->extended_token_count = 1;
    CHECK(append(body,
        USIL_OP_ADD,
        3,
        destination(5, 16),
        scalar(1, 0),
        literal(UINT32_C(0x3f800000)),
        unused,
        1));
    body->target = body->program.instruction_count;
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(copied ? 8 : 6, copied ? 80 : 192),
        scalar(3, 1),
        tuple(5, copied ? 1u : 0x10u),
        tuple(6, copied ? 0x23u : 0xb0u),
        -1));
    DXBCOperand output = destination(0, 240);
    output.type = OPERAND_TYPE_OUTPUT;
    CHECK(append(body, USIL_OP_MOV, 2, output, tuple(copied ? 8 : 6, 0xe4u), unused, unused, -1));
    CHECK(append(body, USIL_OP_RET, 0, unused, unused, unused, unused, -1));
    return true;
}

static bool check_threshold_pair(unsigned model, bool copied) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_color_power_sm%u.dxbc.b64",
        DXBC_BLEND_ORDER_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    for (unsigned mutation = 0; mutation < 8; ++mutation) {
        Body body;
        CHECK(make_threshold_body(&fixture.program, copied, &body));
        if (mutation == 1) {
            body.instructions[body.first + 3].operands[2] = buffer(0, 2);
            DXBCOperand *negative = body.instructions[body.first + 3].operands + 2;
            negative->has_neg = true;
            negative->immediate_words[0] = UINT32_C(0x41);
            negative->extended_tokens = negative->immediate_words;
            negative->extended_token_count = 1;
        } else if (mutation == 2) {
            body.instructions[body.first + 1].operands[2] = literal(0);
        } else if (mutation == 3) {
            body.instructions[body.target].operands[3] = tuple(6, 0xe4u);
        } else if (mutation == 4) {
            body.instructions[body.first + 4].saturate = false;
        } else if (mutation == 5) {
            body.instructions[body.first + 2].operands[2] = scalar(2, 2);
        } else if (mutation == 6) {
            body.instructions[body.target].precise_mask = 1;
        }
        HLSLEmitterContext *ctx = test_hlsl_analysis_create(&body.program);
        CHECK(ctx);
        ctx->use_uint_temps = true;
        HLSLTempLaneFlags flags[16] = {{false}};
        ctx->has_int_temp = flags;
        ctx->has_ftoi_temp = flags;
        ctx->has_deferred_float = flags;
        ctx->has_write_redirect = flags;
        if (mutation == 7) {
            flags[6][2] = true;
        }
        CHECK(!hlsl_product_order_reverses_threshold_pair(NULL, body.target));
        CHECK(!hlsl_product_order_reverses_threshold_pair(ctx, -1));
        CHECK(hlsl_product_order_reverses_threshold_pair(ctx, body.target) == (mutation == 0));
        if (!mutation) {
            for (int node = body.first; node <= body.target; ++node) {
                ctx->skip_instruction[node] = true;
                CHECK(!hlsl_product_order_reverses_threshold_pair(ctx, body.target));
                ctx->skip_instruction[node] = false;
                const int block = ctx->cfg.instruction_block[node];
                ctx->cfg.instruction_block[node] = -1;
                CHECK(!hlsl_product_order_reverses_threshold_pair(ctx, body.target));
                ctx->cfg.instruction_block[node] = block;
            }
        }
        test_hlsl_analysis_destroy(ctx);
        if (!mutation) {
            HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
            StringBuilder source;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(&body.program, &source, NULL, NULL, NULL, &options));
            CHECK(strstr(source.buf, copied ? "(r8.xz).yx =" : "(r6.zw).yx ="));
            sb_free(&source);
        }
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool make_fallback_body(const USILProgram *interface, unsigned kind, Body *body) {
    CHECK(initialize_body(interface, true, body));
    const DXBCOperand unused = {0};
    CHECK(append(body, USIL_OP_IF, 1, buffer(0, 0), unused, unused, unused, -1));
    body->instructions[body->program.instruction_count - 1].condition_test =
        DXBC_INSTRUCTION_TEST_NONZERO;
    CHECK(append(body, USIL_OP_MOV, 2, destination(4, 112), tuple(1, 0xe4u), unused, unused, -1));
    CHECK(append(body, USIL_OP_MOV, 2, destination(5, 32), scalar(2, 0), unused, unused, -1));
    CHECK(append(body, USIL_OP_MOV, 2, destination(6, 112), tuple(3, 0xe4u), unused, unused, -1));
    CHECK(append(body, USIL_OP_MOV, 2, destination(7, 64), scalar(1, 0), unused, unused, -1));
    CHECK(append(body, USIL_OP_ELSE, 0, unused, unused, unused, unused, -1));
    body->first = body->program.instruction_count;
    if (kind < 2) {
        CHECK(append(body, USIL_OP_MOV, 2, destination(4, 112), buffer(1, -1), unused, unused, -1));
        CHECK(append(body, USIL_OP_MOV, 2, destination(5, 32), buffer(1, 3), unused, unused, -1));
        if (kind == 1) {
            CHECK(append(
                body, USIL_OP_MOV, 2, destination(6, 112), tuple(3, 0xe4u), unused, unused, -1));
        }
        CHECK(append(body, USIL_OP_MOV, 2, destination(7, 64), literal(0), unused, unused, -1));
        body->target = body->first;
    } else {
        CHECK(append(body, USIL_OP_MOV, 2, destination(5, 32), buffer(1, 2), unused, unused, -1));
        DXBCOperand unit = literal(0);
        unit.swizzle_mode = 1;
        unit.imm_value_count = unit.immediate_word_count = 4;
        for (int lane = 0; lane < 4; ++lane) {
            unit.swizzle[lane] = (uint8_t)lane;
            unit.imm_values[lane] = unit.immediate_words[lane] =
                lane < 3 ? UINT32_C(0x3f800000) : 0;
        }
        CHECK(append(body, USIL_OP_MOV, 2, destination(6, 112), unit, unused, unused, -1));
        body->target = body->first + 1;
    }
    body->last = body->program.instruction_count;
    CHECK(append(body, USIL_OP_ENDIF, 0, unused, unused, unused, unused, -1));
    CHECK(append(
        body, USIL_OP_MUL, 3, destination(8, 112), tuple(4, 0xe4u), scalar(5, 1), unused, -1));
    CHECK(append(
        body, USIL_OP_ADD, 3, destination(8, 112), tuple(8, 0xe4u), tuple(6, 0xe4u), unused, -1));
    DXBCOperand output = destination(0, 240);
    output.type = OPERAND_TYPE_OUTPUT;
    CHECK(append(body, USIL_OP_MOV, 2, output, tuple(8, 0xe4u), unused, unused, -1));
    CHECK(append(body, USIL_OP_RET, 0, unused, unused, unused, unused, -1));
    return true;
}

static bool check_fallback_fields(unsigned model, unsigned kind) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_color_power_sm%u.dxbc.b64",
        DXBC_BLEND_ORDER_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    fixture.program.cbuffers[0].size = 4;
    for (unsigned mutation = 0; mutation < 6; ++mutation) {
        Body body;
        CHECK(make_fallback_body(&fixture.program, kind, &body));
        const int selected = body.first;
        if (mutation == 1) {
            body.instructions[body.target].precise_mask = 1;
        } else if (mutation == 2) {
            body.instructions[body.target].operands[0] = destination(5, 112);
        } else if (mutation == 3) {
            body.instructions[body.first + (kind < 2 ? 1 : 0)].operands[1].index_has_immediate[1] =
                false;
        } else if (mutation == 4) {
            body.instructions[body.last - 1].operands[1] = literal(1);
        }
        HLSLEmitterContext *ctx = test_hlsl_analysis_create(&body.program);
        CHECK(ctx);
        ctx->use_uint_temps = true;
        HLSLTempLaneFlags flags[16] = {{false}};
        ctx->has_int_temp = flags;
        ctx->has_ftoi_temp = flags;
        ctx->has_deferred_float = flags;
        ctx->has_write_redirect = flags;
        if (mutation == 5) {
            flags[body.instructions[selected].operands[0].register_index][kind < 2 ? 0 : 1] = true;
        }
        DXBCOperand value = {.register_index = 73, .destination_mask = 48};
        CHECK(!hlsl_product_order_fallback_field(NULL, body.target, &value));
        CHECK(!hlsl_product_order_fallback_field(ctx, -1, &value));
        CHECK(!hlsl_product_order_fallback_field(ctx, body.target, NULL));
        const bool found = hlsl_product_order_fallback_field(ctx, body.target, &value);
        if (found != (mutation == 0)) {
            fprintf(stderr,
                "fallback model=%u kind=%u mutation=%u found=%d\n",
                model,
                kind,
                mutation,
                found);
        }
        CHECK(found == (mutation == 0));
        CHECK(mutation == 0 ? value.register_index == (kind < 2 ? 4 : 5)
                            : value.register_index == 73 && value.destination_mask == 48);
        if (!mutation && kind < 2) {
            CHECK(hlsl_product_order_fallback_field(ctx, body.first + 1, &value));
            CHECK(value.register_index == 5 && value.destination_mask == 32);
        }
        test_hlsl_analysis_destroy(ctx);
        if (!mutation) {
            HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
            StringBuilder source;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(&body.program, &source, NULL, NULL, NULL, &options));
            CHECK(strstr(source.buf, "r5.y & ~r5.y"));
            if (kind < 2) {
                CHECK(strstr(source.buf, "r4.x & ~r4.x"));
            }
            sb_free(&source);
        }
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool make_relative_body(const USILProgram *interface, bool shifted, Body *body) {
    CHECK(initialize_body(interface, true, body));
    const DXBCOperand unused = {0};
    body->relative_index = scalar(3, shifted ? 1 : 0);
    DXBCOperand relative = buffer(0, -1);
    relative.index_representations[1] = 3;
    relative.rel_op1 = &body->relative_index;
    if (shifted) {
        relative.swizzle[1] = 0;
        relative.swizzle[2] = 1;
        relative.swizzle[3] = 2;
    }
    DXBCOperand input = tuple(1, 0xe4u);
    input.type = OPERAND_TYPE_INPUT;
    if (shifted) {
        input = tuple(1, 0x90u);
        input.type = OPERAND_TYPE_INPUT;
    }
    const DXBCOperand vector = tuple(3, shifted ? 0x39u : 0xe4u);
    const DXBCOperand length = scalar(shifted ? 6 : 3, 3);
    const DXBCOperand length_destination = destination(shifted ? 6 : 3, 128);
    body->first = body->program.instruction_count;
    CHECK(append(
        body, USIL_OP_ADD, 3, destination(3, shifted ? 224 : 112), input, relative, unused, 1));
    CHECK(append(body, USIL_OP_DP3, 3, length_destination, vector, vector, unused, -1));
    CHECK(append(body, USIL_OP_RSQ, 2, length_destination, length, unused, unused, -1));
    body->target = body->program.instruction_count;
    CHECK(append(body,
        USIL_OP_MUL,
        3,
        destination(7, 112),
        shifted ? vector : length,
        shifted ? length : vector,
        unused,
        -1));
    DXBCOperand output = destination(0, 240);
    output.type = OPERAND_TYPE_OUTPUT;
    CHECK(append(body, USIL_OP_MOV, 2, output, tuple(7, 0xe4u), unused, unused, -1));
    CHECK(append(body, USIL_OP_RET, 0, unused, unused, unused, unused, -1));
    return true;
}

static bool check_relative_normal(unsigned model, bool shifted) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_color_power_sm%u.dxbc.b64",
        DXBC_BLEND_ORDER_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    CHECK(fixture.program.cbuffer_count == 1);
    for (unsigned mutation = 0; mutation < 10; ++mutation) {
        fixture.program.cbuffers[0].dynamic_indexed = mutation != 2;
        Body body;
        CHECK(make_relative_body(&fixture.program, shifted, &body));
        if (mutation == 1) {
            body.relative_index.register_index = 2;
            body.relative_index.index_values[0] = 2;
        } else if (mutation == 3) {
            body.instructions[body.first].operands[2].swizzle[shifted ? 1 : 0] = 2;
        } else if (mutation == 4) {
            body.instructions[body.first + 1].operands[2] = tuple(2, 0xe4u);
        } else if (mutation == 5) {
            body.instructions[body.first + 2].operands[1] = scalar(2, 3);
        } else if (mutation == 6) {
            body.instructions[body.target].operands[shifted ? 1 : 2] = tuple(2, 0xe4u);
        } else if (mutation == 7) {
            DXBCOperand *input = body.instructions[body.first].operands + 1;
            input->has_neg = false;
            input->extended_token_count = 0;
            input->extended_tokens = NULL;
        } else if (mutation == 8) {
            body.instructions[body.target].operands[0] = destination(3, 112);
        } else if (mutation == 9) {
            body.relative_index = scalar(2, 3);
        }
        HLSLEmitterContext *ctx = test_hlsl_analysis_create(&body.program);
        CHECK(ctx);
        ctx->use_uint_temps = true;
        HLSLTempLaneFlags flags[16] = {{false}};
        ctx->has_int_temp = flags;
        ctx->has_ftoi_temp = flags;
        ctx->has_deferred_float = flags;
        ctx->has_write_redirect = flags;
        DXBCOperand output = {.register_index = 73, .destination_mask = 48};
        CHECK(!hlsl_product_order_relative_normal(NULL, body.target, &output));
        CHECK(!hlsl_product_order_relative_normal(ctx, -1, &output));
        CHECK(!hlsl_product_order_relative_normal(ctx, body.target, NULL));
        const bool supported = mutation == 0 || mutation == 1 || mutation == 9;
        CHECK(hlsl_product_order_relative_normal(ctx, body.target, &output) == supported);
        CHECK(supported
                  ? output.register_index == 3 && output.destination_mask == (shifted ? 224 : 112)
                  : output.register_index == 73 && output.destination_mask == 48);
        test_hlsl_analysis_destroy(ctx);
        if (mutation == 2) {
            continue;
        }
        StringBuilder source;
        sb_init(&source);
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        CHECK(hlsl_emit_with_options(&body.program, &source, NULL, NULL, NULL, &options));
        CHECK((strstr(source.buf, shifted ? "r3.y & ~r3.y" : "r3.x & ~r3.x") != NULL) == supported);
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

typedef struct {
    Body body;
    int axis;
    int coefficients;
    int dots;
    int products;
} EllipticBody;

static bool make_elliptic_body(const USILProgram *interface, bool paired, EllipticBody *test) {
    Body *body = &test->body;
    CHECK(initialize_body(interface, true, body));
    const DXBCOperand unused = {0};
    CHECK(append(body,
        USIL_OP_MAX,
        3,
        destination(1, 16),
        scalar(1, 0),
        literal(UINT32_C(0x3e000000)),
        unused,
        -1));
    CHECK(append(body,
        USIL_OP_MAX,
        3,
        destination(2, 16),
        scalar(2, 0),
        literal(UINT32_C(0x3e000000)),
        unused,
        -1));
    const DXBCOperand direction = paired ? tuple(11, 0xe4u) : buffer(3, -1);
    CHECK(
        append(body, USIL_OP_DP3, 3, destination(4, 16), tuple(10, 0xe4u), direction, unused, -1));
    CHECK(
        append(body, USIL_OP_DP3, 3, destination(4, 32), tuple(12, 0xe4u), direction, unused, -1));
    test->axis = body->program.instruction_count;
    CHECK(append(body, USIL_OP_MUL, 3, destination(5, 16), scalar(4, 0), scalar(1, 0), unused, -1));
    CHECK(append(body, USIL_OP_MUL, 3, destination(5, 32), scalar(2, 0), scalar(4, 1), unused, -1));
    CHECK(append(
        body, USIL_OP_DP3, 3, destination(6, 128), tuple(5, 0xe4u), tuple(5, 0xe4u), unused, -1));
    CHECK(append(body, USIL_OP_SQRT, 2, destination(6, 128), scalar(6, 3), unused, unused, -1));
    CHECK(append(body, USIL_OP_MUL, 3, destination(8, 16), scalar(6, 3), scalar(8, 2), unused, -1));
    test->coefficients = body->program.instruction_count;
    CHECK(append(body, USIL_OP_MUL, 3, destination(7, 16), scalar(1, 0), buffer(0, 0), unused, -1));
    CHECK(append(body, USIL_OP_MUL, 3, destination(7, 32), scalar(2, 0), buffer(0, 1), unused, -1));
    CHECK(append(body, USIL_OP_MUL, 3, destination(7, 64), scalar(1, 0), buffer(1, 2), unused, -1));
    CHECK(append(body, USIL_OP_MUL, 3, destination(2, 16), scalar(2, 0), buffer(2, 1), unused, -1));
    test->dots = body->program.instruction_count;
    CHECK(append(
        body, USIL_OP_DP3, 3, destination(9, 16), tuple(10, 0xe4u), tuple(3, 0xe4u), unused, -1));
    CHECK(append(body,
        USIL_OP_DP3,
        3,
        destination(paired ? 9 : 10, 32),
        tuple(11, 0xe4u),
        tuple(3, 0xe4u),
        unused,
        -1));
    CHECK(append(
        body, USIL_OP_DP3, 3, destination(10, 128), tuple(12, 0xe4u), tuple(3, 0xe4u), unused, -1));
    CHECK(append(
        body, USIL_OP_DP3, 3, destination(11, 128), tuple(13, 0xe4u), tuple(3, 0xe4u), unused, -1));
    test->products = body->program.instruction_count;
    CHECK(
        append(body, USIL_OP_MUL, 3, destination(12, 16), scalar(7, 1), scalar(7, 0), unused, -1));
    CHECK(
        append(body, USIL_OP_MUL, 3, destination(12, 32), scalar(2, 0), scalar(7, 2), unused, -1));
    if (paired) {
        CHECK(append(
            body, USIL_OP_MUL, 3, destination(14, 48), tuple(7, 1u), tuple(9, 0xe4u), unused, -1));
    } else {
        CHECK(append(
            body, USIL_OP_MUL, 3, destination(14, 16), scalar(7, 1), scalar(9, 0), unused, -1));
        CHECK(append(
            body, USIL_OP_MUL, 3, destination(14, 32), scalar(7, 0), scalar(10, 1), unused, -1));
    }
    CHECK(
        append(body, USIL_OP_MUL, 3, destination(14, 64), scalar(6, 0), scalar(12, 0), unused, -1));
    CHECK(
        append(body, USIL_OP_MUL, 3, destination(15, 16), scalar(2, 0), scalar(10, 3), unused, -1));
    CHECK(
        append(body, USIL_OP_MUL, 3, destination(15, 32), scalar(7, 2), scalar(11, 3), unused, -1));
    CHECK(
        append(body, USIL_OP_MUL, 3, destination(15, 64), scalar(6, 0), scalar(12, 1), unused, -1));
    CHECK(append(
        body, USIL_OP_DP3, 3, destination(1, 64), tuple(14, 0xe4u), tuple(14, 0xe4u), unused, -1));
    CHECK(
        append(body, USIL_OP_DIV, 3, destination(1, 64), scalar(12, 0), scalar(1, 2), unused, -1));
    CHECK(append(
        body, USIL_OP_DP3, 3, destination(1, 128), tuple(15, 0xe4u), tuple(15, 0xe4u), unused, -1));
    CHECK(
        append(body, USIL_OP_DIV, 3, destination(1, 128), scalar(12, 1), scalar(1, 3), unused, -1));
    CHECK(
        append(body, USIL_OP_ADD, 3, destination(14, 128), scalar(1, 2), scalar(1, 3), unused, -1));
    DXBCOperand output = destination(0, 240);
    output.type = OPERAND_TYPE_OUTPUT;
    CHECK(append(body, USIL_OP_MOV, 2, output, tuple(14, 0xe4u), unused, unused, -1));
    CHECK(append(body, USIL_OP_RET, 0, unused, unused, unused, unused, -1));
    return true;
}

static bool scatter_elliptic_coefficients(EllipticBody *test) {
    Body *body = &test->body;
    static const int registers[3] = {7, 8, 1};
    static const unsigned components[3] = {3, 3, 0};
    for (int node = test->coefficients; node < body->program.instruction_count; ++node) {
        USILInstruction *instruction = body->instructions + node;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            DXBCOperand *value = instruction->operands + operand;
            if (value->type != OPERAND_TYPE_TEMP || value->register_index != 7) {
                continue;
            }
            if (!operand) {
                const unsigned lane = value->destination_mask == 16   ? 0
                                      : value->destination_mask == 32 ? 1
                                                                      : 2;
                CHECK(value->destination_mask == (16u << lane));
                *value = destination(registers[lane], 16 << components[lane]);
            } else {
                CHECK(value->swizzle_mode == 2 && value->swizzle[0] < 3);
                const unsigned lane = value->swizzle[0];
                *value = scalar(registers[lane], components[lane]);
            }
        }
    }
    USILInstruction *product = body->instructions + test->products;
    const DXBCOperand first = product->operands[1];
    product->operands[1] = product->operands[2];
    product->operands[2] = first;
    return true;
}

static bool check_elliptic(unsigned model, bool paired, bool scattered) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_color_power_sm%u.dxbc.b64",
        DXBC_BLEND_ORDER_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    CHECK(fixture.program.cbuffer_count == 1);
    /* This controlled body uses three synthetic rows, independently of the
     * borrowed fixture's compiled instruction and cbuffer inventory. */
    fixture.program.cbuffers[0].size = 4;
    for (unsigned mutation = 0; mutation < (scattered ? 12u : paired ? 7u : 10u); ++mutation) {
        EllipticBody test;
        CHECK(make_elliptic_body(&fixture.program, paired, &test));
        if (scattered) {
            CHECK(!paired && scatter_elliptic_coefficients(&test));
        }
        Body *body = &test.body;
        if (mutation == 1) {
            body->instructions[test.coefficients + 1].operands[2] = buffer(1, 1);
        } else if (mutation == 2) {
            body->instructions[test.coefficients + 2].operands[1] = scalar(3, 0);
        } else if (mutation == 3) {
            body->instructions[test.products + 1].operands[2] = scalar(7, 1);
        } else if (mutation == 4) {
            body->instructions[test.dots + 1].operands[2] = tuple(13, 0xe4u);
        } else if (mutation == 5) {
            body->instructions[test.products + (paired ? 8 : 9)].operands[1] = scalar(12, 1);
        } else if (mutation == 6) {
            body->instructions[test.axis].operands[1] = scalar(9, 0);
        } else if (mutation == 7) {
            body->instructions[test.axis - 1].operands[2] = buffer(2, -1);
        } else if (mutation == 8) {
            body->instructions[test.axis - 1].operands[2].swizzle[2] = 0;
        } else if (mutation == 9) {
            DXBCOperand *direction = body->instructions[test.axis - 1].operands + 2;
            direction->has_neg = true;
            direction->immediate_words[0] = UINT32_C(0x41);
            direction->extended_tokens = direction->immediate_words;
            direction->extended_token_count = 1;
        } else if (mutation == 10) {
            body->instructions[test.coefficients].operands[0] = destination(1, 16);
        } else if (mutation == 11) {
            const DXBCOperand left = body->instructions[test.products].operands[1];
            body->instructions[test.products].operands[1] =
                body->instructions[test.products].operands[2];
            body->instructions[test.products].operands[2] = left;
        }
        HLSLEmitterContext *ctx = test_hlsl_analysis_create(&body->program);
        CHECK(ctx);
        ctx->use_uint_temps = true;
        HLSLTempLaneFlags flags[16] = {{false}};
        ctx->has_int_temp = flags;
        ctx->has_ftoi_temp = flags;
        ctx->has_deferred_float = flags;
        ctx->has_write_redirect = flags;
        DXBCOperand coefficient = {.register_index = 73, .destination_mask = 48};
        const bool packet = mutation == 0 || (mutation >= 6 && mutation < 10);
        CHECK(!hlsl_product_order_elliptic_coefficient(NULL, test.coefficients + 1, &coefficient));
        CHECK(!hlsl_product_order_elliptic_coefficient(ctx, -1, &coefficient));
        CHECK(!hlsl_product_order_elliptic_coefficient(ctx, test.coefficients + 1, NULL));
        CHECK(!hlsl_product_order_reverses_elliptic(NULL, test.axis));
        CHECK(!hlsl_product_order_reverses_elliptic(ctx, -1));
        CHECK(hlsl_product_order_elliptic_coefficient(ctx, test.coefficients + 1, &coefficient) ==
              (packet && paired));
        CHECK(packet && paired
                  ? coefficient.register_index == 7 && coefficient.destination_mask == 16
                  : coefficient.register_index == 73 && coefficient.destination_mask == 48);
        CHECK(
            hlsl_product_order_reverses_elliptic(ctx, test.axis) == (mutation == 0 && !scattered));
        CHECK(hlsl_product_order_reverses_elliptic(ctx, test.products) == (packet && !scattered));
        CHECK(hlsl_product_order_reverses_elliptic(ctx, test.products + 1) == packet);
        test_hlsl_analysis_destroy(ctx);
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&body->program, &source, NULL, NULL, NULL, &options));
        CHECK((strstr(source.buf, "r7.x & ~r7.x") != NULL) == (packet && paired));
        if (packet) {
            CHECK(strstr(source.buf,
                scattered ? "asfloat(r1.x) * asfloat(r2.x)" : "asfloat(r7.z) * asfloat(r2.x)"));
        }
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    for (unsigned model = 4; model <= 5; ++model) {
        if (!check_threshold_pair(model, false) || !check_threshold_pair(model, true)) {
            return 1;
        }
        for (unsigned kind = 0; kind < 3; ++kind) {
            if (!check_fallback_fields(model, kind)) {
                return 1;
            }
        }
        if (!check_branch_scale(model, BRANCH_ADJACENT) ||
            !check_branch_scale(model, BRANCH_SEPARATED) ||
            !check_branch_scale(model, BRANCH_ORDERED)) {
            return 1;
        }
        if (!check_relative_normal(model, false) || !check_relative_normal(model, true)) {
            return 1;
        }
        if (!check_elliptic(model, true, false) || !check_elliptic(model, false, false) ||
            !check_elliptic(model, false, true)) {
            return 1;
        }
        for (OrderCase kind = MODE_SUM; kind <= VERTEX_MINIMUM; ++kind) {
            for (unsigned raw = 0; raw < 2; ++raw) {
                if (!check_case(model, kind, raw != 0)) {
                    return 1;
                }
            }
        }
    }
    return 0;
}
