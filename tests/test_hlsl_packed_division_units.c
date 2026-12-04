// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_packed_division.h"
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
    free_hlsl_use_def_graph(ctx);
    free_hlsl_ssa_graph(ctx);
    free_control_flow_graph(ctx);
    free(ctx->skip_instruction);
    free(ctx);
}

static bool check_guards(USILProgram *program) {
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_packed_division_matches(ctx, 3));
    CHECK(!hlsl_packed_division_matches(ctx, -1));
    CHECK(!hlsl_packed_division_matches(ctx, program->instruction_count));
    for (int index = 2; index <= 3; ++index) {
        USILInstruction *instruction = program->instructions + index;
        instruction->saturate = true;
        CHECK(!hlsl_packed_division_matches(ctx, 3));
        instruction->saturate = false;
        instruction->precise_mask = 1;
        CHECK(!hlsl_packed_division_matches(ctx, 3));
        instruction->precise_mask = 0;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_packed_division_matches(ctx, 3));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_packed_division_matches(ctx, 3));
        ctx->cfg.instruction_block[index] = block;
        for (unsigned operand = 0; operand < 3; ++operand) {
            DXBCOperand *value = instruction->operands + operand;
            value->has_abs = true;
            CHECK(!hlsl_packed_division_matches(ctx, 3));
            value->has_abs = false;
            value->index_has_immediate[0] = false;
            CHECK(!hlsl_packed_division_matches(ctx, 3));
            value->index_has_immediate[0] = true;
        }
    }
    DXBCOperand *denominator = &program->instructions[3].operands[2];
    const DXBCOperand saved = *denominator;
    denominator->swizzle_mode = 1;
    denominator->swizzle[1] = (uint8_t)((denominator->swizzle[0] + 1) & 3);
    CHECK(!hlsl_packed_division_matches(ctx, 3));
    *denominator = saved;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_packed_division_matches(ctx, 3));
    program->has_parsed_signature_authority = true;
    CHECK(hlsl_packed_division_matches(ctx, 3));
    dispose_analysis(ctx);
    return true;
}

static bool check_emission(USILProgram *program) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "    u_xlat_temp_x = "));
        CHECK(strstr(source.buf, "    u_xlat_temp_y = "));
        sb_free(&source);
    }
    /* Both source lanes must be captured before either in-place write. */
    DXBCOperand *destination = &program->instructions[3].operands[0];
    const DXBCOperand saved = *destination;
    destination->register_index = 0;
    destination->index_values[0] = 0;
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    sb_init(&source);
    CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
    const char *second = strstr(source.buf, "    u_xlat_temp_y = ");
    const char *first_write = strstr(source.buf, "    r0.x = u_xlat_temp_x;");
    CHECK(second && first_write && second < first_write);
    sb_free(&source);
    *destination = saved;
    return true;
}

static bool check_fixture(unsigned model, const char *kind) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_division_%s_sm%u.dxbc.b64",
        DXBC_DIVISION_FIXTURE_DIRECTORY,
        kind,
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
    return check_fixture(4, "double") && check_fixture(5, "double") && check_fixture(4, "sum") &&
                   check_fixture(5, "sum")
               ? 0
               : 1;
}
