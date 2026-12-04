// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"
#include "test_fixture.h"

#include <stdlib.h>

void test_hlsl_analysis_fixture_dispose(HLSLAnalysisFixture *fixture) {
    if (fixture) {
        usil_free(&fixture->program);
        dxbc_stage_contract_free(&fixture->contract);
        dxbc_free(&fixture->semantic);
        dxbc_document_free(&fixture->document);
        *fixture = (HLSLAnalysisFixture){0};
    }
}

bool test_hlsl_analysis_fixture_load(const char *path, HLSLAnalysisFixture *fixture) {
    if (!path || !fixture) {
        return false;
    }
    HLSLAnalysisFixture candidate = {0};
    dxbc_document_init(&candidate.document);
    dxbc_stage_contract_init(&candidate.contract);
    uint8_t *bytes = NULL;
    size_t size = 0;
    DXBCDocumentDiagnostic document_diagnostic;
    DXBCStageContractDiagnostic contract_diagnostic;
    const bool loaded =
        test_fixture_decode_base64(path, &bytes, &size) &&
        dxbc_document_parse(&candidate.document, bytes, size, &document_diagnostic) &&
        dxbc_document_decode_semantic(&candidate.document, &candidate.semantic) &&
        dxbc_stage_contract_decode(
            &candidate.document, &candidate.semantic, &candidate.contract, &contract_diagnostic) &&
        usil_translate_with_stage_contract(
            &candidate.program, &candidate.semantic, &candidate.contract);
    if (bytes) {
        mem_free(bytes, size);
    }
    if (!loaded) {
        test_hlsl_analysis_fixture_dispose(&candidate);
        return false;
    }
    *fixture = candidate;
    return true;
}

void test_hlsl_analysis_destroy(HLSLEmitterContext *ctx) {
    if (ctx) {
        free_hlsl_use_def_graph(ctx);
        free_hlsl_ssa_graph(ctx);
        free_control_flow_graph(ctx);
        free(ctx->skip_instruction);
        free(ctx);
    }
}

HLSLEmitterContext *test_hlsl_analysis_create(USILProgram *program) {
    if (!program || !program->instructions || program->instruction_count < 1 ||
        program->instruction_count > 4096 ||
        program->instruction_count > program->instruction_alloc) {
        return NULL;
    }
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
        test_hlsl_analysis_destroy(ctx);
        return NULL;
    }
    return ctx;
}
