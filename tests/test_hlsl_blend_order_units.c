// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_product_order.h"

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
    PACKED_COLOR_RESPONSE
} OrderCase;

typedef struct {
    USILProgram program;
    USILInstruction instructions[32];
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
    CHECK(body->program.instruction_count < 32);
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

static bool make_body(const USILProgram *interface, OrderCase kind, bool raw, Body *body) {
    *body = (Body){0};
    /* Borrow the parsed interface, not its instructions or a native receipt. */
    body->program = *interface;
    body->program.instructions = body->instructions;
    body->program.instruction_count = 0;
    body->program.instruction_alloc = 32;
    body->program.temp_count = 16;
    const DXBCOperand unused = {0};
    for (int reg = 1; reg <= 12; ++reg) {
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
    CHECK(kind == CHROMA_MINIMUM          ? make_chroma(body)
          : kind == DIRECTIONAL_RESPONSE  ? make_response(body)
          : kind == PACKED_COLOR_RESPONSE ? make_packed_response(body)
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
    static const char *expressions[2][5] = {
        {"r2.xyz + r1.xyz", "r3.xyz * r4.xyz", "min(r6.w, r6.y)", "r4.x * r3.x", "r2.xyz * r1.xyw"},
        {"asfloat(r2.xyz) + asfloat(r1.xyz)",
            "asfloat(r3.xyz) * asfloat(r4.xyz)",
            "min(asfloat(r6.w), asfloat(r6.y))",
            "asfloat(r4.x) * asfloat(r3.x)",
            "asfloat(r2.xyz) * asfloat(r1.xyw)"}};
    CHECK(strstr(source.buf, expressions[raw][kind]));
    sb_free(&repeated);
    sb_free(&source);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    for (unsigned model = 4; model <= 5; ++model) {
        for (OrderCase kind = MODE_SUM; kind <= PACKED_COLOR_RESPONSE; ++kind) {
            for (unsigned raw = 0; raw < 2; ++raw) {
                if (!check_case(model, kind, raw != 0)) {
                    return 1;
                }
            }
        }
    }
    return 0;
}
