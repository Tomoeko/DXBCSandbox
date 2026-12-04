// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_emitter_internal.h"
#include "test_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static bool check_fixture(void) {
    uint8_t *bytes = NULL;
    size_t size = 0;
    CHECK(test_fixture_decode_base64(DXBC_THRESHOLD_FIXTURE_DIRECTORY
        "/compiler_threshold_derivative_sm5.dxbc.b64",
        &bytes,
        &size));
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
    CHECK(hlsl_compiler_threshold_derivative_product_preserves_source(&program, 7));
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "ddx_coarse(") && strstr(source.buf, "ddy_coarse("));
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&semantic);
    dxbc_document_free(&document);
    return true;
}

int main(void) {
    /* Independently authored and compiled released fixture SHA-256:
     * 0328f7210a62d78c89f11b2d71acd591e34874a5a900474436b01a29f0bc7bda */
    return check_fixture() ? 0 : 1;
}
