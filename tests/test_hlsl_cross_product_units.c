// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_cross_product.h"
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

static bool load_named_fixture(Fixture *fixture, const char *kind, unsigned model) {
    *fixture = (Fixture){0};
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_%s_sm%u.dxbc.b64",
        DXBC_CROSS_FIXTURE_DIRECTORY,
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
    return load_named_fixture(fixture, "cross_product", model);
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
        CHECK(strstr(source.buf, "cross(r0.yzx, r1.zxy)"));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(&fixture->program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    return true;
}

static bool check_mutations(Fixture *fixture) {
    USILProgram *program = &fixture->program;
    HLSLEmitterContext *ctx = analyze(program);
    CHECK(ctx && hlsl_cross_product_matches(ctx, 8));
    CHECK(!hlsl_cross_product_matches(ctx, -1));
    CHECK(!hlsl_cross_product_matches(ctx, program->instruction_count - 1));
    for (int index = 8; index <= 9; ++index) {
        USILInstruction *instruction = &program->instructions[index];
        instruction->precise_mask = 1;
        CHECK(!hlsl_cross_product_matches(ctx, 8));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_cross_product_matches(ctx, 8));
        instruction->saturate = false;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_cross_product_matches(ctx, 8));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_cross_product_matches(ctx, 8));
        ctx->cfg.instruction_block[index] = block;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            DXBCOperand *value = &instruction->operands[operand];
            const DXBCOperand saved = *value;
            value->min_precision = 1;
            CHECK(!hlsl_cross_product_matches(ctx, 8));
            *value = saved;
            value->register_index_dim = 2;
            CHECK(!hlsl_cross_product_matches(ctx, 8));
            *value = saved;
            value->has_abs = true;
            CHECK(!hlsl_cross_product_matches(ctx, 8));
            *value = saved;
        }
    }
    DXBCOperand *source = &program->instructions[8].operands[1];
    const DXBCOperand saved_source = *source;
    source->swizzle[1] = 0;
    CHECK(!hlsl_cross_product_matches(ctx, 8));
    *source = saved_source;
    DXBCOperand *result = &program->instructions[9].operands[0];
    const DXBCOperand saved_result = *result;
    result->destination_mask = 240;
    CHECK(!hlsl_cross_product_matches(ctx, 8));
    *result = saved_result;
    program->has_stage_contract = false;
    CHECK(!hlsl_cross_product_matches(ctx, 8));
    program->has_stage_contract = true;
    ctx->emit_mode = HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
    CHECK(!hlsl_cross_product_matches(ctx, 8));
    ctx->emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    CHECK(hlsl_cross_product_matches(ctx, 8));
    dispose_analysis(ctx);
    /* Swapping independent multiplicands preserves the graph's lane identities. */
    program->instructions[8].operands[1] = program->instructions[8].operands[2];
    program->instructions[8].operands[2] = saved_source;
    ctx = analyze(program);
    CHECK(ctx && hlsl_cross_product_matches(ctx, 8));
    dispose_analysis(ctx);
    /* A later observer of the removed product prevents ownership. */
    DXBCOperand *consumer = &program->instructions[10].operands[1];
    const DXBCOperand saved_consumer = *consumer;
    consumer->register_index = 2;
    consumer->index_values[0] = 2;
    ctx = analyze(program);
    CHECK(ctx && !hlsl_cross_product_matches(ctx, 8));
    dispose_analysis(ctx);
    *consumer = saved_consumer;
    return true;
}

static bool check_reused_scratch(unsigned model) {
    Fixture fixture;
    CHECK(load_named_fixture(&fixture, "cross_product_reused", model));
    CHECK(fixture.program.instructions[4].operands[0].register_index ==
          fixture.program.instructions[5].operands[0].register_index);
    HLSLEmitterContext *ctx = analyze(&fixture.program);
    CHECK(ctx && hlsl_cross_product_matches(ctx, 4));
    const int edge = (5 * DXBC_MAX_OPERANDS + 3) * 4;
    const int saved = ctx->ssa.operand_ssa_vars[edge];
    ctx->ssa.operand_ssa_vars[edge] = -1;
    CHECK(!hlsl_cross_product_matches(ctx, 4));
    ctx->ssa.operand_ssa_vars[edge] = saved;
    CHECK(hlsl_cross_product_matches(ctx, 4));
    dispose_analysis(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "cross("));
        sb_free(&source);
    }
    dispose_fixture(&fixture);
    return true;
}

