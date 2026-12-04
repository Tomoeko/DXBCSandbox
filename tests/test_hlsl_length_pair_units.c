// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_length_pair.h"
#include "translation/hlsl_source_quality.h"
#include "test_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static HLSLEmitterContext *analyze(USILProgram *program) {
    HLSLEmitterContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->program = program;
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    ctx->temp_state_count = program->temp_count;
    ctx->skip_instruction = calloc((size_t)program->instruction_count, sizeof(bool));
    if (!ctx->skip_instruction || !build_control_flow_graph(ctx) || !compute_dominance(&ctx->cfg) ||
        !build_hlsl_ssa_graph(ctx) || !build_hlsl_use_def_graph(ctx)) {
        free_hlsl_use_def_graph(ctx);
        free_hlsl_ssa_graph(ctx);
        free_control_flow_graph(ctx);
        free(ctx->skip_instruction);
        free(ctx);
        return NULL;
    }
    return ctx;
}

static void dispose_analysis(HLSLEmitterContext *ctx) {
    hlsl_length_pair_dispose(ctx);
    hlsl_length_pair_dispose(ctx);
    free_hlsl_use_def_graph(ctx);
    free_hlsl_ssa_graph(ctx);
    free_control_flow_graph(ctx);
    free(ctx->skip_instruction);
    free(ctx);
}

static bool check_guards(USILProgram *program) {
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_length_pair_matches(ctx, 0));
    CHECK(!hlsl_length_pair_matches(ctx, -1));
    CHECK(!hlsl_length_pair_matches(ctx, program->instruction_count));
    for (int node = 0; node < 3; ++node) {
        USILInstruction *instruction = program->instructions + node;
        instruction->saturate = true;
        CHECK(!hlsl_length_pair_matches(ctx, 0));
        instruction->saturate = false;
        instruction->precise_mask = 1;
        CHECK(!hlsl_length_pair_matches(ctx, 0));
        instruction->precise_mask = 0;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_length_pair_matches(ctx, 0));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_length_pair_matches(ctx, 0));
        ctx->cfg.instruction_block[node] = block;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            DXBCOperand *value = instruction->operands + operand;
            value->has_abs = true;
            CHECK(!hlsl_length_pair_matches(ctx, 0));
            value->has_abs = false;
            value->min_precision = 1;
            CHECK(!hlsl_length_pair_matches(ctx, 0));
            value->min_precision = 0;
        }
    }
    DXBCOperand *row = &program->instructions[0].operands[2];
    const DXBCOperand saved = *row;
    ++row->rel_offset0;
    ++row->index_values[1];
    CHECK(!hlsl_length_pair_matches(ctx, 0));
    *row = saved;
    row->swizzle[2] = 1;
    CHECK(!hlsl_length_pair_matches(ctx, 0));
    *row = saved;
    row->index_representations[1] = 1;
    CHECK(!hlsl_length_pair_matches(ctx, 0));
    *row = saved;
    program->cbuffers[0].dynamic_indexed = true;
    CHECK(!hlsl_length_pair_matches(ctx, 0));
    program->cbuffers[0].dynamic_indexed = false;
    const int buffer_size = program->cbuffers[0].size;
    program->cbuffers[0].size = saved.rel_offset0;
    CHECK(!hlsl_length_pair_matches(ctx, 0));
    program->cbuffers[0].size = buffer_size;
    const int root_slot = (2 * DXBC_MAX_OPERANDS + 1) * 4;
    const int root = ctx->ssa.operand_ssa_vars[root_slot];
    ctx->ssa.operand_ssa_vars[root_slot] = -1;
    CHECK(!hlsl_length_pair_matches(ctx, 0));
    ctx->ssa.operand_ssa_vars[root_slot] = root;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_length_pair_matches(ctx, 0));
    program->has_parsed_signature_authority = true;
    CHECK(hlsl_length_pair_matches(ctx, 0));
    dispose_analysis(ctx);

    /* A later use of the second dot's scratch lane cannot be suppressed. */
    DXBCOperand *consumer = &program->instructions[3].operands[1];
    const DXBCOperand original = *consumer;
    consumer->swizzle[0] = 2;
    ctx = analyze(program);
    CHECK(ctx && !hlsl_length_pair_matches(ctx, 0));
    dispose_analysis(ctx);
    *consumer = original;
    return true;
}

static bool check_emission(USILProgram *program) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float2(length(") && !strstr(source.buf, "sqrt("));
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

static bool check_fixture(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_length_pair_sm%u.dxbc.b64",
        DXBC_LENGTH_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    uint8_t *bytes = NULL;
    size_t size = 0;
    CHECK(test_fixture_decode_base64(path, &bytes, &size));
    DXBCDocument document;
    dxbc_document_init(&document);
    DXBCContainer semantic = {0};
    DXBCStageContract contract;
    dxbc_stage_contract_init(&contract);
    USILProgram program = {0};
    DXBCDocumentDiagnostic document_diagnostic;
    DXBCStageContractDiagnostic contract_diagnostic;
    const bool parsed = dxbc_document_parse(&document, bytes, size, &document_diagnostic);
    mem_free(bytes, size);
    CHECK(parsed && dxbc_document_decode_semantic(&document, &semantic));
    CHECK(dxbc_stage_contract_decode(&document, &semantic, &contract, &contract_diagnostic));
    CHECK(usil_translate_with_stage_contract(&program, &semantic, &contract));
    CHECK(check_guards(&program) && check_emission(&program));
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&semantic);
    dxbc_document_free(&document);
    return true;
}

int main(void) {
    /* Independently authored and compiled released fixtures:
     * SM4: 0c8ba8e3b3d6bef8d37c61a39e414dde8dadedecf7ac27b110fde17a4d86a60a
     * SM5: b6e7e09c54a2cc50fa2a79aad69eb01b0864885775c3490c21ff1397fc2139ac */
    hlsl_length_pair_dispose(NULL);
    return check_fixture(4) && check_fixture(5) ? 0 : 1;
}
