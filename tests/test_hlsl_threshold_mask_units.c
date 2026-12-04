// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_threshold_mask.h"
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

static bool load_fixture(Fixture *fixture, const char *kind, unsigned model) {
    *fixture = (Fixture){0};
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_threshold_%s_sm%u.dxbc.b64",
        DXBC_THRESHOLD_FIXTURE_DIRECTORY,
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

static bool rejected(HLSLEmitterContext *ctx, int root) {
    HLSLThresholdMaskCandidate candidate = {.first_instruction = -731, .last_instruction = -19};
    CHECK(!hlsl_threshold_mask_match(ctx, root, &candidate));
    CHECK(candidate.first_instruction == -731 && candidate.last_instruction == -19);
    return true;
}

static int find_opcode(const USILProgram *program, USILOpcode opcode) {
    for (int index = 0; index < program->instruction_count; ++index) {
        if (program->instructions[index].opcode == opcode) {
            return index;
        }
    }
    return -1;
}

static bool check_positive(const char *kind, unsigned model) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, kind, model));
    HLSLEmitterContext *ctx = analyze(&fixture.program);
    CHECK(ctx);
    int root = -1;
    HLSLThresholdMaskCandidate candidate;
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        if (hlsl_threshold_mask_match(ctx, index, &candidate)) {
            CHECK(root == -1);
            root = index;
        }
    }
    CHECK(root >= 0);
    CHECK(hlsl_threshold_mask_match(ctx, root, &candidate));
    CHECK(candidate.last_instruction == root && candidate.first_instruction < root);
    CHECK(candidate.cutoffs[0].register_index == 3 && candidate.cutoffs[0].index_values[1] == 0);
    CHECK(candidate.cutoffs[0].swizzle[0] == 2 && candidate.levels[0].index_values[1] == 2);
    CHECK(candidate.levels[0].swizzle[0] == 3);
    dispose_analysis(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(
            source.buf, "bool dxbc_threshold_mask(uint index, int cutoffs[8], float levels[8])"));
        CHECK(strstr(source.buf, "int dxbc_threshold_cutoffs_0[8]"));
        CHECK(strstr(source.buf, "? 0xFFFFFFFFu : 0u;"));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        if (!strcmp(kind, "bitmap")) {
            CHECK(strstr(source.buf, "round(float4("));
        }
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture.program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    dispose_fixture(&fixture);
    return true;
}

static bool check_mutations(void) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, "plain", 4));
    HLSLEmitterContext *ctx = analyze(&fixture.program);
    CHECK(ctx);
    USILProgram *program = &fixture.program;
    const int root = find_opcode(program, USIL_OP_NE);
    const int conversion = find_opcode(program, USIL_OP_ITOF);
    const int addition = find_opcode(program, USIL_OP_ADD);
    const int difference = find_opcode(program, USIL_OP_IADD);
    CHECK(root >= 0 && conversion >= 0 && addition >= 0 && difference >= 0);
    USILInstruction saved = program->instructions[conversion];
    program->instructions[conversion].opcode = USIL_OP_UTOF;
    CHECK(rejected(ctx, root));
    program->instructions[conversion] = saved;
    for (unsigned mutation = 0; mutation < 8; ++mutation) {
        const int changed = mutation < 4 ? addition : difference;
        saved = program->instructions[changed];
        USILInstruction *instruction = &program->instructions[changed];
        if (mutation == 0)
            instruction->saturate = false;
        if (mutation == 1)
            instruction->precise_mask = 1;
        if (mutation == 2)
            instruction->operands[1].has_abs = true;
        if (mutation == 3) {
            for (unsigned lane = 0; lane < 4; ++lane) {
                instruction->operands[2].imm_values[lane] = UINT32_C(0x3f800001);
                instruction->operands[2].immediate_words[lane] = UINT32_C(0x3f800001);
            }
        }
        if (mutation == 4)
            instruction->operands[2].has_neg = false;
        if (mutation == 5)
            instruction->operands[2].min_precision = 1;
        if (mutation == 6)
            instruction->operands[2].swizzle[0] ^= 1;
        if (mutation == 7)
            instruction->operands[1].register_index += 1;
        CHECK(rejected(ctx, root));
        program->instructions[changed] = saved;
    }
    program->has_stage_contract = false;
    CHECK(rejected(ctx, root));
    program->has_stage_contract = true;
    program->has_parsed_signature_authority = false;
    CHECK(rejected(ctx, root));
    program->has_parsed_signature_authority = true;
    program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
    CHECK(rejected(ctx, root));
    program->program_type = DXBC_PROGRAM_TYPE_VERTEX;
    const int held_count = program->instruction_count;
    program->instruction_count = 4097;
    CHECK(rejected(ctx, root));
    program->instruction_count = held_count;
    CHECK(rejected(ctx, -1) && rejected(ctx, held_count));
    HLSLThresholdMaskCandidate candidate;
    CHECK(hlsl_threshold_mask_match(ctx, root, &candidate));
    dispose_analysis(ctx);
    dispose_fixture(&fixture);
    return true;
}