static bool check_partial_scratch(Fixture *fixture, int first, int result_mask) {
    USILInstruction *result = fixture->program.instructions + first + 1;
    DXBCOperand saved[4];
    for (int operand = 0; operand < 4; ++operand) {
        saved[operand] = result->operands[operand];
    }
    const int original_mask = saved[0].destination_mask;
    result->operands[0].destination_mask = (uint8_t)result_mask;
    for (int operand = 1; operand < 4; ++operand) {
        int components[3] = {0};
        unsigned next = 0;
        for (int lane = 0; lane < 4; ++lane) {
            if (original_mask & (16 << lane)) {
                CHECK(next < 3);
                components[next++] = usil_operand_source_component(saved + operand, lane);
            }
        }
        CHECK(next == 3);
        next = 0;
        result->operands[operand].swizzle_mode = 1;
        for (int lane = 0; lane < 4; ++lane) {
            if (result_mask & (16 << lane)) {
                CHECK(next < 3);
                result->operands[operand].swizzle[lane] = (uint8_t)components[next++];
            }
        }
    }
    /* The renamed MAD leaves one physical product lane observable by DP3. */
    HLSLEmitterContext *ctx = analyze(&fixture->program);
    CHECK(ctx && !hlsl_cross_product_matches(ctx, first));
    dispose_analysis(ctx);
    for (int operand = 0; operand < 4; ++operand) {
        result->operands[operand] = saved[operand];
    }
    return true;
}

static bool check_packed(unsigned model, bool xzw) {
    Fixture fixture;
    CHECK(load_named_fixture(
        &fixture, xzw ? "cross_product_packed_xzw" : "cross_product_packed_yzw", model));
    const int first = xzw ? 12 : 10;
    const int mask = xzw ? 208 : 224;
    CHECK(fixture.program.instructions[first].operands[0].destination_mask == mask &&
          fixture.program.instructions[first + 1].operands[0].destination_mask == mask);
    HLSLEmitterContext *ctx = analyze(&fixture.program);
    CHECK(ctx && hlsl_cross_product_matches(ctx, first));
    for (int node = first; node <= first + 1; ++node) {
        USILInstruction *instruction = fixture.program.instructions + node;
        instruction->precise_mask = 1;
        CHECK(!hlsl_cross_product_matches(ctx, first));
        instruction->precise_mask = 0;
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
        CHECK(!hlsl_cross_product_matches(ctx, first));
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONE;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_cross_product_matches(ctx, first));
        ctx->skip_instruction[node] = false;
        instruction->operands[0].destination_mask = 240;
        CHECK(!hlsl_cross_product_matches(ctx, first));
        instruction->operands[0].destination_mask = (uint8_t)mask;
    }
    CHECK(hlsl_cross_product_matches(ctx, first));
    dispose_analysis(ctx);
    CHECK(check_partial_scratch(&fixture, first, 112));
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, xzw ? "r2.xzw = cross(" : "r2.yzw = cross("));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        sb_free(&source);
    }
    dispose_fixture(&fixture);
    return true;
}

