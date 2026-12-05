// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_normal_scale.h"
#include "translation/hlsl_source_quality.h"
#include "test_fixture.h"
#include "test_hlsl_analysis_fixture.h"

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
        "%s/compiler_normal_scale_sm%u.dxbc.b64",
        DXBC_NORMAL_FIXTURE_DIRECTORY,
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

static bool check_emission(Fixture *fixture) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float2 dxbc_normal_scale_4 = "));
        CHECK(strstr(source.buf, "dxbc_normal_scale_4 + "));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture->program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
        const char *reserved = "dxbc_normal_scale_4";
        options.reserved_preprocessor_identifiers = &reserved;
        options.reserved_preprocessor_identifier_count = 1;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float2 dxbc_normal_scale_4_1 = "));
        sb_free(&source);
    }
    return true;
}

static bool check_graph(Fixture *fixture) {
    USILProgram *program = &fixture->program;
    HLSLEmitterContext *ctx = calloc(1, sizeof(*ctx));
    CHECK(ctx);
    ctx->program = program;
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    ctx->temp_state_count = program->temp_count;
    CHECK(
        build_control_flow_graph(ctx) && compute_dominance(&ctx->cfg) && build_hlsl_ssa_graph(ctx));
    const int first = 4;
    CHECK(hlsl_normal_scale_matches(ctx, first));
    for (int index = first; index < first + 12; ++index) {
        USILInstruction *instruction = &program->instructions[index];
        instruction->precise_mask = 1;
        CHECK(!hlsl_normal_scale_matches(ctx, first));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_normal_scale_matches(ctx, first));
        instruction->saturate = false;
    }
    for (unsigned mutation = 0; mutation < 9; ++mutation) {
        const int index = mutation < 3 ? first + 2 : mutation < 6 ? first + 3 : first;
        const USILInstruction original = program->instructions[index];
        USILInstruction *instruction = &program->instructions[index];
        if (mutation == 0)
            instruction->operands[2].min_precision = 1;
        if (mutation == 1)
            instruction->operands[1].swizzle[3] = 2;
        if (mutation == 2)
            instruction->operands[2].has_abs = true;
        if (mutation == 3)
            instruction->operands[2].swizzle[0] = 0;
        if (mutation == 4)
            instruction->operands[2].index_values[1] += 1;
        if (mutation == 5)
            instruction->operands[1].register_index += 1;
        if (mutation == 6)
            instruction->operands[2].swizzle[0] = 1;
        if (mutation == 7)
            instruction->operands[0].destination_mask = 48;
        if (mutation == 8)
            instruction->opcode = USIL_OP_DIV;
        CHECK(!hlsl_normal_scale_matches(ctx, first));
        program->instructions[index] = original;
    }
    program->has_stage_contract = false;
    CHECK(!hlsl_normal_scale_matches(ctx, first));
    program->has_stage_contract = true;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_normal_scale_matches(ctx, first));
    program->has_parsed_signature_authority = true;
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    CHECK(!hlsl_normal_scale_matches(ctx, first));
    program->program_type = DXBC_PROGRAM_TYPE_VERTEX;
    CHECK(!hlsl_normal_scale_matches(ctx, -1) &&
          !hlsl_normal_scale_matches(ctx, program->instruction_count));
    const int block = ctx->cfg.instruction_block[first + 3];
    ctx->cfg.instruction_block[first + 3] = -1;
    CHECK(!hlsl_normal_scale_matches(ctx, first));
    ctx->cfg.instruction_block[first + 3] = block;
    const size_t input_slot = ((size_t)(first + 3) * DXBC_MAX_OPERANDS + 1) * 4;
    const int variable = ctx->ssa.operand_ssa_vars[input_slot];
    ctx->ssa.operand_ssa_vars[input_slot] = -1;
    CHECK(!hlsl_normal_scale_matches(ctx, first));
    ctx->ssa.operand_ssa_vars[input_slot] = variable;
    CHECK(hlsl_normal_scale_matches(ctx, first));
    free_hlsl_ssa_graph(ctx);
    free_control_flow_graph(ctx);
    free(ctx);
    return true;
}

static void set_register(DXBCOperand *operand, int reg) {
    operand->register_index = reg;
    operand->index_values[0] = (unsigned)reg;
    operand->rel_offset1 = reg;
}

/* A controlled IR permutation separates decoded axes from sampled storage.
 * The emitted candidate remains explicitly unverified; this checks that the
 * recognizer follows lane definitions instead of a particular allocation. */
static bool check_repacked_axes(void) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, 4));
    USILProgram *program = &fixture.program;
    const int fresh_register = program->temp_count++;
    USILInstruction *decode = &program->instructions[5];
    CHECK(decode->opcode == USIL_OP_MAD);
    set_register(&decode->operands[0], fresh_register);
    decode->operands[0].destination_mask = 96;
    decode->operands[1].swizzle[1] = 0;
    decode->operands[1].swizzle[2] = 1;
    for (int operand = 2; operand < 4; ++operand) {
        decode->operands[operand].imm_values[2] = decode->operands[operand].imm_values[1];
        decode->operands[operand].immediate_words[2] = decode->operands[operand].immediate_words[1];
    }
    DXBCOperand *product_input = &program->instructions[6].operands[1];
    set_register(product_input, fresh_register);
    product_input->swizzle[2] = 1;
    product_input->swizzle[3] = 2;
    DXBCOperand *sum_input = &program->instructions[7].operands[1];
    set_register(sum_input, fresh_register);
    sum_input->swizzle[0] = 1;
    sum_input->swizzle[1] = 2;
    CHECK(check_emission(&fixture));
    dispose_fixture(&fixture);
    return true;
}

