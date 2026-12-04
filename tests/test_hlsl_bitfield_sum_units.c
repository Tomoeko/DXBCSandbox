// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_bitfield_sum.h"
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
        "%s/compiler_bitfield_sum_sm%u.dxbc.b64",
        DXBC_BITFIELD_FIXTURE_DIRECTORY,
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
    if (!build_control_flow_graph(ctx) || !compute_dominance(&ctx->cfg) ||
        !build_hlsl_ssa_graph(ctx) || !build_hlsl_use_def_graph(ctx)) {
        free_hlsl_use_def_graph(ctx);
        free_hlsl_ssa_graph(ctx);
        free_control_flow_graph(ctx);
        free(ctx);
        return NULL;
    }
    return ctx;
}

static void dispose_analysis(HLSLEmitterContext *ctx) {
    free_hlsl_use_def_graph(ctx);
    free_hlsl_ssa_graph(ctx);
    free_control_flow_graph(ctx);
    free(ctx);
}

static bool rejected(HLSLEmitterContext *ctx) {
    HLSLBitfieldSumCandidate candidate = {.first = -73};
    CHECK(!hlsl_bitfield_sum_match(ctx, 1, &candidate) && candidate.first == -73);
    return true;
}

static bool check_positive(void) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, 4));
    HLSLEmitterContext *ctx = analyze(&fixture.program);
    CHECK(ctx);
    HLSLBitfieldSumCandidate candidate;
    CHECK(hlsl_bitfield_sum_match(ctx, 1, &candidate));
    CHECK(candidate.first == 1 && candidate.flags[0].swizzle[0] == 0 &&
          candidate.flags[1].swizzle[0] == 1 && candidate.destination.destination_mask == 16);
    dispose_analysis(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "(float)((asint(r0.x) & 1) + ((asint(r0.y) << 1) & 2))"));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        sb_free(&source);
    }
    dispose_fixture(&fixture);
    return true;
}

static bool check_mutations(void) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, 4));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx);
    for (int index = 1; index <= 4; ++index) {
        program->instructions[index].precise_mask = 1;
        CHECK(rejected(ctx));
        program->instructions[index].precise_mask = 0;
        program->instructions[index].saturate = true;
        CHECK(rejected(ctx));
        program->instructions[index].saturate = false;
    }
    for (unsigned mutation = 0; mutation < 7; ++mutation) {
        const int index = mutation < 2 ? 1 : mutation < 4 ? 2 : mutation == 4 ? 3 : 4;
        USILInstruction *instruction = &program->instructions[index];
        const USILInstruction original = *instruction;
        if (mutation == 0) {
            instruction->operands[1].has_abs = true;
        }
        if (mutation == 1) {
            instruction->operands[2].imm_values[0] = 2;
            instruction->operands[2].immediate_words[0] = 2;
        }
        if (mutation == 2) {
            instruction->operands[2].immediate_words[1] = 4;
        }
        if (mutation == 3) {
            instruction->operands[1].swizzle[0] = 1;
        }
        if (mutation == 4) {
            const DXBCOperand source = instruction->operands[1];
            instruction->operands[1] = instruction->operands[2];
            instruction->operands[2] = source;
        }
        if (mutation == 5) {
            instruction->opcode = USIL_OP_UTOF;
        }
        if (mutation == 6) {
            instruction->operands[0].destination_mask = 48;
        }
        CHECK(rejected(ctx));
        *instruction = original;
    }
    program->has_stage_contract = false;
    CHECK(rejected(ctx));
    program->has_stage_contract = true;
    program->has_parsed_signature_authority = false;
    CHECK(rejected(ctx));
    program->has_parsed_signature_authority = true;
    ctx->emit_mode = HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
    CHECK(rejected(ctx));
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    const int block = ctx->cfg.instruction_block[2];
    ctx->cfg.instruction_block[2] = -1;
    CHECK(rejected(ctx));
    ctx->cfg.instruction_block[2] = block;
    HLSLBitfieldSumCandidate candidate;
    CHECK(hlsl_bitfield_sum_match(ctx, 1, &candidate));
    dispose_analysis(ctx);
    /* The shift scratch is now observed after conversion, so it cannot be removed. */
    DXBCOperand *consumer = &program->instructions[5].operands[1];
    const DXBCOperand original = *consumer;
    for (int lane = 0; lane < 4; ++lane) {
        consumer->swizzle[lane] = 1;
    }
    ctx = analyze(program);
    CHECK(ctx && rejected(ctx));
    dispose_analysis(ctx);
    *consumer = original;
    dispose_fixture(&fixture);
    CHECK(load_fixture(&fixture, 5));
    ctx = analyze(&fixture.program);
    CHECK(ctx && rejected(ctx));
    dispose_analysis(ctx);
    dispose_fixture(&fixture);
    return true;
}

int main(void) {
    return check_positive() && check_mutations() ? 0 : 1;
}
