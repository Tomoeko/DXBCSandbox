// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_dot_pair.h"
#include "translation/hlsl_scalar_value.h"
#include "translation/hlsl_source_quality.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static void dispose_analysis(HLSLEmitterContext *ctx) {
    hlsl_dot_pair_dispose(ctx);
    hlsl_dot_pair_dispose(ctx);
    test_hlsl_analysis_destroy(ctx);
}

static bool check_guards(USILProgram *program, bool clamp) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && hlsl_dot_pair_matches(ctx, 0));
    CHECK(!hlsl_dot_pair_matches(ctx, -1));
    CHECK(!hlsl_dot_pair_matches(ctx, program->instruction_count));
    for (int node = 0; node < 3; ++node) {
        USILInstruction *instruction = program->instructions + node;
        instruction->saturate = true;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        instruction->saturate = false;
        instruction->precise_mask = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        instruction->precise_mask = 0;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        ctx->cfg.instruction_block[node] = block;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            DXBCOperand *value = instruction->operands + operand;
            value->has_abs = true;
            CHECK(!hlsl_dot_pair_matches(ctx, 0));
            value->has_abs = false;
            value->min_precision = 1;
            CHECK(!hlsl_dot_pair_matches(ctx, 0));
            value->min_precision = 0;
        }
    }
    if (!clamp) {
        DXBCOperand *row = &program->instructions[0].operands[2];
        const DXBCOperand saved = *row;
        ++row->rel_offset0;
        ++row->index_values[1];
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *row = saved;
        row->swizzle[2] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *row = saved;
        row->index_representations[1] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *row = saved;
        program->cbuffers[0].dynamic_indexed = true;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        program->cbuffers[0].dynamic_indexed = false;
        const int buffer_size = program->cbuffers[0].size;
        program->cbuffers[0].size = saved.rel_offset0;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        program->cbuffers[0].size = buffer_size;
    } else {
        DXBCOperand *shared = &program->instructions[1].operands[2];
        const DXBCOperand saved = *shared;
        shared->register_index = 1;
        shared->index_values[0] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *shared = saved;
        DXBCOperand *limits = &program->instructions[2].operands[2];
        const uint32_t original = limits->imm_values[1];
        static const uint32_t invalid[] = {0x7f800000u, 0x7fc00000u, 0x80000000u};
        for (unsigned index = 0; index < sizeof(invalid) / sizeof(*invalid); ++index) {
            limits->imm_values[1] = limits->immediate_words[1] = invalid[index];
            CHECK(!hlsl_dot_pair_matches(ctx, 0));
        }
        limits->imm_values[1] = limits->immediate_words[1] = original;
        limits->imm_values[0] = limits->immediate_words[0] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        limits->imm_values[0] = limits->immediate_words[0] = 0;
        const DXBCOperand saved_limits = *limits;
        limits->swizzle_mode = 2;
        limits->swizzle[0] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *limits = saved_limits;
    }
    const int root_slot = (2 * DXBC_MAX_OPERANDS + 1) * 4 + (clamp ? 1 : 0);
    const int root = ctx->ssa.operand_ssa_vars[root_slot];
    ctx->ssa.operand_ssa_vars[root_slot] = -1;
    CHECK(!hlsl_dot_pair_matches(ctx, 0));
    ctx->ssa.operand_ssa_vars[root_slot] = root;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_dot_pair_matches(ctx, 0));
    program->has_parsed_signature_authority = true;
    CHECK(hlsl_dot_pair_matches(ctx, 0));
    dispose_analysis(ctx);

    /* A later scratch use cannot be suppressed, even before an overwrite. */
    DXBCOperand *consumer = &program->instructions[3].operands[1];
    const DXBCOperand original = *consumer;
    if (clamp) {
        consumer->type = OPERAND_TYPE_TEMP;
        consumer->register_index = 0;
        consumer->index_values[0] = 0;
        for (unsigned lane = 0; lane < 4; ++lane) {
            consumer->swizzle[lane] = 0;
        }
    } else {
        consumer->swizzle[0] = 2;
    }
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_dot_pair_matches(ctx, 0));
    dispose_analysis(ctx);
    *consumer = original;
    if (clamp) {
        /* The second dot cannot depend on the first dot's result. */
        DXBCOperand *input = &program->instructions[1].operands[1];
        const DXBCOperand saved = *input;
        input->type = OPERAND_TYPE_TEMP;
        input->register_index = 0;
        input->index_values[0] = 0;
        for (unsigned lane = 0; lane < 4; ++lane) {
            input->swizzle[lane] = 0;
        }
        ctx = test_hlsl_analysis_create(program);
        CHECK(ctx && !hlsl_dot_pair_matches(ctx, 0));
        dispose_analysis(ctx);
        *input = saved;
    }
    return true;
}

