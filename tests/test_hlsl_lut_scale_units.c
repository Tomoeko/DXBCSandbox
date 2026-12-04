// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_lut_scale.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static bool check_guards(USILProgram *program, uint32_t expected) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    uint32_t bits = 0;
    CHECK(ctx && hlsl_lut_scale_reciprocal(ctx, 1, &bits) && bits == expected);
    CHECK(!hlsl_lut_scale_reciprocal(ctx, -1, &bits));
    CHECK(!hlsl_lut_scale_reciprocal(ctx, program->instruction_count, &bits));
    CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, NULL));
    for (int node = 0; node <= 4; ++node) {
        USILInstruction *instruction = program->instructions + node;
        const bool saturation = instruction->saturate;
        instruction->saturate = !saturation;
        bits = UINT32_C(0x12345678);
        CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, &bits) && bits == UINT32_C(0x12345678));
        instruction->saturate = saturation;
        instruction->precise_mask = 1;
        CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, &bits));
        instruction->precise_mask = 0;
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
        CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, &bits));
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONE;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, &bits));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, &bits));
        ctx->cfg.instruction_block[node] = block;
    }
    static const unsigned nodes[3] = {1, 1, 3};
    static const unsigned operands[3] = {2, 3, 2};
    for (unsigned table = 0; table < 3; ++table) {
        DXBCOperand *literal = &program->instructions[nodes[table]].operands[operands[table]];
        for (unsigned word = 0; word < 4; ++word) {
            literal->imm_values[word] ^= 1;
            literal->immediate_words[word] ^= 1;
            CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, &bits));
            literal->imm_values[word] ^= 1;
            literal->immediate_words[word] ^= 1;
        }
    }
    DXBCOperand *source = &program->instructions[2].operands[1];
    const DXBCOperand saved = *source;
    source->swizzle[0] = 0;
    CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, &bits));
    *source = saved;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_lut_scale_reciprocal(ctx, 1, &bits));
    program->has_parsed_signature_authority = true;
    CHECK(hlsl_lut_scale_reciprocal(ctx, 1, &bits) && bits == expected);
    test_hlsl_analysis_destroy(ctx);
    return true;
}

static bool check_emission(USILProgram *program, unsigned resolution) {
    const char *expression = resolution == 8 ? " * 0.125f) + " : " * 0.03125f) + ";
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, expression));
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    return true;
}

static bool check_fixture(unsigned model, unsigned resolution) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_lut_scale_%u_sm%u.dxbc.b64",
        DXBC_LUT_FIXTURE_DIRECTORY,
        resolution,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    CHECK(check_guards(
        &fixture.program, resolution == 8 ? UINT32_C(0x3e000000) : UINT32_C(0x3d000000)));
    CHECK(check_emission(&fixture.program, resolution));
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    return check_fixture(4, 8) && check_fixture(5, 8) && check_fixture(4, 32) &&
                   check_fixture(5, 32)
               ? 0
               : 1;
}
