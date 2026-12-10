// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_polar.h"
#include "translation/hlsl_source_quality.h"
#include "translation/usil_validation.h"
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
    const int length = snprintf(
        path, sizeof(path), "%s/compiler_polar_sm%u.dxbc.b64", DXBC_POLAR_FIXTURE_DIRECTORY, model);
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
        CHECK(strstr(source.buf, "float2 dxbc_polar_coordinates_1 = "));
        CHECK(strstr(source.buf, "atan2(dxbc_polar_coordinates_1.y, dxbc_polar_coordinates_1.x)"));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture->program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
        const char *reserved = "dxbc_polar_coordinates_1";
        options.reserved_preprocessor_identifiers = &reserved;
        options.reserved_preprocessor_identifier_count = 1;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture->program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float2 dxbc_polar_coordinates_1_1 = "));
        sb_free(&source);
    }
    return true;
}

static bool check_mutations(Fixture *fixture) {
    USILProgram *program = &fixture->program;
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_polar_matches(ctx, 1));
    CHECK(!hlsl_polar_matches(ctx, -1) && !hlsl_polar_matches(ctx, program->instruction_count));
    for (int index = 1; index <= 23; ++index) {
        USILInstruction *instruction = &program->instructions[index];
        instruction->precise_mask = 1;
        CHECK(!hlsl_polar_matches(ctx, 1));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_polar_matches(ctx, 1));
        instruction->saturate = false;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_polar_matches(ctx, 1));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_polar_matches(ctx, 1));
        ctx->cfg.instruction_block[index] = block;
        for (int operand = 1; operand < instruction->operand_count; ++operand) {
            DXBCOperand *source = &instruction->operands[operand];
            if (source->type != OPERAND_TYPE_IMMEDIATE32) {
                continue;
            }
            source->imm_values[0] ^= 1;
            source->immediate_words[0] ^= 1;
            CHECK(!hlsl_polar_matches(ctx, 1));
            source->imm_values[0] ^= 1;
            source->immediate_words[0] ^= 1;
        }
    }
    DXBCOperand *edge = &program->instructions[4].operands[1];
    const DXBCOperand original_edge = *edge;
    edge->has_abs = true;
    CHECK(!hlsl_polar_matches(ctx, 1));
    *edge = original_edge;
    const int variable_index = (4 * DXBC_MAX_OPERANDS + 1) * 4 + 2;
    const int original_variable = ctx->ssa.operand_ssa_vars[variable_index];
    ctx->ssa.operand_ssa_vars[variable_index] = -1;
    CHECK(!hlsl_polar_matches(ctx, 1));
    ctx->ssa.operand_ssa_vars[variable_index] = original_variable;
    program->has_stage_contract = false;
    CHECK(!hlsl_polar_matches(ctx, 1));
    program->has_stage_contract = true;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_polar_matches(ctx, 1));
    program->has_parsed_signature_authority = true;
    ctx->emit_mode = HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
    CHECK(!hlsl_polar_matches(ctx, 1));
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    CHECK(hlsl_polar_matches(ctx, 1));
    dispose_analysis(ctx);
    /* An observed intermediate value prevents ownership of the intrinsic region. */
    DXBCOperand *consumer = &program->instructions[28].operands[1];
    const DXBCOperand original_consumer = *consumer;
    consumer->register_index = 0;
    consumer->index_values[0] = 0;
    for (int lane = 0; lane < 4; ++lane) {
        consumer->swizzle[lane] = 3;
    }
    ctx = analyze(program);
    CHECK(ctx && !hlsl_polar_matches(ctx, 1));
    dispose_analysis(ctx);
    *consumer = original_consumer;
    return true;
}