static bool check_emission(USILProgram *program, bool clamp) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, clamp ? "float2(max(dot(" : "float2(length("));
        CHECK(!strstr(source.buf, "sqrt("));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    return true;
}

static bool load_fixture(unsigned model, const char *kind, HLSLAnalysisFixture *fixture) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_%s_sm%u.dxbc.b64",
        DXBC_DOT_FIXTURE_DIRECTORY,
        kind,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    return test_hlsl_analysis_fixture_load(path, fixture);
}

static bool check_fixture(unsigned model, bool clamp) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, clamp ? "clamped_dot" : "length_pair", &fixture));
    CHECK(check_guards(&fixture.program, clamp) && check_emission(&fixture.program, clamp));
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_zero_fixture(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "zero_dot", &fixture));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx);
    int first = -1;
    for (int index = 0; index < program->instruction_count; ++index) {
        if (hlsl_dot_pair_matches(ctx, index)) {
            CHECK(first < 0);
            first = index;
        }
    }
    CHECK(first >= 0 && program->instructions[first + 3].opcode == USIL_OP_AND);
    for (int node = first; node < first + 4; ++node) {
        USILInstruction *instruction = program->instructions + node;
        instruction->saturate = true;
        CHECK(!hlsl_dot_pair_matches(ctx, first));
        instruction->saturate = false;
        instruction->precise_mask = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, first));
        instruction->precise_mask = 0;
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
        CHECK(!hlsl_dot_pair_matches(ctx, first));
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONE;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_dot_pair_matches(ctx, first));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_dot_pair_matches(ctx, first));
        ctx->cfg.instruction_block[node] = block;
    }
    const int root = hlsl_scalar_variable(ctx, first, 1, 0);
    CHECK(root >= 0 && ctx->ssa.ssa_var_defs[root] == HLSL_DEFINITION_AMBIGUOUS);
    ctx->ssa.ssa_var_defs[root] = HLSL_DEFINITION_UNKNOWN;
    CHECK(!hlsl_dot_pair_matches(ctx, first));
    ctx->ssa.ssa_var_defs[root] = HLSL_DEFINITION_AMBIGUOUS;
    DXBCOperand *zero = &program->instructions[first + 2].operands[2];
    for (unsigned word = 0; word < 4; ++word) {
        zero->imm_values[word] ^= 1;
        zero->immediate_words[word] ^= 1;
        CHECK(!hlsl_dot_pair_matches(ctx, first));
        zero->imm_values[word] ^= 1;
        zero->immediate_words[word] ^= 1;
    }
    CHECK(hlsl_dot_pair_matches(ctx, first));
    dispose_analysis(ctx);

    const DXBCOperand *comparison = &program->instructions[first + 2].operands[0];
    const DXBCOperand *output = &program->instructions[first + 3].operands[0];
    int observed_lane = 0;
    while (!(comparison->destination_mask & (16 << observed_lane)) ||
           (comparison->register_index == output->register_index &&
               (output->destination_mask & (16 << observed_lane)))) {
        ++observed_lane;
    }
    DXBCOperand *observer = &program->instructions[first + 4].operands[1];
    const DXBCOperand saved = *observer;
    observer->register_index = comparison->register_index;
    observer->index_values[0] = (unsigned)comparison->register_index;
    observer->swizzle_mode = 2;
    for (unsigned lane = 0; lane < 4; ++lane) {
        observer->swizzle[lane] = (uint8_t)observed_lane;
    }
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_dot_pair_matches(ctx, first));
    dispose_analysis(ctx);
    *observer = saved;
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "0.0f) && (dot("));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static DXBCOperand affine_temporary(int reg, int mask, const char *swizzle) {
    const char *components = "xyzw";
    DXBCOperand value = {.type = OPERAND_TYPE_TEMP,
        .register_index = reg,
        .register_index_dim = 1,
        .index_has_immediate = {true},
        .index_values = {(uint32_t)reg},
        .destination_mask = (uint8_t)mask,
        .swizzle_mode = 1};
    for (unsigned lane = 0; lane < 4; ++lane) {
        value.swizzle[lane] = (uint8_t)(strchr(components, swizzle[lane]) - components);
    }
    return value;
}

