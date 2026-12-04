// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_serial_product.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static bool check_model(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_serial_product_sm%u.dxbc.b64",
        DXBC_SERIAL_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
    CHECK(ctx);
    CHECK(!hlsl_serial_product_fence(NULL, 0) && !hlsl_serial_product_fence(ctx, -1) &&
          !hlsl_serial_product_fence(ctx, fixture.program.instruction_count));
    int first = -1;
    int matches = 0;
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        if (hlsl_serial_product_fence(ctx, index)) {
            if (first < 0) {
                first = index;
            }
            ++matches;
        }
    }
    CHECK(matches == 3 && first >= 0 && !hlsl_serial_product_fence(ctx, first + 3));
    for (int index = first; index < first + 4; ++index) {
        USILInstruction *instruction = fixture.program.instructions + index;
        instruction->saturate = true;
        CHECK(!hlsl_serial_product_fence(ctx, first));
        instruction->saturate = false;
        instruction->precise_mask = 1;
        CHECK(!hlsl_serial_product_fence(ctx, first));
        instruction->precise_mask = 0;
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
        CHECK(!hlsl_serial_product_fence(ctx, first));
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONE;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_serial_product_fence(ctx, first));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_serial_product_fence(ctx, first));
        ctx->cfg.instruction_block[index] = block;
        for (int operand = 0; operand < 3; ++operand) {
            instruction->operands[operand].min_precision = 1;
            CHECK(!hlsl_serial_product_fence(ctx, first));
            instruction->operands[operand].min_precision = 0;
        }
    }
    const uint32_t flags = fixture.program.global_flags;
    const bool has_flags = fixture.program.has_global_flags;
    fixture.program.has_global_flags = true;
    fixture.program.global_flags = 0;
    CHECK(!hlsl_serial_product_fence(ctx, first));
    fixture.program.global_flags = flags;
    fixture.program.has_global_flags = has_flags;
    const int lane = fixture.program.instructions[first].operands[0].destination_mask == 16 ? 0 : 1;
    const size_t use_index = (size_t)first * 4u + (unsigned)lane;
    const unsigned uses = ctx->use_def.definition_use_counts[use_index];
    ctx->use_def.definition_use_counts[use_index] = uses + 1;
    CHECK(!hlsl_serial_product_fence(ctx, first));
    ctx->use_def.definition_use_counts[use_index] = uses;
    CHECK(hlsl_serial_product_fence(ctx, first));
    test_hlsl_analysis_destroy(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        const char *cursor = source.buf;
        int fences = 0;
        while ((cursor = strstr(cursor, " & ~asuint(")) != NULL) {
            ++fences;
            ++cursor;
        }
        CHECK(fences == 3);
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    return check_model(4) && check_model(5) ? 0 : 1;
}
