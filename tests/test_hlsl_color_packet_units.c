// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_color_packet.h"
#include "translation/hlsl_cross_product.h"
#include "translation/hlsl_declaration_order.h"
#include "translation/hlsl_product_order.h"
#include "translation/hlsl_source_quality.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static DXBCOperand fixed(DXBCOperandType type, int reg) {
    DXBCOperand value = {.type = type, .register_index = reg, .register_index_dim = 1};
    value.index_has_immediate[0] = true;
    value.index_values[0] = (unsigned)reg;
    return value;
}

static DXBCOperand destination(int reg, int mask) {
    DXBCOperand value = fixed(OPERAND_TYPE_TEMP, reg);
    value.destination_mask = (uint8_t)mask;
    return value;
}

static DXBCOperand tuple(int reg, unsigned components) {
    DXBCOperand value = fixed(OPERAND_TYPE_TEMP, reg);
    value.swizzle_mode = 1;
    for (int lane = 0; lane < 4; ++lane) {
        value.swizzle[lane] = (uint8_t)((components >> (2 * lane)) & 3u);
    }
    return value;
}

static DXBCOperand scalar(int reg, unsigned component) {
    DXBCOperand value = fixed(OPERAND_TYPE_TEMP, reg);
    value.swizzle_mode = 2;
    for (int lane = 0; lane < 4; ++lane) {
        value.swizzle[lane] = (uint8_t)component;
    }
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

static DXBCOperand buffer(unsigned row, int component) {
    DXBCOperand value = component < 0 ? tuple(1, 0xe4u) : scalar(1, (unsigned)component);
    value.type = OPERAND_TYPE_CONSTANT_BUFFER;
    value.register_index_dim = 2;
    value.index_has_immediate[1] = true;
    value.index_values[1] = row;
    value.rel_offset0 = (int)row;
    return value;
}

static bool check_permutation(void) {
    static const char components[] = "xyzw";
    const uint32_t logical[4] = {
        UINT32_C(0x80000000), UINT32_C(0x7fc12345), UINT32_C(0xff800000), UINT32_C(0x13579bdf)};
    uint32_t physical[4];
    for (unsigned lane = 0; lane < 4; ++lane) {
        physical[(lane + 3u) % 4u] = logical[lane];
    }
    for (unsigned pattern = 0; pattern < 256; ++pattern) {
        for (unsigned lanes = 1; lanes < 16; ++lanes) {
            DXBCOperand original = tuple(7, pattern);
            DXBCOperand mapped;
            int mask = (int)lanes << 4;
            CHECK(hlsl_color_packet_permute(&original, &mask, &mapped));
            CHECK(mask == (int)(lanes << 4) && original.register_index == mapped.register_index);
            for (int lane = 0; lane < 4; ++lane) {
                if (lanes & (1u << (unsigned)lane)) {
                    CHECK(physical[usil_operand_source_component(&mapped, lane)] ==
                          logical[usil_operand_source_component(&original, lane)]);
                }
            }
        }
    }
    for (int lane = 0; lane < 4; ++lane) {
        DXBCOperand original = scalar(7, (unsigned)lane);
        DXBCOperand mapped;
        int mask = 0;
        CHECK(hlsl_color_packet_permute(&original, &mask, &mapped));
        CHECK(physical[mapped.swizzle[0]] == logical[lane]);
    }
    for (unsigned lanes = 1; lanes < 16; ++lanes) {
        DXBCOperand original = destination(7, (int)lanes << 4);
        DXBCOperand mapped;
        int mask = 0;
        CHECK(hlsl_color_packet_permute(&original, &mask, &mapped) && mask == (int)(lanes << 4));
        char selection[16];
        CHECK(format_swizzle_hlsl(&mapped, mask, false, selection, sizeof(selection)));
        CHECK(selection[0] == '.');
        unsigned next = 1;
        for (unsigned lane = 0; lane < 4; ++lane) {
            if (lanes & (1u << lane)) {
                const char *component = strchr(components, selection[next++]);
                CHECK(component && component < components + 4 &&
                      physical[component - components] == logical[lane]);
            }
        }
    }
    DXBCOperand invalid = destination(7, 240);
    invalid.swizzle_mode = 3;
    DXBCOperand unchanged = {.register_index = 73, .destination_mask = 16};
    int mask = 48;
    CHECK(!hlsl_color_packet_permute(&invalid, &mask, &unchanged));
    CHECK(unchanged.register_index == 73 && unchanged.destination_mask == 16 && mask == 48);
    CHECK(!hlsl_color_packet_permute(NULL, &mask, &unchanged));
    CHECK(!hlsl_color_packet_permute(&invalid, NULL, &unchanged));
    CHECK(!hlsl_color_packet_permute(&invalid, &mask, NULL));
    invalid = tuple(7, 0xe4u);
    mask = 8;
    CHECK(!hlsl_color_packet_permute(&invalid, &mask, &unchanged) && mask == 8);
    mask = 48;
    invalid.swizzle[3] = 4;
    CHECK(!hlsl_color_packet_permute(&invalid, &mask, &unchanged) && mask == 48);
    invalid = destination(7, 0);
    mask = 0;
    CHECK(hlsl_color_packet_permute(&invalid, &mask, &unchanged) && mask == 240);
    CHECK(unchanged.swizzle_mode == 1 && unchanged.swizzle[0] == 3);
    return true;
}

typedef enum {
    CASE_PACKET,
    CASE_PARTIAL,
    CASE_INPLACE,
    CASE_NONZERO,
    CASE_ONE_PAIR,
    CASE_DUPLICATE,
    CASE_CONDITIONAL,
    CASE_OTHER_OUTPUT,
    CASE_ORDERED_PRODUCT,
    CASE_THREE_EXPORTS
} PacketCase;

typedef struct {
    USILProgram program;
    USILInstruction instructions[48];
    int first;
    int exports;
    int copies;
} Body;

static bool append(Body *body,
    USILOpcode opcode,
    int operands,
    DXBCOperand first,
    DXBCOperand second,
    DXBCOperand third,
    DXBCOperand fourth) {
    CHECK(body->program.instruction_count < 48 && operands >= 0 && operands <= 4);
    const int index = body->program.instruction_count++;
    USILInstruction *instruction = body->instructions + index;
    *instruction = (USILInstruction){
        .opcode = opcode, .operand_count = operands, .source_instruction_index = (unsigned)index};
    instruction->operands[0] = first;
    instruction->operands[1] = second;
    instruction->operands[2] = third;
    instruction->operands[3] = fourth;
    snprintf(instruction->original_asm, sizeof(instruction->original_asm), "synthetic %d", index);
    return true;
}

static bool make_body(const USILProgram *interface, PacketCase kind, Body *body) {
    *body = (Body){0};
    /* Only the parsed stage interface is borrowed. This controlled instruction
     * body is an IR/layout test and never a target receipt or certificate. */
    body->program = *interface;
    body->program.instructions = body->instructions;
    body->program.instruction_count = 0;
    body->program.instruction_alloc = 48;
    body->program.temp_count = 16;
    const DXBCOperand unused = {0};
    DXBCOperand input = scalar(1, 2);
    input.type = OPERAND_TYPE_INPUT;
    CHECK(append(body, USIL_OP_AND, 3, destination(3, 16), input, literal(7), unused));
    CHECK(append(
        body, USIL_OP_MOV, 2, destination(1, 240), literal(UINT32_C(0x3f000000)), unused, unused));
    CHECK(append(
        body, USIL_OP_MOV, 2, destination(2, 240), literal(UINT32_C(0x40000000)), unused, unused));
    if (kind == CASE_CONDITIONAL) {
        CHECK(append(body, USIL_OP_IF, 1, scalar(3, 0), unused, unused, unused));
        body->instructions[body->program.instruction_count - 1].condition_test =
            DXBC_INSTRUCTION_TEST_NONZERO;
    }
    body->first = body->program.instruction_count;
    CHECK(append(body,
        USIL_OP_MUL,
        3,
        destination(0, kind == CASE_PARTIAL ? 112 : 240),
        buffer(1, -1),
        tuple(kind == CASE_INPLACE ? 0 : 1, 0xe4u),
        unused));
    if (kind == CASE_ORDERED_PRODUCT) {
        body->instructions[body->first].operands[1] = tuple(1, 0x9cu);
        DXBCOperand color = buffer(1, -1);
        color.swizzle[0] = 0;
        color.swizzle[1] = 3;
        color.swizzle[2] = 1;
        color.swizzle[3] = 2;
        body->instructions[body->first].operands[2] = color;
    }
    if (kind == CASE_DUPLICATE) {
        CHECK(append(
            body, USIL_OP_MUL, 3, destination(0, 240), buffer(1, -1), tuple(1, 0xe4u), unused));
    }
    if (kind == CASE_CONDITIONAL) {
        CHECK(append(body, USIL_OP_ENDIF, 0, unused, unused, unused, unused));
    }
    for (int pair = 0; pair < 2; ++pair) {
        const int value = pair ? 7 : 4;
        const int fallback = pair ? 8 : 5;
        CHECK(append(body,
            USIL_OP_MOVC,
            4,
            destination(value, 16),
            scalar(3, 0),
            scalar(0, 3),
            scalar(0, 0)));
        CHECK(append(body,
            USIL_OP_MOV,
            2,
            destination(value, 32),
            literal(kind == CASE_ONE_PAIR && pair ? 0 : UINT32_C(0x3f800000)),
            unused,
            unused));
        CHECK(
            append(body, USIL_OP_MOV, 2, destination(fallback, 16), scalar(0, 2), unused, unused));
        CHECK(
            append(body, USIL_OP_MOV, 2, destination(fallback, 32), scalar(0, 3), unused, unused));
        CHECK(append(body,
            USIL_OP_MOVC,
            4,
            destination(6, pair ? 144 : 192),
            buffer(0, pair),
            tuple(value, pair ? 1u : 16u),
            tuple(fallback, pair ? 1u : 16u)));
    }
    CHECK(append(body, USIL_OP_IF, 1, scalar(3, 0), unused, unused, unused));
    body->instructions[body->program.instruction_count - 1].condition_test =
        DXBC_INSTRUCTION_TEST_NONZERO;
    CHECK(append(body, USIL_OP_MUL, 3, destination(9, 112), tuple(2, 9u), tuple(1, 18u), unused));
    DXBCOperand negative = tuple(9, 0xe4u);
    uint32_t negative_token = UINT32_C(0x41);
    negative.has_neg = true;
    /* Borrow a token from this body's owned operand storage instead of a
     * temporary pointer; only the extension word is read by the recognizer. */
    const int cross = body->program.instruction_count;
    CHECK(
        append(body, USIL_OP_MAD, 4, destination(10, 112), tuple(1, 9u), tuple(2, 18u), negative));
    body->instructions[cross].operands[3].immediate_words[0] = negative_token;
    body->instructions[cross].operands[3].extended_tokens =
        body->instructions[cross].operands[3].immediate_words;
    body->instructions[cross].operands[3].extended_token_count = 1;
    CHECK(append(body, USIL_OP_MOV, 2, destination(13, 112), tuple(10, 0xe4u), unused, unused));
    body->exports = body->program.instruction_count;
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(14, 112),
        buffer(0, kind == CASE_THREE_EXPORTS ? 3 : 0),
        tuple(13, 0xe4u),
        tuple(2, 0xe4u)));
    if (kind == CASE_THREE_EXPORTS) {
        CHECK(append(body,
            USIL_OP_MOVC,
            4,
            destination(15, 112),
            buffer(1, 0),
            tuple(13, 0xe4u),
            tuple(2, 0xe4u)));
    }
    CHECK(append(body,
        USIL_OP_MOVC,
        4,
        destination(13, 112),
        buffer(kind == CASE_THREE_EXPORTS ? 1 : 0, 1),
        tuple(13, 0xe4u),
        tuple(2, 0xe4u)));
    CHECK(append(body, USIL_OP_ELSE, 0, unused, unused, unused, unused));
    body->copies = body->program.instruction_count;
    CHECK(append(body, USIL_OP_MOV, 2, destination(14, 112), tuple(2, 0xe4u), unused, unused));
    CHECK(append(body, USIL_OP_MOV, 2, destination(13, 112), tuple(2, 0xe4u), unused, unused));
    if (kind == CASE_THREE_EXPORTS) {
        CHECK(append(body, USIL_OP_MOV, 2, destination(15, 112), tuple(2, 0xe4u), unused, unused));
    }
    CHECK(append(body,
        USIL_OP_MOV,
        2,
        destination(10, 112),
        literal(kind == CASE_NONZERO ? 1u : 0u),
        unused,
        unused));
    CHECK(append(body, USIL_OP_ENDIF, 0, unused, unused, unused, unused));
    CHECK(append(body, USIL_OP_MOV, 2, destination(0, 128), scalar(6, 3), unused, unused));
    CHECK(append(body,
        USIL_OP_MAD,
        4,
        destination(11, 112),
        tuple(10, 0xe4u),
        scalar(6, 2),
        tuple(0, 0xe4u)));
    CHECK(
        append(body, USIL_OP_MUL, 3, destination(0, 112), tuple(11, 0xe4u), scalar(0, 3), unused));
    DXBCOperand output = fixed(OPERAND_TYPE_OUTPUT, 0);
    output.destination_mask = 240;
    CHECK(append(body,
        USIL_OP_MOV,
        2,
        output,
        tuple(kind == CASE_OTHER_OUTPUT ? 1 : 0, 0xe4u),
        unused,
        unused));
    CHECK(append(body, USIL_OP_RET, 0, unused, unused, unused, unused));
    for (int index = 0; index < body->program.instruction_count; ++index) {
        CHECK(usil_instruction_shape_valid(&body->program, body->instructions + index));
    }
    return true;
}