static DXBCOperand affine_literal(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    return (DXBCOperand){.type = OPERAND_TYPE_IMMEDIATE32,
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 3},
        .imm_values = {x, y, z, w},
        .immediate_words = {x, y, z, w},
        .imm_value_count = 4,
        .immediate_word_count = 4};
}

static bool affine_rejected(USILProgram *program) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    const bool rejected = ctx && !hlsl_dot_pair_matches(ctx, 2);
    dispose_analysis(ctx);
    return rejected;
}

static bool check_affine_lengths(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "length_pair", &fixture));
    USILProgram program = fixture.program;
    USILInstruction code[8] = {0};
    USILConstantBuffer buffer = {.reg_idx = 0, .size = 2};
    program.cbuffers = &buffer;
    program.cbuffer_count = program.cbuffer_alloc = 1;
    program.instructions = code;
    program.instruction_count = program.instruction_alloc = 8;
    program.temp_count = 4;
    for (int index = 0; index < 2; ++index) {
        code[index] = (USILInstruction){.opcode = USIL_OP_MOV,
            .operand_count = 2,
            .operands = {affine_temporary(2 + index, 240, "xyzw"),
                affine_literal(UINT32_C(0x3f000000),
                    UINT32_C(0x3f200000),
                    UINT32_C(0x3f600000),
                    UINT32_C(0x3f800000))}};
    }
    code[2] = (USILInstruction){.opcode = USIL_OP_DP3,
        .operand_count = 3,
        .operands = {affine_temporary(0, 128, "xyzw"),
            affine_temporary(2, 0, "xyzx"),
            affine_temporary(2, 0, "xyzx")}};
    static uint32_t negative = 65;
    DXBCOperand center = {.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 0,
        .register_index_dim = 2,
        .index_has_immediate = {true, true},
        .index_values = {0, 1},
        .rel_offset0 = 1,
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 0},
        .has_neg = true,
        .extended_token_count = 1,
        .extended_tokens = &negative};
    code[3] = (USILInstruction){.opcode = USIL_OP_MAD,
        .operand_count = 4,
        .operands = {affine_temporary(0, 112, "xyzw"),
            affine_temporary(3, 0, "xyzx"),
            affine_literal(UINT32_C(0x3f000000), UINT32_C(0x3f000000), UINT32_C(0x3f000000), 0),
            center}};
    code[4] = (USILInstruction){.opcode = USIL_OP_DP3,
        .operand_count = 3,
        .operands = {affine_temporary(0, 16, "xyzw"),
            affine_temporary(0, 0, "xyzx"),
            affine_temporary(0, 0, "xyzx")}};
    code[5] = (USILInstruction){.opcode = USIL_OP_SQRT,
        .operand_count = 2,
        .operands = {affine_temporary(0, 144, "xyzw"), affine_temporary(0, 0, "xxxw")}};
    DXBCOperand output = affine_temporary(0, 240, "xyzw");
    output.type = OPERAND_TYPE_OUTPUT;
    code[6] = (USILInstruction){.opcode = USIL_OP_MOV,
        .operand_count = 2,
        .operands = {output, affine_temporary(0, 0, "xwxw")}};
    code[7].opcode = USIL_OP_RET;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    CHECK(ctx && hlsl_dot_pair_matches(ctx, 2));
    for (int node = 2; node < 6; ++node) {
        code[node].saturate = true;
        CHECK(!hlsl_dot_pair_matches(ctx, 2));
        code[node].saturate = false;
        code[node].precise_mask = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 2));
        code[node].precise_mask = 0;
        code[node].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
        CHECK(!hlsl_dot_pair_matches(ctx, 2));
        code[node].condition_test = DXBC_INSTRUCTION_TEST_NONE;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_dot_pair_matches(ctx, 2));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_dot_pair_matches(ctx, 2));
        ctx->cfg.instruction_block[node] = block;
        for (int operand = 0; operand < code[node].operand_count; ++operand) {
            code[node].operands[operand].has_abs = true;
            CHECK(!hlsl_dot_pair_matches(ctx, 2));
            code[node].operands[operand].has_abs = false;
            code[node].operands[operand].min_precision = 1;
            CHECK(!hlsl_dot_pair_matches(ctx, 2));
            code[node].operands[operand].min_precision = 0;
        }
    }
    buffer.dynamic_indexed = true;
    CHECK(!hlsl_dot_pair_matches(ctx, 2));
    buffer.dynamic_indexed = false;
    buffer.size = 1;
    CHECK(!hlsl_dot_pair_matches(ctx, 2));
    buffer.size = 2;
    code[3].operands[2].immediate_words[0] ^= 1;
    CHECK(!hlsl_dot_pair_matches(ctx, 2));
    code[3].operands[2].immediate_words[0] ^= 1;
    code[3].operands[3].has_neg = false;
    CHECK(!hlsl_dot_pair_matches(ctx, 2));
    code[3].operands[3].has_neg = true;
    CHECK(hlsl_dot_pair_matches(ctx, 2));
    dispose_analysis(ctx);

    const DXBCOperand observed = code[6].operands[1];
    code[6].operands[1] = affine_temporary(0, 0, "ywyw");
    CHECK(affine_rejected(&program));
    code[6].operands[1] = observed;
    const DXBCOperand input = code[3].operands[1];
    code[3].operands[1] = affine_temporary(0, 0, "wwww");
    CHECK(affine_rejected(&program));
    code[3].operands[1] = input;
    code[2].operands[2] = affine_temporary(3, 0, "xyzx");
    CHECK(affine_rejected(&program));
    code[2].operands[2] = code[2].operands[1];
    code[4].operands[2] = affine_temporary(2, 0, "xyzx");
    CHECK(affine_rejected(&program));
    code[4].operands[2] = code[4].operands[1];
    const DXBCOperand roots = code[5].operands[1];
    code[5].operands[1] = affine_temporary(0, 0, "wwww");
    CHECK(affine_rejected(&program));
    code[5].operands[1] = roots;

    for (unsigned order = 0; order < 2; ++order) {
        code[5].operands[1] = order ? affine_temporary(0, 0, "wxxx") : roots;
        for (unsigned readable = 0; readable < 2; ++readable) {
            HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
            options.mode = readable ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
            static const char *const reserved[] = {"dxbc_length_2", "dxbc_length_vector_2"};
            options.reserved_preprocessor_identifiers = reserved;
            options.reserved_preprocessor_identifier_count = 2;
            HLSLSourceQualityResult quality;
            options.source_quality = &quality;
            StringBuilder source;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(&program, &source, NULL, NULL, NULL, &options));
            CHECK(strstr(source.buf, "length(") && strstr(source.buf, " = mad(") &&
                  strstr(source.buf, order ? "float2(dxbc_length_" : "float2(length(") &&
                  !strstr(source.buf, "sqrt(") && !strstr(source.buf, "float dxbc_length_2 =") &&
                  !strstr(source.buf, "float3 dxbc_length_vector_2 ="));
            CHECK(quality.classification != HLSL_SOURCE_QUALITY_CLEAN &&
                  quality.counts.incomplete_units);
            StringBuilder repeated;
            sb_init(&repeated);
            CHECK(hlsl_emit_with_options(&program, &repeated, NULL, NULL, NULL, &options));
            CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
            sb_free(&repeated);
            sb_free(&source);
        }
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    /* Independently authored and compiled released fixtures:
     * SM4: 0c8ba8e3b3d6bef8d37c61a39e414dde8dadedecf7ac27b110fde17a4d86a60a
     * SM5: b6e7e09c54a2cc50fa2a79aad69eb01b0864885775c3490c21ff1397fc2139ac
     * Clamped SM4: 70e22d09ad9acf41d34cc8b04365358e0a5cb6acb9136afbcb99a339af23bb6b
     * Clamped SM5: c6d20a059daeba28d8abb65a072fd208690d2fcb0114a3a002b1a29c59ab04e4 */
    hlsl_dot_pair_dispose(NULL);
    return check_fixture(4, false) && check_fixture(5, false) && check_fixture(4, true) &&
                   check_fixture(5, true) && check_zero_fixture(4) && check_zero_fixture(5) &&
                   check_affine_lengths(4) && check_affine_lengths(5)
               ? 0
               : 1;
}