static bool check_join(unsigned model, bool zero) {
    Fixture fixture;
    CHECK(load_named_fixture(&fixture, zero ? "cross_join" : "cross_join_nonzero", model));
    HLSLEmitterContext *ctx = analyze(&fixture.program);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    DXBCOperand result = {.register_index = 73, .destination_mask = 48};
    CHECK(!hlsl_cross_product_join(NULL, 0, &result));
    CHECK(!hlsl_cross_product_join(ctx, 0, NULL));
    CHECK(!hlsl_cross_product_join(ctx, -1, &result));
    CHECK(!hlsl_cross_product_join(ctx, fixture.program.instruction_count, &result));
    CHECK(result.register_index == 73 && result.destination_mask == 48);
    const int count = fixture.program.instruction_count;
    ctx->compiler_model.claim_owner = malloc((size_t)count * sizeof(int));
    CHECK(ctx->compiler_model.claim_owner);
    for (int index = 0; index < count; ++index) {
        ctx->compiler_model.claim_owner[index] = -1;
        CHECK(!hlsl_cross_product_join(ctx, index, &result));
    }
    CHECK(hlsl_cross_product_prepare(ctx) && ctx->cross_product_plan);
    int end = -1;
    for (int index = 0; index < count; ++index) {
        if (hlsl_cross_product_join(ctx, index, &result)) {
            CHECK(end < 0);
            end = index;
        }
    }
    CHECK((end >= 0) == zero);
    if (zero) {
        CHECK(result.destination_mask == 112 && result.swizzle_mode == 0);
        const int reg = result.register_index;
        USILInstruction *move = fixture.program.instructions + end - 1;
        move->saturate = true;
        CHECK(!hlsl_cross_product_join(ctx, end, &result));
        move->saturate = false;
        move->precise_mask = 1;
        CHECK(!hlsl_cross_product_join(ctx, end, &result));
        move->precise_mask = 0;
        move->operands[1].immediate_words[0] = move->operands[1].imm_values[0] = 1;
        CHECK(!hlsl_cross_product_join(ctx, end, &result));
        move->operands[1].immediate_words[0] = move->operands[1].imm_values[0] = 0;
        ctx->skip_instruction[end] = true;
        CHECK(!hlsl_cross_product_join(ctx, end, &result));
        ctx->skip_instruction[end] = false;
        const int branch = ctx->cfg.instruction_flow[end].jump_scope;
        ctx->cfg.instruction_flow[end].jump_scope = -1;
        CHECK(!hlsl_cross_product_join(ctx, end, &result));
        ctx->cfg.instruction_flow[end].jump_scope = branch;
        const int block = ctx->cfg.instruction_block[end + 1];
        HLSLBlockPhis *phis = ctx->ssa.block_phis + block;
        int found = 0;
        for (int index = 0; index < phis->phi_count; ++index) {
            HLSLPhiNode *phi = phis->phis + index;
            if (phi->register_index != reg || phi->component > 2) {
                continue;
            }
            ++found;
            const int incoming = phi->incoming_vars[0];
            phi->incoming_vars[0] = -1;
            CHECK(!hlsl_cross_product_join(ctx, end, &result));
            phi->incoming_vars[0] = incoming;
            const int predecessor = phi->incoming_blocks[0];
            phi->incoming_blocks[0] = -1;
            CHECK(!hlsl_cross_product_join(ctx, end, &result));
            phi->incoming_blocks[0] = predecessor;
        }
        CHECK(found == 3);
        bool scrambled[512] = {false};
        CHECK((size_t)(count + 1) * (size_t)ctx->temp_state_count <= sizeof(scrambled));
        ctx->inst_reg_is_scrambled = scrambled;
        scrambled[(size_t)end * (size_t)ctx->temp_state_count + (unsigned)reg] = true;
        CHECK(!hlsl_cross_product_join(ctx, end, &result));
        ctx->inst_reg_is_scrambled = NULL;
        ctx->use_uint_temps = false;
        CHECK(!hlsl_cross_product_join(ctx, end, &result));
        ctx->use_uint_temps = true;
        fixture.program.has_parsed_signature_authority = false;
        CHECK(!hlsl_cross_product_join(ctx, end, &result));
        fixture.program.has_parsed_signature_authority = true;
        CHECK(hlsl_cross_product_join(ctx, end, &result));
    } else {
        CHECK(result.register_index == 73 && result.destination_mask == 48);
    }
    hlsl_cross_product_dispose(ctx);
    hlsl_cross_product_dispose(ctx);
    free(ctx->compiler_model.claim_owner);
    ctx->compiler_model.claim_owner = NULL;
    dispose_analysis(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        if (!mode || !zero) {
            CHECK((strstr(source.buf, "cross product independent across the branch join") !=
                      NULL) == zero);
        }
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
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

static bool check_delayed_zero(unsigned model, unsigned mutation) {
    Fixture fixture;
    CHECK(load_named_fixture(&fixture, "cross_join", model));
    const int count = fixture.program.instruction_count;
    int original_end = -1;
    for (int node = 1; node < count; ++node) {
        if (fixture.program.instructions[node].opcode == USIL_OP_ENDIF) {
            original_end = node;
            break;
        }
    }
    CHECK(original_end > 0 && fixture.program.temp_count < 16);
    const int extra = mutation == 3 ? 17 : 2;
    CHECK(count < 4096 - extra);
    USILInstruction *instructions = calloc((size_t)(count + extra), sizeof(*instructions));
    CHECK(instructions);
    memcpy(
        instructions, fixture.program.instructions, (size_t)original_end * sizeof(*instructions));
    memcpy(instructions + original_end + extra,
        fixture.program.instructions + original_end,
        (size_t)(count - original_end) * sizeof(*instructions));
    const DXBCOperand cross = instructions[original_end - 1].operands[0];
    for (int item = 0; item < extra; ++item) {
        USILInstruction *move = instructions + original_end + item;
        *move = instructions[original_end - 1];
        move->operands[0].register_index = fixture.program.temp_count;
        move->operands[0].index_values[0] = (unsigned)fixture.program.temp_count;
        move->operands[0].destination_mask = (uint8_t)(16 << (item % 4));
        snprintf(move->original_asm, sizeof(move->original_asm), "synthetic tail %d", item);
    }
    if (mutation == 1) {
        DXBCOperand *read = instructions[original_end].operands + 1;
        *read = cross;
        read->destination_mask = 0;
        read->swizzle_mode = 2;
        for (int lane = 0; lane < 4; ++lane) {
            read->swizzle[lane] = 0;
        }
    } else if (mutation == 2) {
        instructions[original_end].operands[0] = cross;
        instructions[original_end].operands[0].destination_mask = 16;
    }
    /* Added independent instructions are a controlled IR mutation, not a new
     * native fixture or a compiler certificate. */
    USILProgram program = fixture.program;
    program.instructions = instructions;
    program.instruction_count = program.instruction_alloc = count + extra;
    ++program.temp_count;
    HLSLEmitterContext *ctx = analyze(&program);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    ctx->compiler_model.claim_owner = malloc((size_t)program.instruction_count * sizeof(int));
    CHECK(ctx->compiler_model.claim_owner);
    for (int node = 0; node < program.instruction_count; ++node) {
        ctx->compiler_model.claim_owner[node] = -1;
    }
    CHECK(hlsl_cross_product_prepare(ctx) && ctx->cross_product_plan);
    DXBCOperand output = {.register_index = 73, .destination_mask = 48};
    CHECK(hlsl_cross_product_join(ctx, original_end + extra, &output) == (mutation == 0));
    CHECK(mutation == 0 ? output.register_index == cross.register_index
                        : output.register_index == 73 && output.destination_mask == 48);
    hlsl_cross_product_dispose(ctx);
    free(ctx->compiler_model.claim_owner);
    ctx->compiler_model.claim_owner = NULL;
    dispose_analysis(ctx);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    sb_init(&source);
    CHECK(hlsl_emit_with_options(&program, &source, NULL, NULL, NULL, &options));
    CHECK((strstr(source.buf, "cross product independent across the branch join") != NULL) ==
          (mutation == 0));
    sb_free(&source);
    free(instructions);
    dispose_fixture(&fixture);
    return true;
}

int main(void) {
    /* Independently compiled released fixture SHA-256:
     * SM4 4b58bcd4ba474473bd8ba506b50fb67469f138fc6f102c23afd429bd1f71de24
     * SM5 a7068ec205d76fa0bb4a364382294d5d5f38548b0837124bdaa5d8116abff00a */
    for (unsigned model = 4; model <= 5; ++model) {
        for (unsigned mutation = 0; mutation < 4; ++mutation) {
            if (!check_delayed_zero(model, mutation)) {
                return 1;
            }
        }
        if (!check_join(model, true) || !check_join(model, false) || !check_reused_scratch(model) ||
            !check_packed(model, false) || !check_packed(model, true)) {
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