static bool check_escapes(void) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, "plain", 4));
    USILProgram *program = &fixture.program;
    const int root = find_opcode(program, USIL_OP_NE);
    CHECK(root == 24 && program->instructions[26].opcode == USIL_OP_MOV);
    const DXBCOperand saved = program->instructions[26].operands[1];
    DXBCOperand scratch = program->instructions[21].operands[0];
    scratch.swizzle_mode = 2;
    for (unsigned lane = 0; lane < 4; ++lane)
        scratch.swizzle[lane] = 0;
    for (unsigned escape = 0; escape < 3; ++escape) {
        DXBCOperand source = scratch;
        DXBCOperand address = scratch;
        if (escape) {
            source = program->instructions[21].operands[1];
            source.rel_op1 = &address;
            source.index_representations[1] = 3;
            if (escape == 2)
                address.rel_op0 = &scratch;
        }
        program->instructions[26].operands[1] = source;
        HLSLEmitterContext *ctx = analyze(program);
        CHECK(ctx);
        CHECK(rejected(ctx, root));
        dispose_analysis(ctx);
    }
    program->instructions[26].operands[1] = saved;
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && ctx->cfg.block_count >= 1 && ctx->ssa.block_phis[0].phi_count == 0);
    const int result = ctx->ssa.operand_ssa_vars[(size_t)root * DXBC_MAX_OPERANDS * 4u];
    int incoming = ctx->ssa.operand_ssa_vars[20u * DXBC_MAX_OPERANDS * 4u];
    CHECK(result >= 0 && incoming >= 0);
    HLSLPhiNode phi = {.ssa_var = result, .incoming_vars = &incoming};
    HLSLBlockPhis held = ctx->ssa.block_phis[0];
    ctx->ssa.block_phis[0].phis = &phi;
    ctx->ssa.block_phis[0].phi_count = 1;
    const int predecessors = ctx->cfg.blocks[0].predecessor_count;
    ctx->cfg.blocks[0].predecessor_count = 1;
    CHECK(rejected(ctx, root));
    /* An unused structural Phi must not turn a dead scratch into an escape. */
    phi.ssa_var = ctx->ssa.operand_ssa_vars[0];
    HLSLThresholdMaskCandidate candidate;
    CHECK(hlsl_threshold_mask_match(ctx, root, &candidate));
    ctx->cfg.blocks[0].predecessor_count = predecessors;
    ctx->ssa.block_phis[0] = held;
    dispose_analysis(ctx);
    dispose_fixture(&fixture);
    return true;
}

