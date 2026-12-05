// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_color_power.h"
#include "translation/hlsl_scalar_value.h"
#include "translation/hlsl_source_quality.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                                            \
    do {                                                                                            \
        if (!(condition)) {                                                                         \
            fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition);                    \
            return false;                                                                           \
        }                                                                                           \
    } while (0)

static bool load(unsigned model, const char *name, HLSLAnalysisFixture *fixture) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_%s_sm%u.dxbc.b64",
        DXBC_COLOR_POWER_FIXTURE_DIRECTORY,
        name,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    return test_hlsl_analysis_fixture_load(path, fixture);
}

static bool check_guards(HLSLAnalysisFixture *fixture, int *matched) {
    USILProgram *program = &fixture->program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_color_power_matches(NULL, 0) && !hlsl_color_power_matches(ctx, -1) &&
          !hlsl_color_power_matches(ctx, program->instruction_count));
    int first = -1;
    for (int index = 0; index < program->instruction_count; ++index) {
        if (hlsl_color_power_matches(ctx, index)) {
            CHECK(first < 0);
            first = index;
        }
    }
    CHECK(first >= 0);
    for (int index = first; index < first + 3; ++index) {
        USILInstruction *instruction = program->instructions + index;
        instruction->precise_mask = 1;
        CHECK(!hlsl_color_power_matches(ctx, first));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_color_power_matches(ctx, first));
        instruction->saturate = false;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_color_power_matches(ctx, first));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_color_power_matches(ctx, first));
        ctx->cfg.instruction_block[index] = block;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            instruction->operands[operand].min_precision = 1;
            CHECK(!hlsl_color_power_matches(ctx, first));
            instruction->operands[operand].min_precision = 0;
        }
    }
    const int mask = program->instructions[first].operands[0].destination_mask;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(mask & (16 << lane))) {
            continue;
        }
        for (int index = first; index < first + 2; ++index) {
            unsigned *uses = ctx->use_def.definition_use_counts + (size_t)index * 4u + lane;
            CHECK(*uses == 1);
            *uses = 2;
            CHECK(!hlsl_color_power_matches(ctx, first));
            *uses = 1;
        }
    }
    DXBCOperand *factor = program->instructions[first + 1].operands + 2;
    if (factor->type != OPERAND_TYPE_CONSTANT_BUFFER) {
        factor = program->instructions[first + 1].operands + 1;
    }
    CHECK(factor->type == OPERAND_TYPE_CONSTANT_BUFFER);
    factor->index_has_immediate[1] = false;
    CHECK(!hlsl_color_power_matches(ctx, first));
    factor->index_has_immediate[1] = true;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_color_power_matches(ctx, first));
    program->has_parsed_signature_authority = true;
    CHECK(hlsl_color_power_matches(ctx, first));
    test_hlsl_analysis_destroy(ctx);
    *matched = first;
    return true;
}

static bool check_planning(HLSLAnalysisFixture *fixture, int first, bool conflict) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture->program);
    CHECK(ctx && !hlsl_color_power_prepare(NULL));
    const int count = fixture->program.instruction_count;
    HLSLTempLaneFlags default_storage[16] = {{false}};
    CHECK(fixture->program.temp_count <= 16);
    /* The planning-only context borrows default float storage flags. */
    ctx->has_int_temp = default_storage;
    ctx->has_ftoi_temp = default_storage;
    ctx->has_deferred_float = default_storage;
    ctx->has_write_redirect = default_storage;
    ctx->compiler_model.claim_owner = malloc((size_t)count * sizeof(int));
    CHECK(ctx->compiler_model.claim_owner);
    for (int index = 0; index < count; ++index) {
        ctx->compiler_model.claim_owner[index] = -1;
    }
    if (conflict) {
        ctx->compiler_model.claim_owner[first + 1] = 0;
    }
    char reserved[96];
    snprintf(reserved, sizeof(reserved), "dxbc_rgb_power_%d", first);
    ctx->entry_point_name = reserved;
    StringBuilder source;
    sb_init(&source);
    ctx->sb = &source;
    ctx->indent = 4;
    ctx->current_instruction_index = first;
    CHECK(hlsl_color_power_prepare(ctx));
    if (conflict) {
        CHECK(!ctx->color_power_plan && !ctx->skip_instruction[first + 1] &&
              !ctx->skip_instruction[first + 2] && hlsl_color_power_instruction(ctx, first) == 0);
    } else {
        CHECK(ctx->color_power_plan && !hlsl_color_power_prepare(ctx) &&
              ctx->skip_instruction[first + 1] && ctx->skip_instruction[first + 2]);
        CHECK(hlsl_color_power_instruction(ctx, first + 1) == 0);
        source.failed = true;
        const size_t previous_length = source.len;
        CHECK(hlsl_color_power_instruction(ctx, first) == -1 && source.len == previous_length &&
              ctx->current_instruction_index == first);
    }
    hlsl_color_power_dispose(ctx);
    hlsl_color_power_dispose(ctx);
    free(ctx->compiler_model.claim_owner);
    ctx->compiler_model.claim_owner = NULL;
    sb_free(&source);
    test_hlsl_analysis_destroy(ctx);
    return true;
}

static bool check_emission(HLSLAnalysisFixture *fixture, bool eligible) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
        CHECK((strstr(source.buf, " = pow(") != NULL) == eligible);
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture->program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
        if (eligible) {
            int first = 0;
            while (first < fixture->program.instruction_count &&
                   fixture->program.instructions[first].opcode != USIL_OP_LOG) {
                ++first;
            }
            char reserved[96];
            snprintf(reserved, sizeof(reserved), "dxbc_rgb_power_%d", first);
            const char *identifier = reserved;
            options.reserved_preprocessor_identifiers = &identifier;
            options.reserved_preprocessor_identifier_count = 1;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
            char expected[128];
            snprintf(expected, sizeof(expected), "float3 %s_1 = pow(", reserved);
            CHECK(strstr(source.buf, expected));
            sb_free(&source);
        }
    }
    return true;
}

static bool check_fixture(unsigned model, const char *name, bool eligible) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load(model, name, &fixture));
    if (eligible) {
        int first = -1;
        CHECK(check_guards(&fixture, &first) && check_planning(&fixture, first, false) &&
              check_planning(&fixture, first, true));
    } else {
        HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
        CHECK(ctx);
        for (int index = 0; index < fixture.program.instruction_count; ++index) {
            CHECK(!hlsl_color_power_matches(ctx, index));
        }
        test_hlsl_analysis_destroy(ctx);
    }
    CHECK(check_emission(&fixture, eligible));
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    hlsl_color_power_dispose(NULL);
    return check_fixture(4, "color_power", true) && check_fixture(5, "color_power", true) &&
                   check_fixture(4, "color_power_float", true) &&
                   check_fixture(5, "color_power_float", true) &&
                   check_fixture(4, "color_power_live", false) &&
                   check_fixture(5, "color_power_live", false)
               ? 0
               : 1;
}