static bool check_case(unsigned model, PacketCase kind) {
    const bool packet = kind == CASE_PACKET || kind == CASE_THREE_EXPORTS;
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_color_power_sm%u.dxbc.b64",
        DXBC_COLOR_PACKET_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    Body body;
    CHECK(make_body(&fixture.program, kind, &body));
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&body.program);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    HLSLTempLaneFlags flags[16] = {{false}};
    ctx->has_int_temp = flags;
    ctx->has_ftoi_temp = flags;
    ctx->has_deferred_float = flags;
    ctx->has_write_redirect = flags;
    ctx->compiler_model.claim_owner = malloc((size_t)body.program.instruction_count * sizeof(int));
    CHECK(ctx->compiler_model.claim_owner);
    for (int index = 0; index < body.program.instruction_count; ++index) {
        ctx->compiler_model.claim_owner[index] = -1;
    }
    CHECK(hlsl_cross_product_prepare(ctx));
    CHECK(hlsl_color_packet_orders_product(ctx, body.first) == (kind == CASE_ORDERED_PRODUCT));
    CHECK(!hlsl_color_packet_orders_product(NULL, body.first));
    CHECK(!hlsl_color_packet_orders_product(ctx, -1));
    if (kind == CASE_ORDERED_PRODUCT) {
        body.instructions[body.first].operands[0].register_index = 16;
        CHECK(!hlsl_color_packet_orders_product(ctx, body.first));
        body.instructions[body.first].operands[0].register_index = 0;
        body.instructions[body.first].operands[1].register_index = 16;
        CHECK(!hlsl_color_packet_orders_product(ctx, body.first));
        body.instructions[body.first].operands[1].register_index = 1;
        for (int operand = 1; operand <= 2; ++operand) {
            for (int lane = 0; lane < 4; ++lane) {
                uint8_t *component = body.instructions[body.first].operands[operand].swizzle + lane;
                const uint8_t saved = *component;
                *component = (saved + 1u) % 4u;
                CHECK(!hlsl_color_packet_orders_product(ctx, body.first));
                *component = saved;
            }
        }
        body.instructions[body.first].precise_mask = 1;
        CHECK(!hlsl_color_packet_orders_product(ctx, body.first));
        body.instructions[body.first].precise_mask = 0;
    }
    CHECK(hlsl_color_packet_prepare(ctx));
    CHECK((ctx->color_packet_plan != NULL) == packet);
    DXBCOperand input = tuple(0, 0xe4u);
    DXBCOperand mapped;
    int mask = 240;
    ctx->current_instruction_index = body.first;
    CHECK(hlsl_color_packet_operand(ctx, &input, &mask, &mapped) == 0);
    hlsl_color_packet_begin(ctx);
    CHECK(hlsl_color_packet_operand(ctx, &input, &mask, &mapped) == (packet ? 1 : 0));
    if (packet) {
        CHECK(mapped.swizzle[0] == 3 && mapped.swizzle[1] == 0 && !hlsl_color_packet_prepare(ctx));
        ctx->current_instruction_index = body.first - 1;
        CHECK(hlsl_color_packet_operand(ctx, &input, &mask, &mapped) == 0);
        ctx->current_instruction_index = body.first;
        input.swizzle_mode = 3;
        CHECK(hlsl_color_packet_operand(ctx, &input, &mask, &mapped) == -1);
    }
    hlsl_color_packet_end(ctx);
    CHECK(hlsl_color_packet_operand(ctx, &input, &mask, &mapped) == 0);
    hlsl_color_packet_dispose(ctx);
    hlsl_color_packet_dispose(ctx);
    hlsl_cross_product_dispose(ctx);
    free(ctx->compiler_model.claim_owner);
    ctx->compiler_model.claim_owner = NULL;
    test_hlsl_analysis_destroy(ctx);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    HLSLSourceQualityResult quality;
    options.source_quality = &quality;
    StringBuilder source;
    sb_init(&source);
    CHECK(hlsl_emit_with_options(&body.program, &source, NULL, NULL, NULL, &options));
    CHECK((strstr(source.buf, "r0.wxyz =") != NULL) == packet);
    CHECK((strstr(source.buf, "(r0).xzwy =") != NULL) == (kind == CASE_ORDERED_PRODUCT));
    CHECK(quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
    sb_free(&source);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_declarations(unsigned model, unsigned mutation, bool three_exports) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_color_power_sm%u.dxbc.b64",
        DXBC_COLOR_PACKET_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    Body body;
    CHECK(make_body(&fixture.program, three_exports ? CASE_THREE_EXPORTS : CASE_PACKET, &body));
    if (mutation == 1) {
        body.instructions[body.exports + 1].operands[1] = buffer(0, 0);
    } else if (mutation == 2) {
        body.instructions[body.copies + 1].operands[1] = tuple(1, 0xe4u);
    } else if (mutation == 3) {
        const USILInstruction first = body.instructions[body.copies];
        body.instructions[body.copies] = body.instructions[body.copies + 1];
        body.instructions[body.copies + 1] = first;
    } else if (mutation == 4) {
        body.instructions[body.exports].operands[2] = tuple(1, 0xe4u);
    }
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&body.program);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    HLSLTempLaneFlags flags[16] = {{false}};
    int generations[16] = {0};
    ctx->has_int_temp = flags;
    ctx->has_ftoi_temp = flags;
    ctx->has_deferred_float = flags;
    ctx->has_write_redirect = flags;
    ctx->generation_register_count = 16;
    ctx->reg_max_gen = generations;
    HLSLVectorExportPair pair = {.first = 73, .second = 41};
    CHECK(!hlsl_product_order_vector_exports(NULL, 0, &pair));
    CHECK(!hlsl_product_order_vector_exports(ctx, -1, &pair));
    CHECK(!hlsl_product_order_vector_exports(ctx, body.exports, NULL));
    const bool matched = hlsl_product_order_vector_exports(ctx, body.exports, &pair);
    CHECK(matched == (mutation == 0));
    if (matched) {
        CHECK(pair.first == 14 && pair.second == 13);
        generations[13] = 1;
        CHECK(hlsl_declaration_order_prepare(ctx) && !ctx->declaration_order_plan);
        generations[13] = 0;
    } else {
        CHECK(pair.first == 73 && pair.second == 41);
    }
    CHECK(hlsl_declaration_order_prepare(ctx));
    CHECK((ctx->declaration_order_plan != NULL) == (mutation == 0));
    bool emitted[16] = {false};
    for (int ordinal = 0; ordinal < 16; ++ordinal) {
        const int reg = hlsl_declaration_order_register(ctx, ordinal);
        CHECK(reg >= 0 && reg < 16 && !emitted[reg]);
        emitted[reg] = true;
        CHECK(reg == (!mutation && ordinal == 13 ? 14 : !mutation && ordinal == 14 ? 13 : ordinal));
    }
    hlsl_declaration_order_dispose(ctx);
    hlsl_declaration_order_dispose(ctx);
    CHECK(hlsl_declaration_order_register(ctx, 13) == 13);
    test_hlsl_analysis_destroy(ctx);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    sb_init(&source);
    CHECK(hlsl_emit_with_options(&body.program, &source, NULL, NULL, NULL, &options));
    const char *first = strstr(source.buf, "uint4 r14 = (uint4)0;");
    const char *second = strstr(source.buf, "uint4 r13 = (uint4)0;");
    CHECK(first && second && (first < second) == (mutation == 0));
    sb_free(&source);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    hlsl_color_packet_dispose(NULL);
    if (hlsl_color_packet_prepare(NULL) || !check_permutation()) {
        return 1;
    }
    for (unsigned model = 4; model <= 5; ++model) {
        for (PacketCase kind = CASE_PACKET; kind <= CASE_THREE_EXPORTS; ++kind) {
            if (!check_case(model, kind)) {
                return 1;
            }
        }
        for (unsigned mutation = 0; mutation <= 4; ++mutation) {
            if (!check_declarations(model, mutation, false) ||
                !check_declarations(model, mutation, true)) {
                return 1;
            }
        }
    }
    return 0;
}
