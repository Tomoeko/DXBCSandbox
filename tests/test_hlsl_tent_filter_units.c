// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_tent_filter.h"
#include "translation/hlsl_source_quality.h"
#include "test_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

typedef struct {
    DXBCDocument document;
    DXBCContainer semantic;
    DXBCStageContract contract;
    USILProgram program;
} Fixture;

static bool load_fixture(Fixture *fixture) {
    *fixture = (Fixture){0};
    uint8_t *bytes = NULL;
    size_t size = 0;
    CHECK(test_fixture_decode_base64(
        DXBC_TENT_FIXTURE_DIRECTORY "/compiler_tent_filter_context_sm5.dxbc.b64", &bytes, &size));
    dxbc_document_init(&fixture->document);
    dxbc_stage_contract_init(&fixture->contract);
    DXBCDocumentDiagnostic document_diagnostic;
    DXBCStageContractDiagnostic contract_diagnostic;
    const bool parsed = dxbc_document_parse(&fixture->document, bytes, size, &document_diagnostic);
    mem_free(bytes, size);
    CHECK(parsed);
    CHECK(dxbc_document_decode_semantic(&fixture->document, &fixture->semantic));
    CHECK(dxbc_stage_contract_decode(
        &fixture->document, &fixture->semantic, &fixture->contract, &contract_diagnostic));
    CHECK(usil_translate_with_stage_contract(
        &fixture->program, &fixture->semantic, &fixture->contract));
    return true;
}

static void dispose_fixture(Fixture *fixture) {
    usil_free(&fixture->program);
    dxbc_stage_contract_free(&fixture->contract);
    dxbc_free(&fixture->semantic);
    dxbc_document_free(&fixture->document);
}

static void dispose_analysis(HLSLEmitterContext *ctx) {
    if (ctx) {
        hlsl_tent_filter_dispose(ctx);
        free_hlsl_use_def_graph(ctx);
        free_hlsl_ssa_graph(ctx);
        free_control_flow_graph(ctx);
        free(ctx->skip_instruction);
        free(ctx);
    }
}

static HLSLEmitterContext *analyze(USILProgram *program) {
    HLSLEmitterContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->program = program;
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    ctx->temp_state_count = program->temp_count;
    ctx->skip_instruction =
        calloc((size_t)program->instruction_count, sizeof(*ctx->skip_instruction));
    if (!ctx->skip_instruction || !build_control_flow_graph(ctx) || !compute_dominance(&ctx->cfg) ||
        !build_hlsl_ssa_graph(ctx) || !build_hlsl_use_def_graph(ctx)) {
        dispose_analysis(ctx);
        return NULL;
    }
    return ctx;
}

static bool check_emission(Fixture *fixture) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "dxbc_tent_filter(float3("));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture->program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    return true;
}

static bool check_mutations(Fixture *fixture) {
    USILProgram *program = &fixture->program;
    HLSLEmitterContext *ctx = analyze(program);
    const int first = 4;
    CHECK(ctx && hlsl_tent_filter_matches(ctx, first));
    CHECK(!hlsl_tent_filter_matches(ctx, -1));
    CHECK(!hlsl_tent_filter_matches(ctx, program->instruction_count));
    for (int index = first; index < first + 39; ++index) {
        USILInstruction *instruction = &program->instructions[index];
        instruction->precise_mask = 1;
        CHECK(!hlsl_tent_filter_matches(ctx, first));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_tent_filter_matches(ctx, first));
        instruction->saturate = false;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_tent_filter_matches(ctx, first));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_tent_filter_matches(ctx, first));
        ctx->cfg.instruction_block[index] = block;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            DXBCOperand *value = &instruction->operands[operand];
            const DXBCOperand saved = *value;
            value->min_precision = 1;
            CHECK(!hlsl_tent_filter_matches(ctx, first));
            *value = saved;
            value->has_abs = true;
            CHECK(!hlsl_tent_filter_matches(ctx, first));
            *value = saved;
            value->rel_op0 = value;
            CHECK(!hlsl_tent_filter_matches(ctx, first));
            *value = saved;
            value->register_index_dim = 3;
            CHECK(!hlsl_tent_filter_matches(ctx, first));
            *value = saved;
            if (value->type == OPERAND_TYPE_IMMEDIATE32) {
                for (int word = 0; word < value->immediate_word_count; ++word) {
                    value->imm_values[word] ^= 1u;
                    value->immediate_words[word] ^= 1u;
                    CHECK(!hlsl_tent_filter_matches(ctx, first));
                    *value = saved;
                }
            }
        }
    }
    const size_t edge = ((size_t)(first + 1) * DXBC_MAX_OPERANDS + 1u) * 4u;
    const int saved_edge = ctx->ssa.operand_ssa_vars[edge];
    ctx->ssa.operand_ssa_vars[edge] = -1;
    CHECK(!hlsl_tent_filter_matches(ctx, first));
    ctx->ssa.operand_ssa_vars[edge] = saved_edge;
    program->samplers[0].mode = 0;
    CHECK(!hlsl_tent_filter_matches(ctx, first));
    program->samplers[0].mode = 1;
    program->textures[0].return_types[2] = 3;
    CHECK(!hlsl_tent_filter_matches(ctx, first));
    program->textures[0].return_types[2] = 5;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_tent_filter_matches(ctx, first));
    program->has_parsed_signature_authority = true;
    ctx->emit_mode = HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
    CHECK(!hlsl_tent_filter_matches(ctx, first));
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    CHECK(hlsl_tent_filter_matches(ctx, first));
    dispose_analysis(ctx);

    /* A later observation of a removed center lane prevents ownership. */
    DXBCOperand *consumer = &program->instructions[program->instruction_count - 6].operands[1];
    const DXBCOperand saved_consumer = *consumer;
    consumer->type = OPERAND_TYPE_TEMP;
    consumer->register_index = program->instructions[first].operands[0].register_index;
    consumer->register_index_dim = 1;
    consumer->index_has_immediate[0] = true;
    consumer->index_values[0] = (unsigned)consumer->register_index;
    consumer->swizzle_mode = 1;
    for (int lane = 0; lane < 4; ++lane) {
        consumer->swizzle[lane] = 0;
    }
    ctx = analyze(program);
    CHECK(ctx && !hlsl_tent_filter_matches(ctx, first));
    dispose_analysis(ctx);
    *consumer = saved_consumer;
    return true;
}

int main(void) {
    /* Independently authored and compiled released fixture SHA-256:
     * 594c761480f776093e8f56e90376dc657deafe39e95ad02bb2e11bf3a734cffd */
    Fixture fixture;
    if (!load_fixture(&fixture) || !check_emission(&fixture) || !check_mutations(&fixture)) {
        return 1;
    }
    dispose_fixture(&fixture);
    return 0;
}
