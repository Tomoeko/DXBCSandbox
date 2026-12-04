// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_dot_pair.h"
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
    hlsl_dot_pair_dispose(ctx);
    hlsl_dot_pair_dispose(ctx);
    free_hlsl_use_def_graph(ctx);
    free_hlsl_ssa_graph(ctx);
    free_control_flow_graph(ctx);
    free(ctx->skip_instruction);
    free(ctx);
}

static bool check_guards(USILProgram *program, bool clamp) {
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_dot_pair_matches(ctx, 0));
    CHECK(!hlsl_dot_pair_matches(ctx, -1));
    CHECK(!hlsl_dot_pair_matches(ctx, program->instruction_count));
    for (int node = 0; node < 3; ++node) {
        USILInstruction *instruction = program->instructions + node;
        instruction->saturate = true;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        instruction->saturate = false;
        instruction->precise_mask = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        instruction->precise_mask = 0;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        ctx->cfg.instruction_block[node] = block;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            DXBCOperand *value = instruction->operands + operand;
            value->has_abs = true;
            CHECK(!hlsl_dot_pair_matches(ctx, 0));
            value->has_abs = false;
            value->min_precision = 1;
            CHECK(!hlsl_dot_pair_matches(ctx, 0));
            value->min_precision = 0;
        }
    }
    if (!clamp) {
        DXBCOperand *row = &program->instructions[0].operands[2];
        const DXBCOperand saved = *row;
        ++row->rel_offset0;
        ++row->index_values[1];
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *row = saved;
        row->swizzle[2] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *row = saved;
        row->index_representations[1] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *row = saved;
        program->cbuffers[0].dynamic_indexed = true;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        program->cbuffers[0].dynamic_indexed = false;
        const int buffer_size = program->cbuffers[0].size;
        program->cbuffers[0].size = saved.rel_offset0;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        program->cbuffers[0].size = buffer_size;
    } else {
        DXBCOperand *shared = &program->instructions[1].operands[2];
        const DXBCOperand saved = *shared;
        shared->register_index = 1;
        shared->index_values[0] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *shared = saved;
        DXBCOperand *limits = &program->instructions[2].operands[2];
        const uint32_t original = limits->imm_values[1];
        static const uint32_t invalid[] = {0x7f800000u, 0x7fc00000u, 0x80000000u};
        for (unsigned index = 0; index < sizeof(invalid) / sizeof(*invalid); ++index) {
            limits->imm_values[1] = limits->immediate_words[1] = invalid[index];
            CHECK(!hlsl_dot_pair_matches(ctx, 0));
        }
        limits->imm_values[1] = limits->immediate_words[1] = original;
        limits->imm_values[0] = limits->immediate_words[0] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        limits->imm_values[0] = limits->immediate_words[0] = 0;
        const DXBCOperand saved_limits = *limits;
        limits->swizzle_mode = 2;
        limits->swizzle[0] = 1;
        CHECK(!hlsl_dot_pair_matches(ctx, 0));
        *limits = saved_limits;
    }
    const int root_slot = (2 * DXBC_MAX_OPERANDS + 1) * 4 + (clamp ? 1 : 0);
    const int root = ctx->ssa.operand_ssa_vars[root_slot];
    ctx->ssa.operand_ssa_vars[root_slot] = -1;
    CHECK(!hlsl_dot_pair_matches(ctx, 0));
    ctx->ssa.operand_ssa_vars[root_slot] = root;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_dot_pair_matches(ctx, 0));
    program->has_parsed_signature_authority = true;
    CHECK(hlsl_dot_pair_matches(ctx, 0));
    dispose_analysis(ctx);

    /* A later scratch use cannot be suppressed, even before an overwrite. */
    DXBCOperand *consumer = &program->instructions[3].operands[1];
    const DXBCOperand original = *consumer;
    if (clamp) {
        consumer->type = OPERAND_TYPE_TEMP;
        consumer->register_index = 0;
        consumer->index_values[0] = 0;
        for (unsigned lane = 0; lane < 4; ++lane) {
            consumer->swizzle[lane] = 0;
        }
    } else {
        consumer->swizzle[0] = 2;
    }
    ctx = analyze(program);
    CHECK(ctx && !hlsl_dot_pair_matches(ctx, 0));
    dispose_analysis(ctx);
    *consumer = original;
    if (clamp) {
        /* The second dot cannot depend on the first dot's result. */
        DXBCOperand *input = &program->instructions[1].operands[1];
        const DXBCOperand saved = *input;
        input->type = OPERAND_TYPE_TEMP;
        input->register_index = 0;
        input->index_values[0] = 0;
        for (unsigned lane = 0; lane < 4; ++lane) {
            input->swizzle[lane] = 0;
        }
        ctx = analyze(program);
        CHECK(ctx && !hlsl_dot_pair_matches(ctx, 0));
        dispose_analysis(ctx);
        *input = saved;
    }
    return true;
}

static bool check_emission(USILProgram *program, bool clamp) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, clamp ? "float2(max(dot(" : "float2(length("));
        CHECK(!strstr(source.buf, "sqrt("));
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

static bool check_fixture(unsigned model, bool clamp) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_%s_sm%u.dxbc.b64",
        DXBC_DOT_FIXTURE_DIRECTORY,
        clamp ? "clamped_dot" : "length_pair",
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
    CHECK(check_guards(&program, clamp) && check_emission(&program, clamp));
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&semantic);
    dxbc_document_free(&document);
    return true;
}

int main(void) {
    /* Independently authored and compiled released fixtures:
     * SM4: 0c8ba8e3b3d6bef8d37c61a39e414dde8dadedecf7ac27b110fde17a4d86a60a
     * SM5: b6e7e09c54a2cc50fa2a79aad69eb01b0864885775c3490c21ff1397fc2139ac
     * Clamped SM4: 70e22d09ad9acf41d34cc8b04365358e0a5cb6acb9136afbcb99a339af23bb6b
     * Clamped SM5: c6d20a059daeba28d8abb65a072fd208690d2fcb0114a3a002b1a29c59ab04e4 */
    hlsl_dot_pair_dispose(NULL);
    return check_fixture(4, false) && check_fixture(5, false) && check_fixture(4, true) &&
                   check_fixture(5, true)
               ? 0
               : 1;
}
