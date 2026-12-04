// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_cubic_color.h"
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

static bool load_fixture(Fixture *fixture, unsigned model) {
    *fixture = (Fixture){0};
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_cubic_color_sm%u.dxbc.b64",
        DXBC_CUBIC_FIXTURE_DIRECTORY,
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
    free_hlsl_use_def_graph(ctx);
    free_hlsl_ssa_graph(ctx);
    free_control_flow_graph(ctx);
    free(ctx->skip_instruction);
    free(ctx);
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
        CHECK(strstr(source.buf, "float3 dxbc_cubic_inputs_0 = "));
        CHECK(strstr(source.buf, "dxbc_cubic_inputs_0.y * 0.375f"));
        CHECK(strstr(source.buf, "dxbc_cubic_inputs_0.y * 0.109375f"));
        CHECK(strstr(source.buf, "dxbc_cubic_inputs_0.z * 1.296875f"));
        CHECK(strstr(source.buf, "dxbc_cubic_cube0_0 * dxbc_cubic_cube0_0") == NULL);
        CHECK(strstr(source.buf, "dxbc_cubic_root0_0 * dxbc_cubic_root0_0 * dxbc_cubic_root0_0"));
        CHECK(strstr(source.buf, "o0.xyz = dxbc_cubic_output_0;"));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture->program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
        const char *reserved = "dxbc_cubic_root1_0";
        options.reserved_preprocessor_identifiers = &reserved;
        options.reserved_preprocessor_identifier_count = 1;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float dxbc_cubic_root1_0_1 = "));
        sb_free(&source);
    }
    return true;
}

static bool check_mutations(Fixture *fixture) {
    USILProgram *program = &fixture->program;
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_cubic_color_matches(ctx, 16));
    CHECK(!hlsl_cubic_color_matches(ctx, -1));
    CHECK(!hlsl_cubic_color_matches(ctx, program->instruction_count));
    for (int index = 0; index <= 16; ++index) {
        USILInstruction *instruction = &program->instructions[index];
        instruction->precise_mask = 1;
        CHECK(!hlsl_cubic_color_matches(ctx, 16));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_cubic_color_matches(ctx, 16));
        instruction->saturate = false;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_cubic_color_matches(ctx, 16));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_cubic_color_matches(ctx, 16));
        ctx->cfg.instruction_block[index] = block;
    }
    DXBCOperand *edge = &program->instructions[3].operands[1];
    const DXBCOperand original_edge = *edge;
    edge->has_abs = true;
    CHECK(!hlsl_cubic_color_matches(ctx, 16));
    *edge = original_edge;
    edge->register_index_dim = 2;
    CHECK(!hlsl_cubic_color_matches(ctx, 16));
    *edge = original_edge;
    const int variable_index = (3 * DXBC_MAX_OPERANDS + 1) * 4;
    const int original_variable = ctx->ssa.operand_ssa_vars[variable_index];
    ctx->ssa.operand_ssa_vars[variable_index] = -1;
    CHECK(!hlsl_cubic_color_matches(ctx, 16));
    ctx->ssa.operand_ssa_vars[variable_index] = original_variable;
    /* Coefficients are decoded data, not a baked-in matrix fingerprint. */
    DXBCOperand *literal = &program->instructions[5].operands[2];
    const DXBCOperand original_literal = *literal;
    literal->imm_values[0] = UINT32_C(0x3ec80000);
    literal->immediate_words[0] = UINT32_C(0x3ec80000);
    CHECK(hlsl_cubic_color_matches(ctx, 16));
    literal->imm_values[0] = UINT32_C(0x7fc00001);
    literal->immediate_words[0] = UINT32_C(0x7fc00001);
    CHECK(!hlsl_cubic_color_matches(ctx, 16));
    literal->imm_values[0] = 0;
    literal->immediate_words[0] = 0;
    CHECK(!hlsl_cubic_color_matches(ctx, 16));
    *literal = original_literal;
    program->has_stage_contract = false;
    CHECK(!hlsl_cubic_color_matches(ctx, 16));
    program->has_stage_contract = true;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_cubic_color_matches(ctx, 16));
    program->has_parsed_signature_authority = true;
    ctx->emit_mode = HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
    CHECK(!hlsl_cubic_color_matches(ctx, 16));
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    CHECK(hlsl_cubic_color_matches(ctx, 16));
    dispose_analysis(ctx);
    /* Observing a cube's scratch after the region prevents its removal. */
    DXBCOperand *consumer = &program->instructions[17].operands[1];
    const DXBCOperand original_consumer = *consumer;
    *consumer = program->instructions[14].operands[1];
    ctx = analyze(program);
    CHECK(ctx && !hlsl_cubic_color_matches(ctx, 16));
    dispose_analysis(ctx);
    *consumer = original_consumer;
    return true;
}

int main(void) {
    /* SHA-256 of independently compiled released fixtures:
     * SM4 3ae85debb79e0392d8e7743b6d20baa4919f2bc76a3da7b1e86b513976345c51
     * SM5 3c73735737364522d97d975a72c05fd439202693be16d3bfb5a75cb6d30fa092 */
    for (unsigned model = 4; model <= 5; ++model) {
        Fixture fixture;
        if (!load_fixture(&fixture, model) || !check_emission(&fixture) ||
            !check_mutations(&fixture)) {
            return 1;
        }
        dispose_fixture(&fixture);
    }
    return 0;
}
