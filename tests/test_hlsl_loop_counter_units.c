// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_loop_counter.h"
#include "translation/hlsl_source_quality.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static bool load(unsigned model, bool live, bool packed, HLSLAnalysisFixture *fixture) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_loop_counter%s_sm%u.dxbc.b64",
        DXBC_LOOP_COUNTER_FIXTURE_DIRECTORY,
        live     ? "_live"
        : packed ? "_packed"
                 : "",
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    return test_hlsl_analysis_fixture_load(path, fixture);
}

static bool check_guards(HLSLAnalysisFixture *fixture, int *matched) {
    USILProgram *program = &fixture->program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_loop_counter_matches(NULL, 0));
    ctx->use_uint_temps = true;
    CHECK(!hlsl_loop_counter_matches(ctx, -1) &&
          !hlsl_loop_counter_matches(ctx, program->instruction_count));
    int loop = -1;
    for (int index = 0; index < program->instruction_count; ++index) {
        if (hlsl_loop_counter_matches(ctx, index)) {
            CHECK(loop < 0);
            loop = index;
        }
    }
    CHECK(loop >= 1);
    const int end = ctx->cfg.instruction_flow[loop].end;
    int increment = -1;
    for (int index = loop - 1; index <= end; ++index) {
        if (program->instructions[index].opcode == USIL_OP_IADD) {
            increment = index;
        }
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_loop_counter_matches(ctx, loop));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_loop_counter_matches(ctx, loop));
        ctx->cfg.instruction_block[index] = block;
    }
    CHECK(increment > loop);
    const int nodes[] = {loop - 1, loop + 1, increment};
    for (unsigned index = 0; index < sizeof(nodes) / sizeof(nodes[0]); ++index) {
        USILInstruction *instruction = program->instructions + nodes[index];
        instruction->precise_mask = 1;
        CHECK(!hlsl_loop_counter_matches(ctx, loop));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_loop_counter_matches(ctx, loop));
        instruction->saturate = false;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            instruction->operands[operand].min_precision = 1;
            CHECK(!hlsl_loop_counter_matches(ctx, loop));
            instruction->operands[operand].min_precision = 0;
        }
    }
    DXBCOperand *zero = program->instructions[loop - 1].operands + 1;
    zero->immediate_words[0] = zero->imm_values[0] = 1;
    CHECK(!hlsl_loop_counter_matches(ctx, loop));
    zero->immediate_words[0] = zero->imm_values[0] = 0;
    DXBCOperand *one = program->instructions[increment].operands + 2;
    one->immediate_words[0] = one->imm_values[0] = 2;
    CHECK(!hlsl_loop_counter_matches(ctx, loop));
    one->immediate_words[0] = one->imm_values[0] = 1;
    ctx->use_uint_temps = false;
    CHECK(!hlsl_loop_counter_matches(ctx, loop));
    ctx->use_uint_temps = true;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_loop_counter_matches(ctx, loop));
    program->has_parsed_signature_authority = true;
    CHECK(hlsl_loop_counter_matches(ctx, loop));
    test_hlsl_analysis_destroy(ctx);
    *matched = loop;
    return true;
}