static bool check_claim_rollback(void) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, "plain", 4));
    HLSLEmitterContext *ctx = analyze(&fixture.program);
    CHECK(ctx);
    const size_t count = (size_t)fixture.program.instruction_count;
    ctx->skip_instruction = calloc(count, sizeof(*ctx->skip_instruction));
    ctx->compiler_model.claim_owner = malloc(count * sizeof(*ctx->compiler_model.claim_owner));
    ctx->semantic_program.claim_owner = malloc(count * sizeof(*ctx->semantic_program.claim_owner));
    CHECK(ctx->skip_instruction && ctx->compiler_model.claim_owner &&
          ctx->semantic_program.claim_owner);
    for (size_t index = 0; index < count; ++index) {
        ctx->compiler_model.claim_owner[index] = -1;
        ctx->semantic_program.claim_owner[index] = -1;
    }
    ctx->semantic_program.claim_owner[12] = 7;
    CHECK(!hlsl_compiler_claim_region(ctx, 0, 24));
    CHECK(!ctx->compiler_model.replacement_count && !ctx->compiler_model.conflict_count);
    for (size_t index = 0; index < count; ++index) {
        CHECK(ctx->compiler_model.claim_owner[index] == -1 && !ctx->skip_instruction[index]);
    }
    ctx->semantic_program.claim_owner[12] = -1;
    CHECK(!hlsl_compiler_claim_region(ctx, -1, 24));
    CHECK(!hlsl_compiler_claim_region(ctx, 24, 0));
    CHECK(!hlsl_compiler_claim_region(ctx, 0, (int)count));
    CHECK(hlsl_compiler_claim_region(ctx, 0, 24));
    CHECK(ctx->compiler_model.replacement_count == 1);
    for (size_t index = 0; index < count; ++index) {
        CHECK(ctx->compiler_model.claim_owner[index] == (index <= 24 ? 0 : -1));
        CHECK(ctx->skip_instruction[index] == (index > 0 && index <= 24));
    }
    CHECK(!hlsl_compiler_claim_region(ctx, 24, 25));
    CHECK(ctx->compiler_model.replacement_count == 1 && !ctx->compiler_model.conflict_count);
    CHECK(hlsl_compiler_reserve_region(ctx, 25, 27));
    CHECK(ctx->compiler_model.replacement_count == 2);
    for (int index = 25; index <= 27; ++index) {
        CHECK(ctx->compiler_model.claim_owner[index] == 1 && !ctx->skip_instruction[index]);
    }
    CHECK(!hlsl_compiler_reserve_region(ctx, 24, 25));
    CHECK(ctx->compiler_model.replacement_count == 2 && !ctx->compiler_model.conflict_count);
    free(ctx->semantic_program.claim_owner);
    free(ctx->compiler_model.claim_owner);
    free(ctx->skip_instruction);
    dispose_analysis(ctx);
    dispose_fixture(&fixture);
    return true;
}

static bool check_named_layout(void) {
    Fixture fixture;
    CHECK(load_fixture(&fixture, "plain", 4));
    SerializedVariable variables[16] = {0};
    char names[16][32];
    for (unsigned index = 0; index < 16; ++index) {
        const bool cutoff = index < 8;
        const int length = snprintf(
            names[index], sizeof(names[index]), "%s%u", cutoff ? "threshold" : "weight", index % 8);
        CHECK(length > 0 && (size_t)length < sizeof(names[index]));
        variables[index].name = names[index];
        variables[index].layout[0] = (cutoff ? 2 + index : 11 + index - 8) * 4;
        variables[index].layout[2] = cutoff ? 1 : 0;
        variables[index].layout[3] = 1;
    }
    SerializedConstantBuffer buffer = {
        .name = "ThresholdInputs", .size = 80, .var_count = 16, .variables = variables};
    SerializedResourceParam binding = {
        .name = buffer.name, .bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER, .bind_index = 3};
    SerializedProgramParameters parameters = {
        .cb_count = 1, .constant_buffers = &buffer, .res_count = 1, .resources = &binding};
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    for (unsigned variant = 0; variant < 3; ++variant) {
        const char *reserved = "cb3_pad_0";
        if (variant == 1) {
            variables[0].name = "dxbc_threshold_mask";
            variables[1].name = "dxbc_threshold_cutoffs_0";
            variables[2].name = "dxbc_threshold_levels_0";
        }
        if (variant == 2) {
            options.reserved_preprocessor_identifiers = &reserved;
            options.reserved_preprocessor_identifier_count = 1;
        }
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, &parameters, NULL, NULL, &options));
        if (variant == 0) {
            CHECK(strstr(source.buf, "int threshold0;") && strstr(source.buf, "float weight7;"));
            CHECK(strstr(source.buf, "float2 cb3_pad_0;"));
        } else {
            CHECK(strstr(source.buf, "bool dxbc_threshold_mask_1("));
            CHECK(strstr(source.buf, "int dxbc_threshold_cutoffs_0_1[8]"));
            CHECK(strstr(source.buf, "float dxbc_threshold_levels_0_1[8]"));
        }
        if (variant == 2)
            CHECK(strstr(source.buf, "int dxbc_threshold_mask : packoffset(c0.z)"));
        sb_free(&source);
    }
    dispose_fixture(&fixture);
    return true;
}

int main(void) {
    if (!check_positive("plain", 4) || !check_positive("plain", 5) ||
        !check_positive("bitmap", 4) || !check_positive("bitmap", 5) || !check_mutations() ||
        !check_escapes() || !check_claim_rollback() || !check_named_layout()) {
        return 1;
    }
    return 0;
}