static bool check_unpack_axes_layout(HLSLAnalysisFixture *fixture, int first) {
    USILInstruction *decode = fixture->program.instructions + first + 1;
    const USILInstruction saved = *decode;
    decode->operands[0].destination_mask = 64 | 128;
    decode->operands[1].swizzle_mode = 1;
    decode->operands[1].swizzle[2] = 0;
    decode->operands[1].swizzle[3] = 1;
    for (int lane = 2; lane < 4; ++lane) {
        decode->operands[2].immediate_words[lane] = UINT32_C(0x40000000);
        decode->operands[2].imm_values[lane] = UINT32_C(0x40000000);
        decode->operands[3].immediate_words[lane] = UINT32_C(0xbf800000);
        decode->operands[3].imm_values[lane] = UINT32_C(0xbf800000);
    }
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture->program);
    CHECK(ctx && hlsl_normal_unpack_reverses_product(ctx, first));
    decode->operands[1].swizzle[2] = 1;
    CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
    decode->operands[1].swizzle[2] = 0;
    decode->operands[0].destination_mask = 16 | 64 | 128;
    CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
    decode->operands[0].destination_mask = 64 | 128;
    decode->operands[0].register_index = fixture->program.temp_count;
    decode->operands[0].index_values[0] = (unsigned)fixture->program.temp_count;
    CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
    test_hlsl_analysis_destroy(ctx);
    *decode = saved;
    return true;
}

static bool check_unpack_product(unsigned model, bool external) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_normal_unpack%s_sm%u.dxbc.b64",
        DXBC_NORMAL_FIXTURE_DIRECTORY,
        external ? "_external" : "",
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
    CHECK(ctx);
    int first = 0;
    while (first < fixture.program.instruction_count &&
           fixture.program.instructions[first].opcode != USIL_OP_MUL) {
        ++first;
    }
    CHECK(first > 0 && hlsl_normal_unpack_reverses_product(ctx, first));
    CHECK(!hlsl_normal_unpack_reverses_product(ctx, -1));
    CHECK(!hlsl_normal_unpack_reverses_product(ctx, fixture.program.instruction_count));
    for (int index = first - 1; index <= first + 1; ++index) {
        USILInstruction *node = fixture.program.instructions + index;
        node->saturate = true;
        CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
        node->saturate = false;
        node->precise_mask = 1;
        CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
        node->precise_mask = 0;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
        ctx->cfg.instruction_block[index] = block;
        for (int operand = 0; operand < node->operand_count; ++operand) {
            node->operands[operand].min_precision = 1;
            CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
            node->operands[operand].min_precision = 0;
        }
    }
    USILInstruction *product = fixture.program.instructions + first;
    const DXBCOperand original_source = product->operands[1];
    product->operands[1] = product->operands[2];
    product->operands[2] = original_source;
    CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
    product->operands[2] = product->operands[1];
    product->operands[1] = original_source;
    DXBCOperand *channels = &fixture.program.instructions[first - 1].operands[2];
    const int alpha_lane = external || model == 4 ? 3 : 2;
    channels->swizzle[alpha_lane] = 2;
    CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
    channels->swizzle[alpha_lane] = 3;
    for (int operand = 2; operand <= 3; ++operand) {
        DXBCOperand *literal = &fixture.program.instructions[first + 1].operands[operand];
        literal->imm_values[1] ^= 1;
        literal->immediate_words[1] ^= 1;
        CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
        literal->imm_values[1] ^= 1;
        literal->immediate_words[1] ^= 1;
    }
    fixture.program.has_parsed_signature_authority = false;
    CHECK(!hlsl_normal_unpack_reverses_product(ctx, first));
    fixture.program.has_parsed_signature_authority = true;
    CHECK(hlsl_normal_unpack_reverses_product(ctx, first));
    test_hlsl_analysis_destroy(ctx);
    CHECK(check_unpack_axes_layout(&fixture, first));
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf,
            external     ? "asfloat(r0.w) * asfloat(r0.x)"
            : model == 4 ? "r0.x = r0.w * r0.x;"
                         : "r0.x = r0.z * r0.x;"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    for (unsigned model = 4; model <= 5; ++model) {
        Fixture fixture;
        if (!load_fixture(&fixture, model) || !check_emission(&fixture) || !check_graph(&fixture)) {
            return 1;
        }
        dispose_fixture(&fixture);
    }
    return check_repacked_axes() && check_unpack_product(4, false) &&
                   check_unpack_product(5, false) && check_unpack_product(4, true) &&
                   check_unpack_product(5, true)
               ? 0
               : 1;
}