static bool check_planning(HLSLAnalysisFixture *fixture, int loop, bool conflict) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture->program);
    CHECK(ctx && !hlsl_loop_counter_prepare(NULL));
    ctx->use_uint_temps = true;
    HLSLTempLaneFlags default_storage[16] = {{false}};
    CHECK(fixture->program.temp_count <= 16);
    ctx->has_int_temp = default_storage;
    ctx->has_ftoi_temp = default_storage;
    ctx->has_deferred_float = default_storage;
    ctx->has_write_redirect = default_storage;
    const int count = fixture->program.instruction_count;
    ctx->compiler_model.claim_owner = malloc((size_t)count * sizeof(int));
    CHECK(ctx->compiler_model.claim_owner);
    for (int index = 0; index < count; ++index) {
        ctx->compiler_model.claim_owner[index] = -1;
    }
    if (conflict) {
        ctx->compiler_model.claim_owner[loop + 2] = 0;
    }
    char reserved[96];
    snprintf(reserved, sizeof(reserved), "dxbc_loop_counter_%d", loop);
    ctx->entry_point_name = reserved;
    StringBuilder source;
    sb_init(&source);
    ctx->sb = &source;
    CHECK(analyze_live_ranges(ctx));
    ctx->current_instruction_index = loop - 1;
    CHECK(hlsl_loop_counter_prepare(ctx));
    if (conflict) {
        CHECK(!ctx->loop_counter_plan && hlsl_loop_counter_instruction(ctx, loop - 1) == 0);
        CHECK(ctx->compiler_model.claim_owner[loop - 1] == -1);
    } else {
        CHECK(ctx->loop_counter_plan && !hlsl_loop_counter_prepare(ctx));
        CHECK(hlsl_loop_counter_instruction(ctx, loop - 1) == 1);
        char expected[128];
        snprintf(expected, sizeof(expected), "uint %s_1 = 0u;", reserved);
        CHECK(strstr(source.buf, expected));
        const DXBCOperand *initial = fixture->program.instructions[loop - 1].operands;
        const DXBCOperand *counter = fixture->program.instructions[loop + 1].operands + 1;
        const int lane = counter->swizzle[0];
        const int remaining = initial->destination_mask & ~(16 << lane);
        if (remaining) {
            static const char components[] = "xyzw";
            char suffix[5] = {0};
            int width = 0;
            for (int component = 0; component < 4; ++component) {
                if (remaining & (16 << component)) {
                    suffix[width++] = components[component];
                }
            }
            if (width == 1) {
                snprintf(
                    expected, sizeof(expected), "r%d.%s = 0u;", initial->register_index, suffix);
            } else {
                snprintf(expected,
                    sizeof(expected),
                    "r%d.%s = (uint%d)0;",
                    initial->register_index,
                    suffix,
                    width);
            }
            CHECK(strstr(source.buf, expected));
        }
        CHECK(hlsl_loop_counter_instruction(ctx, loop) == 0);
        source.failed = true;
        const size_t previous_length = source.len;
        CHECK(hlsl_loop_counter_instruction(ctx, loop + 1) == -1 && source.len == previous_length);
    }
    for (int index = 0; index < count; ++index) {
        CHECK(!ctx->skip_instruction[index]);
    }
    hlsl_loop_counter_dispose(ctx);
    hlsl_loop_counter_dispose(ctx);
    free_hlsl_generation_state(ctx);
    free(ctx->compiler_model.claim_owner);
    ctx->compiler_model.claim_owner = NULL;
    sb_free(&source);
    test_hlsl_analysis_destroy(ctx);
    return true;
}

static bool check_emission(HLSLAnalysisFixture *fixture, int loop, bool live) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
        CHECK((strstr(source.buf, "uint dxbc_loop_counter_") != NULL) == !live);
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture->program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
        if (!live) {
            char reserved[96];
            snprintf(reserved, sizeof(reserved), "dxbc_loop_counter_%d", loop);
            const char *identifier = reserved;
            options.reserved_preprocessor_identifiers = &identifier;
            options.reserved_preprocessor_identifier_count = 1;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
            char expected[128];
            snprintf(expected, sizeof(expected), "uint %s_1 = 0u;", reserved);
            CHECK(strstr(source.buf, expected));
            sb_free(&source);
        }
    }
    return true;
}

static bool check_fixture(unsigned model, bool live, bool packed) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load(model, live, packed, &fixture));
    int loop = -1;
    if (live) {
        HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
        CHECK(ctx);
        ctx->use_uint_temps = true;
        for (int index = 0; index < fixture.program.instruction_count; ++index) {
            CHECK(!hlsl_loop_counter_matches(ctx, index));
        }
        test_hlsl_analysis_destroy(ctx);
    } else {
        CHECK(check_guards(&fixture, &loop) && check_planning(&fixture, loop, false) &&
              check_planning(&fixture, loop, true));
        if (packed) {
            DXBCOperand *initial = fixture.program.instructions[loop - 1].operands;
            const int original = initial->destination_mask;
            /* Exercise wider joint zero writes without claiming native receipt
             * coverage for this controlled IR mutation. */
            const int lane = fixture.program.instructions[loop + 1].operands[1].swizzle[0];
            for (unsigned mask = 1; mask < 16; ++mask) {
                if (mask & (1u << (unsigned)lane)) {
                    initial->destination_mask = (uint8_t)(mask << 4u);
                    CHECK(check_planning(&fixture, loop, false));
                }
            }
            initial->destination_mask = (uint8_t)original;
        }
    }
    CHECK(check_emission(&fixture, loop, live));
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    hlsl_loop_counter_dispose(NULL);
    return check_fixture(4, false, false) && check_fixture(5, false, false) &&
                   check_fixture(4, true, false) && check_fixture(5, true, false) &&
                   check_fixture(4, false, true) && check_fixture(5, false, true)
               ? 0
               : 1;
}
