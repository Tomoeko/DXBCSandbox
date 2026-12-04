// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_packed_complement.h"
#include "translation/hlsl_scalar_value.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static bool check_fixture(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_packed_complement_sm%u.dxbc.b64",
        DXBC_COMPLEMENT_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx);
    int pair = -1;
    for (int node = 0; node < program->instruction_count; ++node) {
        if (hlsl_packed_complement_matches(ctx, node)) {
            CHECK(pair < 0);
            pair = node;
        }
    }
    CHECK(pair >= 0 && !hlsl_packed_complement_matches(NULL, pair) &&
          !hlsl_packed_complement_matches(ctx, -1) &&
          !hlsl_packed_complement_matches(ctx, program->instruction_count));
    USILInstruction *instruction = program->instructions + pair;
    instruction->precise_mask = 1;
    CHECK(!hlsl_packed_complement_matches(ctx, pair));
    instruction->precise_mask = 0;
    instruction->saturate = true;
    CHECK(!hlsl_packed_complement_matches(ctx, pair));
    instruction->saturate = false;
    instruction->condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    CHECK(!hlsl_packed_complement_matches(ctx, pair));
    instruction->condition_test = DXBC_INSTRUCTION_TEST_NONE;
    ctx->skip_instruction[pair] = true;
    CHECK(!hlsl_packed_complement_matches(ctx, pair));
    ctx->skip_instruction[pair] = false;
    const int block = ctx->cfg.instruction_block[pair];
    ctx->cfg.instruction_block[pair] = -1;
    CHECK(!hlsl_packed_complement_matches(ctx, pair));
    ctx->cfg.instruction_block[pair] = block;
    for (int operand = 0; operand < 3; ++operand) {
        instruction->operands[operand].has_abs = true;
        CHECK(!hlsl_packed_complement_matches(ctx, pair));
        instruction->operands[operand].has_abs = false;
    }
    DXBCOperand *source = &instruction->operands[1];
    source->has_neg = false;
    CHECK(!hlsl_packed_complement_matches(ctx, pair));
    source->has_neg = true;
    DXBCOperand *literal = &instruction->operands[2];
    for (int word = 0; word < literal->imm_value_count; ++word) {
        literal->imm_values[word] ^= 1;
        literal->immediate_words[word] ^= 1;
        CHECK(!hlsl_packed_complement_matches(ctx, pair));
        literal->imm_values[word] ^= 1;
        literal->immediate_words[word] ^= 1;
    }
    const int variable = hlsl_scalar_variable(ctx, pair, 1, 0);
    CHECK(variable >= 0);
    const int definition = ctx->ssa.ssa_var_defs[variable];
    ctx->ssa.ssa_var_defs[variable] = HLSL_DEFINITION_UNKNOWN;
    CHECK(!hlsl_packed_complement_matches(ctx, pair));
    ctx->ssa.ssa_var_defs[variable] = definition;
    CHECK(hlsl_packed_complement_matches(ctx, pair));
    test_hlsl_analysis_destroy(ctx);

    const DXBCOperand saved_source = *source;
    source->swizzle_mode = 2;
    for (unsigned lane = 0; lane < 4; ++lane) {
        source->swizzle[lane] = 0;
    }
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_packed_complement_matches(ctx, pair));
    test_hlsl_analysis_destroy(ctx);
    *source = saved_source;
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder output;
        sb_init(&output);
        CHECK(hlsl_emit_with_options(program, &output, NULL, NULL, NULL, &options));
        CHECK(strstr(output.buf, "u_xlat_temp_x = 1.0f - r0.x;") &&
              strstr(output.buf, "u_xlat_temp_y = 1.0f - r0.w;") &&
              strstr(output.buf, "r0.x = u_xlat_temp_x;") &&
              strstr(output.buf, "r0.y = u_xlat_temp_y;"));
        sb_free(&output);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    return check_fixture(4) && check_fixture(5) ? 0 : 1;
}