static bool check_instruction_schedules(Fixture *fixture) {
    USILProgram *program = &fixture->program;
    USILInstruction original[23];
    memcpy(original, program->instructions + 1, sizeof(original));
    static const unsigned prefixes[3][3] = {{0, 1, 2}, {2, 0, 1}, {0, 2, 1}};
    for (unsigned prefix = 0; prefix < 3; ++prefix) {
        for (unsigned middle = 0; middle < 2; ++middle) {
            for (unsigned tail = 0; tail < 2; ++tail) {
                /* Permute complete instructions; ownership returns to the
                 * original slots before the fixture is disposed. */
                memcpy(program->instructions + 1, original, sizeof(original));
                for (unsigned index = 0; index < 3; ++index) {
                    program->instructions[index + 1] = original[prefixes[prefix][index]];
                }
                if (middle) {
                    program->instructions[11] = original[11];
                    program->instructions[12] = original[10];
                }
                if (tail) {
                    program->instructions[19] = original[19];
                    program->instructions[20] = original[18];
                }
                HLSLEmitterContext *ctx = analyze(program);
                CHECK(ctx && hlsl_polar_matches(ctx, 1));
                dispose_analysis(ctx);
                HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
                StringBuilder source;
                sb_init(&source);
                CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
                CHECK(strstr(source.buf, "atan2("));
                CHECK(!strstr(source.buf, "max(abs("));
                sb_free(&source);
                /* Clobbering a root invalidates later quadrant comparisons. */
                const unsigned maximum = prefix == 1 ? 2u : 1u;
                DXBCOperand *destination = &program->instructions[maximum].operands[0];
                const DXBCOperand saved = *destination;
                const DXBCOperand *input = &program->instructions[maximum].operands[1];
                destination->register_index = input->register_index;
                destination->index_values[0] = (unsigned)input->register_index;
                destination->destination_mask =
                    (uint8_t)(16 << usil_operand_source_component(input, 0));
                ctx = analyze(program);
                CHECK(ctx && !hlsl_polar_matches(ctx, 1));
                dispose_analysis(ctx);
                *destination = saved;
            }
        }
    }
    memcpy(program->instructions + 1, original, sizeof(original));
    return true;
}

static bool check_radius_gap(Fixture *fixture) {
    USILProgram *program = &fixture->program;
    const int count = program->instruction_count;
    USILInstruction *expanded = calloc((size_t)count + 2, sizeof(*expanded));
    CHECK(expanded);
    memcpy(expanded, program->instructions, 21 * sizeof(*expanded));
    memcpy(expanded + 23, program->instructions + 21, (size_t)(count - 21) * sizeof(*expanded));
    /* These copied register-only instructions have no owned operand allocations. */
    expanded[21] = program->instructions[25];
    expanded[22] = program->instructions[27];
    const int scratch = program->temp_count++;
    expanded[21].operands[0].register_index = scratch;
    expanded[21].operands[0].index_values[0] = (unsigned)scratch;
    expanded[22].operands[0].register_index = scratch;
    expanded[22].operands[0].index_values[0] = (unsigned)scratch;
    expanded[22].operands[1].register_index = scratch;
    expanded[22].operands[1].index_values[0] = (unsigned)scratch;
    free(program->instructions);
    program->instructions = expanded;
    program->instruction_count += 2;
    program->instruction_alloc = program->instruction_count;
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_polar_matches(ctx, 1));
    expanded[21].saturate = true;
    CHECK(!hlsl_polar_matches(ctx, 1));
    expanded[21].saturate = false;
    expanded[22].operands[1].swizzle[0] = 0;
    CHECK(!hlsl_polar_matches(ctx, 1));
    dispose_analysis(ctx);
    return true;
}

int main(void) {
    /* SHA-256 of independently compiled released fixtures:
     * SM4 ab172ce6bcf2427cbecb1786383e2eaa4b1d58236571aeffeee9465024aa8236
     * SM5 84cf93c3685efd465b30af340aacfe85b6e2b4dc15c2cd380fd92907ca7cf5ff */
    for (unsigned model = 4; model <= 5; ++model) {
        Fixture fixture;
        if (!load_fixture(&fixture, model) || !check_emission(&fixture) ||
            !check_mutations(&fixture) || !check_instruction_schedules(&fixture) ||
            !check_radius_gap(&fixture)) {
            return 1;
        }
        dispose_fixture(&fixture);
    }
    return 0;
}
