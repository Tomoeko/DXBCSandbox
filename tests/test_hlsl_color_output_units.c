// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_emitter_internal.h"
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

static bool load_fixture(Fixture *fixture, const char *name, unsigned model) {
    *fixture = (Fixture){0};
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_%s_sm%u.dxbc.b64",
        DXBC_COLOR_FIXTURE_DIRECTORY,
        name,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    uint8_t *bytes = NULL;
    size_t size = 0;
    CHECK(test_fixture_decode_base64(path, &bytes, &size));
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

static bool check_fixture(const char *name, unsigned model) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, name, model));
    const bool blend = !strcmp(name, "unpacked_blend");
    const int output = blend ? 13 : 3;
    CHECK(hlsl_compiler_literal_vector_output_matches(&fixture.program, output));
    if (blend) {
        CHECK(hlsl_compiler_blend_difference_preserves_product(&fixture.program, 9));
    }
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    sb_init(&source);
    CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
    CHECK(strstr(source.buf, "o0.xyz = "));
    CHECK(!strstr(source.buf, "\n    u_xlat_temp_x ="));
    if (blend) {
        CHECK(strstr(source.buf, "mad(-"));
    }
    StringBuilder repeated;
    sb_init(&repeated);
    CHECK(hlsl_emit_with_options(&fixture.program, &repeated, NULL, NULL, NULL, &options));
    CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
    sb_free(&source);
    sb_free(&repeated);
    dispose_fixture(&fixture);
    return true;
}

int main(void) {
    /* Independently compiled released fixture SHA-256:
     * clamped SM4 3ca9ac81f1a1eb38f22cc73686d08e19f436649c88d7c912498e1eae2f3e2134
     * clamped SM5 9d99b17b12799f2617e5620a0ecd9e36f1860b5743fc0f05a46022856db0f26b
     * blend SM4 7b94b33ac015161b19967c090b0542bae3b23f0bb3e181ae58a58c46eb7727e5
     * blend SM5 d56b57a7654fe6f4f823e445529dbea1323855246d72993aa2f8f8dc45557885 */
    for (unsigned model = 4; model <= 5; ++model) {
        if (!check_fixture("clamped_color", model) || !check_fixture("unpacked_blend", model)) {
            return 1;
        }
    }
    return 0;
}
