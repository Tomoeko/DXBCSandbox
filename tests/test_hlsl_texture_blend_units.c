// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_texture_blend.h"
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

static bool load_named_fixture(Fixture *fixture, const char *kind, unsigned model) {
    *fixture = (Fixture){0};
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_%s_sm%u.dxbc.b64",
        DXBC_TEXTURE_BLEND_FIXTURE_DIRECTORY,
        kind,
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

static bool load_fixture(Fixture *fixture, unsigned model) {
    return load_named_fixture(fixture, "texture_blend", model);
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
        CHECK(strstr(source.buf, "float3 dxbc_texture_blend_base_0 = "));
        CHECK(strstr(source.buf,
            "lerp(1.0f, dxbc_texture_blend_sample_0.rgb, dxbc_texture_blend_sample_0.a)"));
        CHECK(strstr(source.buf, "float4(1.0f, 1.0f, 1.0f, 0.4375f)"));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture->program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
        const char *reserved = "dxbc_texture_blend_sample_0";
        options.reserved_preprocessor_identifiers = &reserved;
        options.reserved_preprocessor_identifier_count = 1;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float4 dxbc_texture_blend_sample_0_1 = "));
        sb_free(&source);
    }
    return true;
}

static bool check_mutations(Fixture *fixture) {
    USILProgram *program = &fixture->program;
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_texture_blend_matches(ctx, 9));
    CHECK(!hlsl_texture_blend_matches(ctx, -1));
    CHECK(!hlsl_texture_blend_matches(ctx, program->instruction_count));
    for (int index = 0; index <= 9; ++index) {
        USILInstruction *instruction = &program->instructions[index];
        instruction->precise_mask = 1;
        CHECK(!hlsl_texture_blend_matches(ctx, 9));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_texture_blend_matches(ctx, 9));
        instruction->saturate = false;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_texture_blend_matches(ctx, 9));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_texture_blend_matches(ctx, 9));
        ctx->cfg.instruction_block[index] = block;
        const uint8_t destination_mask = instruction->operands[0].destination_mask;
        instruction->operands[0].destination_mask = 16;
        CHECK(!hlsl_texture_blend_matches(ctx, 9));
        instruction->operands[0].destination_mask = destination_mask;
    }
    program->samplers[0].mode = 1;
    CHECK(!hlsl_texture_blend_matches(ctx, 9));
    program->samplers[0].mode = 0;
    const uint8_t return_type = program->textures[0].return_types[0];
    program->textures[0].return_types[0] = 4;
    CHECK(!hlsl_texture_blend_matches(ctx, 9));
    program->textures[0].return_types[0] = return_type;
    DXBCOperand *coordinate = &program->instructions[0].operands[1];
    const DXBCOperand saved_coordinate = *coordinate;
    coordinate->has_abs = true;
    CHECK(!hlsl_texture_blend_matches(ctx, 9));
    *coordinate = saved_coordinate;
    coordinate->swizzle[0] = 0;
    CHECK(!hlsl_texture_blend_matches(ctx, 9));
    *coordinate = saved_coordinate;
    DXBCOperand *literal = &program->instructions[2].operands[2];
    const DXBCOperand saved_literal = *literal;
    literal->imm_values[0] ^= 1;
    literal->immediate_words[0] ^= 1;
    CHECK(!hlsl_texture_blend_matches(ctx, 9));
    *literal = saved_literal;
    /* The RGBA scale is decoded data rather than a material fingerprint. */
    DXBCOperand *scale = &program->instructions[6].operands[2];
    const DXBCOperand saved_scale = *scale;
    scale->imm_values[3] = UINT32_C(0x3ef00000);
    scale->immediate_words[3] = UINT32_C(0x3ef00000);
    CHECK(hlsl_texture_blend_matches(ctx, 9));
    scale->imm_values[3] = UINT32_C(0x7fc00001);
    scale->immediate_words[3] = UINT32_C(0x7fc00001);
    CHECK(!hlsl_texture_blend_matches(ctx, 9));
    *scale = saved_scale;
    program->has_stage_contract = false;
    CHECK(!hlsl_texture_blend_matches(ctx, 9));
    program->has_stage_contract = true;
    ctx->emit_mode = HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
    CHECK(!hlsl_texture_blend_matches(ctx, 9));
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    CHECK(hlsl_texture_blend_matches(ctx, 9));
    dispose_analysis(ctx);
    /* A later observer of the additive alpha prevents scratch removal. */
    DXBCOperand *consumer = &program->instructions[10].operands[2];
    const DXBCOperand saved_consumer = *consumer;
    *consumer = program->instructions[7].operands[1];
    ctx = analyze(program);
    CHECK(ctx && !hlsl_texture_blend_matches(ctx, 9));
    dispose_analysis(ctx);
    *consumer = saved_consumer;
    return true;
}

static bool check_packed_output(unsigned model) {
    Fixture fixture;
    CHECK(load_named_fixture(&fixture, "texture_blend_packed", model));
    USILProgram *program = &fixture.program;
    CHECK(program->instructions[11].operands[0].destination_mask == 224);
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_texture_blend_matches(ctx, 11));
    const DXBCOperand saved = program->instructions[11].operands[2];
    program->instructions[11].operands[2].swizzle[2] = 3;
    CHECK(!hlsl_texture_blend_matches(ctx, 11));
    program->instructions[11].operands[2] = saved;
    CHECK(hlsl_texture_blend_matches(ctx, 11));
    dispose_analysis(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "r0.yzw = ") && strstr(source.buf, "dxbc_texture_blend_color_2"));
        sb_free(&source);
    }
    dispose_fixture(&fixture);
    return true;
}

static bool check_external_input(unsigned model) {
    Fixture fixture;
    CHECK(load_named_fixture(&fixture, "texture_blend_external", model));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_texture_blend_matches(ctx, 8));
    DXBCOperand *base = &program->instructions[8].operands[1];
    const DXBCOperand saved = *base;
    base->has_neg = true;
    CHECK(!hlsl_texture_blend_matches(ctx, 8));
    *base = saved;
    base->min_precision = 1;
    CHECK(!hlsl_texture_blend_matches(ctx, 8));
    *base = saved;
    dispose_analysis(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float3 dxbc_texture_blend_base_0 = float3("));
        const char *first_sample = strstr(source.buf, ".Sample(");
        CHECK(first_sample);
        const char *second_sample = strstr(first_sample + 1, ".Sample(");
        CHECK(second_sample && !strstr(second_sample + 1, ".Sample("));
        sb_free(&source);
    }
    /* An input defined inside the owned blend is not an external value. */
    *base = program->instructions[1].operands[0];
    base->destination_mask = 0;
    base->swizzle_mode = 1;
    for (int lane = 0; lane < 4; ++lane) {
        base->swizzle[lane] = (uint8_t)(lane % 3);
    }
    ctx = analyze(program);
    CHECK(ctx && !hlsl_texture_blend_matches(ctx, 8));
    dispose_analysis(ctx);
    *base = saved;
    dispose_fixture(&fixture);
    return true;
}

int main(void) {
    for (unsigned model = 4; model <= 5; ++model) {
        if (!check_packed_output(model) || !check_external_input(model)) {
            return 1;
        }
        Fixture fixture;
        if (!load_fixture(&fixture, model) || !check_emission(&fixture) ||
            !check_mutations(&fixture)) {
            return 1;
        }
        dispose_fixture(&fixture);
    }
    return 0;
}
