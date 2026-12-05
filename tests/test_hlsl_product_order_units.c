// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_product_order.h"
#include "translation/hlsl_scalar_value.h"
#include "translation/hlsl_source_quality.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static bool check_guards(USILProgram *program, bool blend) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx);
    int product = -1;
    int difference = -1;
    int alpha = -1;
    for (int index = 0; index < program->instruction_count; ++index) {
        if (hlsl_product_order_preserves_shared(ctx, index)) {
            CHECK(product < 0);
            product = index;
        }
        if (hlsl_product_order_explicit_blend(ctx, index)) {
            CHECK(difference < 0);
            difference = index;
        }
        const USILInstruction *instruction = program->instructions + index;
        if (instruction->opcode == USIL_OP_MAD && instruction->operand_count == 4 &&
            instruction->operands[3].type == OPERAND_TYPE_CONSTANT_BUFFER &&
            instruction->operands[3].has_neg) {
            alpha = index;
        }
    }
    CHECK(product >= 0 && (blend ? difference >= 0 : alpha >= 0));
    CHECK(!hlsl_product_order_preserves_shared(ctx, -1));
    CHECK(!hlsl_product_order_preserves_shared(ctx, program->instruction_count));
    CHECK(!hlsl_product_order_explicit_blend(ctx, -1));
    USILInstruction *instruction = program->instructions + product;
    instruction->precise_mask = 1;
    CHECK(!hlsl_product_order_preserves_shared(ctx, product));
    instruction->precise_mask = 0;
    instruction->saturate = true;
    CHECK(!hlsl_product_order_preserves_shared(ctx, product));
    instruction->saturate = false;
    ctx->skip_instruction[product] = true;
    CHECK(!hlsl_product_order_preserves_shared(ctx, product));
    ctx->skip_instruction[product] = false;
    const int block = ctx->cfg.instruction_block[product];
    ctx->cfg.instruction_block[product] = -1;
    CHECK(!hlsl_product_order_preserves_shared(ctx, product));
    ctx->cfg.instruction_block[product] = block;
    for (int operand = 1; operand < 3; ++operand) {
        instruction->operands[operand].has_abs = true;
        CHECK(!hlsl_product_order_preserves_shared(ctx, product));
        instruction->operands[operand].has_abs = false;
    }
    if (blend) {
        CHECK(instruction->operands[0].destination_mask == (32 | 64 | 128));
        for (int index = difference; index <= difference + 1; ++index) {
            program->instructions[index].precise_mask = 1;
            CHECK(!hlsl_product_order_explicit_blend(ctx, difference));
            program->instructions[index].precise_mask = 0;
            ctx->skip_instruction[index] = true;
            CHECK(!hlsl_product_order_explicit_blend(ctx, difference));
            ctx->skip_instruction[index] = false;
        }
        DXBCOperand *source = &program->instructions[difference].operands[1];
        source->has_neg = false;
        CHECK(!hlsl_product_order_explicit_blend(ctx, difference));
        source->has_neg = true;
        CHECK(hlsl_product_order_explicit_blend(ctx, difference));
    } else {
        CHECK(program->instructions[alpha + 2].opcode == USIL_OP_DISCARD);
        program->instructions[alpha + 2].condition_test = DXBC_INSTRUCTION_TEST_ZERO;
        CHECK(!hlsl_product_order_preserves_shared(ctx, product));
        program->instructions[alpha + 2].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
        DXBCOperand *threshold = &program->instructions[alpha].operands[3];
        threshold->index_has_immediate[1] = false;
        CHECK(!hlsl_product_order_preserves_shared(ctx, product));
        threshold->index_has_immediate[1] = true;
    }
    CHECK(hlsl_product_order_preserves_shared(ctx, product));
    test_hlsl_analysis_destroy(ctx);

    /* Equal mathematical factors in the opposite decoded order are outside
     * this source-order contract, even with fresh SSA and dominance. */
    const DXBCOperand first = instruction->operands[1];
    const DXBCOperand second = instruction->operands[2];
    instruction->operands[1] = second;
    instruction->operands[2] = first;
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_product_order_preserves_shared(ctx, product));
    if (blend) {
        CHECK(!hlsl_product_order_explicit_blend(ctx, difference));
    }
    test_hlsl_analysis_destroy(ctx);
    instruction->operands[1] = first;
    instruction->operands[2] = second;
    return true;
}

static bool check_emission(USILProgram *program, bool blend) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, blend ? "mad(-" : "clip("));
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    return true;
}

static bool check_inplace(USILProgram *program) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && hlsl_product_order_explicit_blend(ctx, 10));
    USILInstruction *difference = program->instructions + 10;
    CHECK(difference->operands[0].register_index == difference->operands[1].register_index &&
          difference->operands[0].register_index != difference->operands[3].register_index);
    for (int node = 10; node <= 11; ++node) {
        program->instructions[node].precise_mask = 1;
        CHECK(!hlsl_product_order_explicit_blend(ctx, 10));
        program->instructions[node].precise_mask = 0;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_product_order_explicit_blend(ctx, 10));
        ctx->skip_instruction[node] = false;
    }
    difference->operands[1].has_neg = false;
    CHECK(!hlsl_product_order_explicit_blend(ctx, 10));
    difference->operands[1].has_neg = true;
    CHECK(hlsl_product_order_explicit_blend(ctx, 10));
    test_hlsl_analysis_destroy(ctx);
    return true;
}

static bool load_fixture(unsigned model, const char *name, HLSLAnalysisFixture *fixture) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_product_order_%s_sm%u.dxbc.b64",
        DXBC_PRODUCT_FIXTURE_DIRECTORY,
        name,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    return test_hlsl_analysis_fixture_load(path, fixture);
}

static bool check_fixture(unsigned model, const char *name, bool blend) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, name, &fixture));
    CHECK((!strcmp(name, "inplace") ? check_inplace(&fixture.program)
                                    : check_guards(&fixture.program, blend)) &&
          check_emission(&fixture.program, blend));
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_clamped(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "clamped", &fixture));
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
    CHECK(ctx && !hlsl_product_order_reverses_clamp(ctx, -1) &&
          !hlsl_product_order_reverses_clamp(ctx, fixture.program.instruction_count));
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        CHECK(hlsl_product_order_reverses_clamp(ctx, index) == (index == 4 || index == 5));
    }
    const int protected_nodes[] = {2, 4, 5, 6, 8, 9, 10};
    for (unsigned item = 0; item < sizeof(protected_nodes) / sizeof(*protected_nodes); ++item) {
        const int index = protected_nodes[item];
        USILInstruction *instruction = fixture.program.instructions + index;
        for (unsigned mutation = 0; mutation < 4; ++mutation) {
            const int block = ctx->cfg.instruction_block[index];
            instruction->precise_mask = mutation == 0 ? 1 : 0;
            instruction->saturate = mutation == 1;
            ctx->skip_instruction[index] = mutation == 2;
            if (mutation == 3) {
                ctx->cfg.instruction_block[index] = -1;
            }
            CHECK(!hlsl_product_order_reverses_clamp(ctx, 4) &&
                  !hlsl_product_order_reverses_clamp(ctx, 5));
            instruction->precise_mask = 0;
            instruction->saturate = false;
            ctx->skip_instruction[index] = false;
            ctx->cfg.instruction_block[index] = block;
        }
    }
    DXBCOperand *factor = &fixture.program.instructions[6].operands[1];
    factor->has_abs = true;
    CHECK(!hlsl_product_order_reverses_clamp(ctx, 4));
    factor->has_abs = false;
    fixture.program.has_parsed_signature_authority = false;
    CHECK(!hlsl_product_order_reverses_clamp(ctx, 4));
    fixture.program.has_parsed_signature_authority = true;
    CHECK(hlsl_product_order_reverses_clamp(ctx, 4));
    test_hlsl_analysis_destroy(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "r3.xyz = r2.xyz * r1.xyz;") &&
              strstr(source.buf, "r0.xyz = min(r3.xyz, r0.xyz);"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_half_clamp(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "half_clamp", &fixture));
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
    CHECK(ctx && hlsl_product_order_reverses_half_clamp(ctx, 9));
    CHECK(!hlsl_product_order_reverses_half_clamp(ctx, -1) &&
          !hlsl_product_order_reverses_half_clamp(ctx, fixture.program.instruction_count));
    const int nodes[] = {4, 6, 9};
    for (unsigned item = 0; item < sizeof(nodes) / sizeof(*nodes); ++item) {
        const int node = nodes[item];
        USILInstruction *instruction = fixture.program.instructions + node;
        instruction->precise_mask = 1;
        CHECK(!hlsl_product_order_reverses_half_clamp(ctx, 9));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_product_order_reverses_half_clamp(ctx, 9));
        instruction->saturate = false;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_product_order_reverses_half_clamp(ctx, 9));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_product_order_reverses_half_clamp(ctx, 9));
        ctx->cfg.instruction_block[node] = block;
    }
    DXBCOperand *half = &fixture.program.instructions[6].operands[2];
    for (unsigned word = 0; word < 4; ++word) {
        half->imm_values[word] ^= 1;
        half->immediate_words[word] ^= 1;
        CHECK(!hlsl_product_order_reverses_half_clamp(ctx, 9));
        half->imm_values[word] ^= 1;
        half->immediate_words[word] ^= 1;
    }
    CHECK(hlsl_product_order_reverses_half_clamp(ctx, 9));
    test_hlsl_analysis_destroy(ctx);
    USILInstruction *maximum = fixture.program.instructions + 9;
    const DXBCOperand first = maximum->operands[1];
    maximum->operands[1] = maximum->operands[2];
    maximum->operands[2] = first;
    ctx = test_hlsl_analysis_create(&fixture.program);
    CHECK(ctx && !hlsl_product_order_reverses_half_clamp(ctx, 9));
    test_hlsl_analysis_destroy(ctx);
    maximum->operands[2] = maximum->operands[1];
    maximum->operands[1] = first;
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "max(r1.xyz, r0.xyz)"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_curve_clamp(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "curve_clamp", &fixture));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && hlsl_product_order_reverses_curve_clamp(ctx, 5));
    CHECK(!hlsl_product_order_reverses_curve_clamp(ctx, -1) &&
          !hlsl_product_order_reverses_curve_clamp(ctx, program->instruction_count));
    for (int node = 2; node <= 5; ++node) {
        USILInstruction *instruction = program->instructions + node;
        instruction->precise_mask = 1;
        CHECK(!hlsl_product_order_reverses_curve_clamp(ctx, 5));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_product_order_reverses_curve_clamp(ctx, 5));
        instruction->saturate = false;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_product_order_reverses_curve_clamp(ctx, 5));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_product_order_reverses_curve_clamp(ctx, 5));
        ctx->cfg.instruction_block[node] = block;
    }
    static const int nodes[] = {2, 2, 4, 5};
    static const int operands[] = {2, 3, 3, 2};
    for (unsigned item = 0; item < sizeof(nodes) / sizeof(*nodes); ++item) {
        DXBCOperand *literal = &program->instructions[nodes[item]].operands[operands[item]];
        for (int word = 0; word < literal->imm_value_count; ++word) {
            literal->imm_values[word] ^= 1;
            literal->immediate_words[word] ^= 1;
            CHECK(!hlsl_product_order_reverses_curve_clamp(ctx, 5));
            literal->imm_values[word] ^= 1;
            literal->immediate_words[word] ^= 1;
        }
    }
    const int weight = hlsl_scalar_variable(ctx, 2, 1, 1);
    CHECK(weight >= 0 && ctx->ssa.ssa_var_defs[weight] == 1);
    ctx->ssa.ssa_var_defs[weight] = HLSL_DEFINITION_UNKNOWN;
    CHECK(!hlsl_product_order_reverses_curve_clamp(ctx, 5));
    ctx->ssa.ssa_var_defs[weight] = 1;
    CHECK(hlsl_product_order_reverses_curve_clamp(ctx, 5));
    test_hlsl_analysis_destroy(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "max(0.0f, r0.x)"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_paired_response(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "paired_response", &fixture));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_product_order_reverses_paired_response(ctx, -1) &&
          !hlsl_product_order_reverses_paired_response(ctx, program->instruction_count));
    int product = -1;
    for (int node = 0; node < program->instruction_count; ++node) {
        if (hlsl_product_order_reverses_paired_response(ctx, node)) {
            CHECK(product < 0);
            product = node;
        }
    }
    CHECK(product >= 3);
    for (int node = product - 3; node <= product; ++node) {
        USILInstruction *instruction = program->instructions + node;
        instruction->precise_mask = 1;
        CHECK(!hlsl_product_order_reverses_paired_response(ctx, product));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_product_order_reverses_paired_response(ctx, product));
        instruction->saturate = false;
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
        CHECK(!hlsl_product_order_reverses_paired_response(ctx, product));
        instruction->condition_test = DXBC_INSTRUCTION_TEST_NONE;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_product_order_reverses_paired_response(ctx, product));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_product_order_reverses_paired_response(ctx, product));
        ctx->cfg.instruction_block[node] = block;
        for (int operand = 1; operand < instruction->operand_count; ++operand) {
            instruction->operands[operand].has_abs = true;
            CHECK(!hlsl_product_order_reverses_paired_response(ctx, product));
            instruction->operands[operand].has_abs = false;
        }
    }
    int factor_lane = 0;
    while (!(program->instructions[product].operands[0].destination_mask & (16 << factor_lane))) {
        CHECK(++factor_lane < 4);
    }
    const int factor = hlsl_scalar_variable(ctx, product, 2, factor_lane);
    CHECK(factor >= 0);
    const int definition = ctx->ssa.ssa_var_defs[factor];
    ctx->ssa.ssa_var_defs[factor] = HLSL_DEFINITION_UNKNOWN;
    CHECK(!hlsl_product_order_reverses_paired_response(ctx, product));
    ctx->ssa.ssa_var_defs[factor] = definition;
    CHECK(hlsl_product_order_reverses_paired_response(ctx, product));
    test_hlsl_analysis_destroy(ctx);

    const int changed_nodes[] = {product - 2, product - 2, product};
    const int changed_operands[] = {1, 3, 2};
    for (unsigned item = 0; item < sizeof(changed_nodes) / sizeof(*changed_nodes); ++item) {
        DXBCOperand *source =
            &program->instructions[changed_nodes[item]].operands[changed_operands[item]];
        const DXBCOperand saved = *source;
        *source = program->instructions[product - 3].operands[2];
        ctx = test_hlsl_analysis_create(program);
        CHECK(ctx && !hlsl_product_order_reverses_paired_response(ctx, product));
        test_hlsl_analysis_destroy(ctx);
        *source = saved;
    }

    USILInstruction *instruction = program->instructions + product;
    const DXBCOperand first = instruction->operands[1];
    instruction->operands[1] = instruction->operands[2];
    instruction->operands[2] = first;
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_product_order_reverses_paired_response(ctx, product));
    test_hlsl_analysis_destroy(ctx);
    instruction->operands[2] = instruction->operands[1];
    instruction->operands[1] = first;

    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        StringBuilder repeated;
        sb_init(&source);
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options) &&
              hlsl_emit_with_options(program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_normal_sum(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "normal_sum", &fixture));
    USILProgram *program = &fixture.program;
    const int product = 6;
    const int sum = 10;
    CHECK(program->instruction_count > sum + 4 &&
          program->instructions[product].opcode == USIL_OP_MUL &&
          program->instructions[sum].opcode == USIL_OP_MAD);
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_product_order_preserves_normal_sum(ctx, product));
    test_hlsl_analysis_destroy(ctx);

    /* The native fixture covers the fallback. Swapping only its commutative
     * product exercises the alternate decoded order with independent SSA. */
    USILInstruction *instruction = program->instructions + product;
    const DXBCOperand first = instruction->operands[1];
    instruction->operands[1] = instruction->operands[2];
    instruction->operands[2] = first;
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && hlsl_product_order_preserves_normal_sum(ctx, product));
    CHECK(!hlsl_product_order_preserves_normal_sum(ctx, -1) &&
          !hlsl_product_order_preserves_normal_sum(ctx, program->instruction_count));
    const int nodes[] = {4, 5, product, sum, sum + 1, sum + 2, sum + 3, sum + 4};
    for (unsigned item = 0; item < sizeof(nodes) / sizeof(*nodes); ++item) {
        const int node = nodes[item];
        USILInstruction *changed = program->instructions + node;
        changed->precise_mask = 1;
        CHECK(!hlsl_product_order_preserves_normal_sum(ctx, product));
        changed->precise_mask = 0;
        changed->saturate = true;
        CHECK(!hlsl_product_order_preserves_normal_sum(ctx, product));
        changed->saturate = false;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_product_order_preserves_normal_sum(ctx, product));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_product_order_preserves_normal_sum(ctx, product));
        ctx->cfg.instruction_block[node] = block;
    }
    DXBCOperand *lower_bound = &program->instructions[sum + 2].operands[2];
    lower_bound->imm_values[0] ^= 1;
    lower_bound->immediate_words[0] ^= 1;
    CHECK(!hlsl_product_order_preserves_normal_sum(ctx, product));
    lower_bound->imm_values[0] ^= 1;
    lower_bound->immediate_words[0] ^= 1;
    const unsigned count = ctx->use_def.definition_use_counts[(size_t)product * 4u];
    CHECK(count > 0);
    ctx->use_def.definition_use_counts[(size_t)product * 4u] = 0;
    CHECK(!hlsl_product_order_preserves_normal_sum(ctx, product));
    ctx->use_def.definition_use_counts[(size_t)product * 4u] = count;
    CHECK(hlsl_product_order_preserves_normal_sum(ctx, product));
    test_hlsl_analysis_destroy(ctx);
    USILInstruction *normalization = program->instructions + sum + 4;
    const DXBCOperand normalized_scale = normalization->operands[1];
    normalization->operands[1] = normalization->operands[2];
    normalization->operands[2] = normalized_scale;
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && hlsl_product_order_preserves_normal_sum(ctx, product));
    test_hlsl_analysis_destroy(ctx);
    const DXBCOperand normalized_vector = normalization->operands[1];
    CHECK(program->instructions[15].opcode == USIL_OP_DP3);
    normalization->operands[1] = program->instructions[15].operands[1];
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_product_order_preserves_normal_sum(ctx, product));
    test_hlsl_analysis_destroy(ctx);
    normalization->operands[1] = normalized_vector;
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "r1.xyz = r0.xyz * r0.w;"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_final_blend(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "final_blend", &fixture));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && hlsl_product_order_reverses_final_blend(ctx, 0) &&
          hlsl_product_order_reverses_dot_clamp(ctx, 5));
    CHECK(!hlsl_product_order_reverses_final_blend(NULL, 0) &&
          !hlsl_product_order_reverses_dot_clamp(NULL, 5) &&
          !hlsl_product_order_reverses_final_blend(ctx, -1) &&
          !hlsl_product_order_reverses_dot_clamp(ctx, -1) &&
          !hlsl_product_order_reverses_final_blend(ctx, program->instruction_count) &&
          !hlsl_product_order_reverses_dot_clamp(ctx, program->instruction_count));
    for (int index = 0; index < 6; ++index) {
        USILInstruction *instruction = program->instructions + index;
        instruction->precise_mask = 1;
        CHECK(index >= 4 ? !hlsl_product_order_reverses_dot_clamp(ctx, 5)
                         : !hlsl_product_order_reverses_final_blend(ctx, 0));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(index >= 4 ? !hlsl_product_order_reverses_dot_clamp(ctx, 5)
                         : !hlsl_product_order_reverses_final_blend(ctx, 0));
        instruction->saturate = false;
        ctx->skip_instruction[index] = true;
        CHECK(index >= 4 ? !hlsl_product_order_reverses_dot_clamp(ctx, 5)
                         : !hlsl_product_order_reverses_final_blend(ctx, 0));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(index >= 4 ? !hlsl_product_order_reverses_dot_clamp(ctx, 5)
                         : !hlsl_product_order_reverses_final_blend(ctx, 0));
        ctx->cfg.instruction_block[index] = block;
    }
    DXBCOperand *literal = &program->instructions[5].operands[2];
    const uint32_t bits = literal->imm_values[0];
    const uint32_t rejected[] = {
        0, UINT32_C(0x38d1b718), UINT32_C(0xbf800000), UINT32_C(0x7f800000), UINT32_C(0x7fc00000)};
    for (unsigned value = 0; value < sizeof(rejected) / sizeof(*rejected); ++value) {
        literal->imm_values[0] = rejected[value];
        literal->immediate_words[0] = rejected[value];
        CHECK(!hlsl_product_order_reverses_dot_clamp(ctx, 5));
    }
    literal->imm_values[0] = bits;
    literal->immediate_words[0] = bits;
    CHECK(hlsl_product_order_reverses_dot_clamp(ctx, 5));
    test_hlsl_analysis_destroy(ctx);
    const DXBCOperand saved = program->instructions[3].operands[1];
    program->instructions[3].operands[1] = program->instructions[2].operands[1];
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_product_order_reverses_final_blend(ctx, 0));
    test_hlsl_analysis_destroy(ctx);
    program->instructions[3].operands[1] = saved;
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_shared_mad(unsigned model, const char *name) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, name, &fixture));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx);
    bool reverse = true;
    CHECK(!hlsl_product_order_shared_mad_sources(NULL, 0, &reverse) && reverse);
    CHECK(!hlsl_product_order_shared_mad_sources(ctx, -1, &reverse) && reverse);
    CHECK(!hlsl_product_order_shared_mad_sources(ctx, program->instruction_count, &reverse) &&
          reverse);
    int product = -1;
    for (int index = 0; index < program->instruction_count; ++index) {
        if (hlsl_product_order_shared_mad_sources(ctx, index, &reverse)) {
            CHECK(product < 0 && !reverse);
            product = index;
        }
    }
    CHECK(product >= 0 && !hlsl_product_order_shared_mad_sources(ctx, product, NULL));
    int blend = product + 1;
    while (
        blend < program->instruction_count && program->instructions[blend].opcode != USIL_OP_MAD) {
        ++blend;
    }
    CHECK(blend < program->instruction_count);
    const int nodes[] = {product, blend};
    for (unsigned node = 0; node < sizeof(nodes) / sizeof(*nodes); ++node) {
        const int index = nodes[node];
        USILInstruction *instruction = program->instructions + index;
        reverse = true;
        instruction->precise_mask = 1;
        CHECK(!hlsl_product_order_shared_mad_sources(ctx, product, &reverse) && reverse);
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_product_order_shared_mad_sources(ctx, product, &reverse) && reverse);
        instruction->saturate = false;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_product_order_shared_mad_sources(ctx, product, &reverse) && reverse);
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_product_order_shared_mad_sources(ctx, product, &reverse) && reverse);
        ctx->cfg.instruction_block[index] = block;
        instruction->operands[1].has_abs = true;
        CHECK(!hlsl_product_order_shared_mad_sources(ctx, product, &reverse) && reverse);
        instruction->operands[1].has_abs = false;
    }
    CHECK(hlsl_product_order_shared_mad_sources(ctx, product, &reverse) && !reverse);
    program->has_parsed_signature_authority = false;
    reverse = true;
    CHECK(!hlsl_product_order_shared_mad_sources(ctx, product, &reverse) && reverse);
    program->has_parsed_signature_authority = true;
    test_hlsl_analysis_destroy(ctx);

    /* The earlier MUL may decode either orientation. The later MAD chooses
     * the common product's source order, with fresh SSA for each operand edit. */
    USILInstruction *instruction = program->instructions + product;
    const DXBCOperand first = instruction->operands[1];
    instruction->operands[1] = instruction->operands[2];
    instruction->operands[2] = first;
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && hlsl_product_order_shared_mad_sources(ctx, product, &reverse) && reverse);
    test_hlsl_analysis_destroy(ctx);
    instruction->operands[2] = instruction->operands[1];
    instruction->operands[1] = first;

    DXBCOperand *source = &program->instructions[blend].operands[2];
    const DXBCOperand saved = *source;
    *source = program->instructions[blend].operands[3];
    source->has_neg = false;
    source->extended_token_count = 0;
    source->extended_tokens = NULL;
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_product_order_shared_mad_sources(ctx, product, &reverse));
    test_hlsl_analysis_destroy(ctx);
    *source = saved;
    if (source->type == OPERAND_TYPE_CONSTANT_BUFFER) {
        CHECK(program->cbuffer_count == 1 && program->cbuffers[0].size == 1);
        program->cbuffers[0].size = 2;
        source->rel_offset0 = 1;
        source->index_values[1] = 1;
        ctx = test_hlsl_analysis_create(program);
        CHECK(ctx && !hlsl_product_order_shared_mad_sources(ctx, product, &reverse));
        test_hlsl_analysis_destroy(ctx);
        *source = saved;
        program->cbuffers[0].size = 1;
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_unit_pair(unsigned model, bool eligible) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, eligible ? "unit_pair" : "unit_pair_ascending", &fixture));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && program->temp_count <= 16);
    ctx->use_uint_temps = true;
    HLSLTempLaneFlags integers[16] = {{false}};
    HLSLTempLaneFlags floats[16] = {{false}};
    HLSLTempLaneFlags deferred[16] = {{false}};
    HLSLTempLaneFlags redirected[16] = {{false}};
    ctx->has_int_temp = integers;
    ctx->has_ftoi_temp = floats;
    ctx->has_deferred_float = deferred;
    ctx->has_write_redirect = redirected;
    CHECK(!hlsl_product_order_reverses_unit_pair(NULL, 0) &&
          !hlsl_product_order_reverses_unit_pair(ctx, -1) &&
          !hlsl_product_order_reverses_unit_pair(ctx, program->instruction_count));
    int select = -1;
    for (int index = 0; index < program->instruction_count; ++index) {
        if (hlsl_product_order_reverses_unit_pair(ctx, index)) {
            CHECK(select < 0);
            select = index;
        }
    }
    CHECK((select >= 0) == eligible);
    if (eligible) {
        USILInstruction *instruction = program->instructions + select;
        instruction->precise_mask = 1;
        CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
        instruction->saturate = false;
        for (int operand = 0; operand < 4; ++operand) {
            instruction->operands[operand].min_precision = 1;
            CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
            instruction->operands[operand].min_precision = 0;
        }
        ctx->skip_instruction[select] = true;
        CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
        ctx->skip_instruction[select] = false;
        const int block = ctx->cfg.instruction_block[select];
        ctx->cfg.instruction_block[select] = -1;
        CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
        ctx->cfg.instruction_block[select] = block;
        const int reg = instruction->operands[0].register_index;
        int lane = 0;
        while (!(instruction->operands[0].destination_mask & (16 << lane))) {
            ++lane;
        }
        redirected[reg][lane] = true;
        CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
        redirected[reg][lane] = false;
        integers[reg][lane] = true;
        CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
        integers[reg][lane] = false;
        instruction->operands[1].index_has_immediate[1] = false;
        CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
        instruction->operands[1].index_has_immediate[1] = true;
        ctx->use_uint_temps = false;
        CHECK(!hlsl_product_order_reverses_unit_pair(ctx, select));
        ctx->use_uint_temps = true;
        CHECK(hlsl_product_order_reverses_unit_pair(ctx, select));
    }
    test_hlsl_analysis_destroy(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK((strstr(source.buf, ").yx = asuint(") != NULL) == eligible);
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_shifted_buffer_select(USILProgram *program, int select) {
    DXBCOperand *selected = program->instructions[select].operands + 2;
    const DXBCOperand saved = *selected;
    for (int lane = 0; lane < 4; ++lane) {
        ++selected->swizzle[lane];
    }
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && program->temp_count <= 16);
    ctx->use_uint_temps = true;
    HLSLTempLaneFlags flags[16] = {{false}};
    ctx->has_int_temp = flags;
    ctx->has_ftoi_temp = flags;
    ctx->has_deferred_float = flags;
    ctx->has_write_redirect = flags;
    CHECK(hlsl_product_order_rotates_buffer_select(ctx, select));
    --selected->swizzle[0];
    CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
    test_hlsl_analysis_destroy(ctx);
    *selected = saved;
    return true;
}

static bool check_buffer_select(unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(model, "buffer_select_live", &fixture));
    USILProgram *program = &fixture.program;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && program->temp_count <= 16);
    ctx->use_uint_temps = true;
    HLSLTempLaneFlags integers[16] = {{false}};
    HLSLTempLaneFlags floats[16] = {{false}};
    HLSLTempLaneFlags deferred[16] = {{false}};
    HLSLTempLaneFlags redirected[16] = {{false}};
    ctx->has_int_temp = integers;
    ctx->has_ftoi_temp = floats;
    ctx->has_deferred_float = deferred;
    ctx->has_write_redirect = redirected;
    CHECK(!hlsl_product_order_rotates_buffer_select(NULL, 0) &&
          !hlsl_product_order_rotates_buffer_select(ctx, -1) &&
          !hlsl_product_order_rotates_buffer_select(ctx, program->instruction_count));
    int select = -1;
    for (int index = 0; index < program->instruction_count; ++index) {
        if (hlsl_product_order_rotates_buffer_select(ctx, index)) {
            CHECK(select < 0);
            select = index;
        }
    }
    CHECK(select >= 0);
    USILInstruction *instruction = program->instructions + select;
    const DXBCOperand saved_condition = instruction->operands[1];
    instruction->operands[1].register_index = instruction->operands[0].register_index;
    instruction->operands[1].index_values[0] = (unsigned)instruction->operands[0].register_index;
    CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
    instruction->operands[1] = saved_condition;
    for (int operand = 0; operand < 4; ++operand) {
        instruction->operands[operand].min_precision = 1;
        CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
        instruction->operands[operand].min_precision = 0;
    }
    for (int lane = 0; lane < 3; ++lane) {
        HLSLScalarValue fallback;
        CHECK(hlsl_scalar_value(ctx, select, 3, lane, &fallback));
        const int definition = ctx->ssa.ssa_var_defs[fallback.variable];
        CHECK(definition >= 0);
        USILInstruction *load = program->instructions + definition;
        load->precise_mask = 1;
        CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
        load->precise_mask = 0;
        ctx->skip_instruction[definition] = true;
        CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
        ctx->skip_instruction[definition] = false;
        const int block = ctx->cfg.instruction_block[definition];
        ctx->cfg.instruction_block[definition] = -1;
        CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
        ctx->cfg.instruction_block[definition] = block;
        const DXBCOperand saved = load->operands[1];
        ++load->operands[1].rel_offset0;
        ++load->operands[1].index_values[1];
        CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
        load->operands[1] = saved;
        load->operands[1].swizzle[0] = (saved.swizzle[0] + 1u) % 4u;
        CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
        load->operands[1] = saved;
    }
    bool scrambled[512] = {false};
    CHECK((size_t)(program->instruction_count + 1) * (size_t)ctx->temp_state_count <=
          sizeof(scrambled));
    ctx->inst_reg_is_scrambled = scrambled;
    scrambled[(size_t)(select + 1) * (size_t)ctx->temp_state_count +
              (unsigned)instruction->operands[0].register_index] = true;
    CHECK(!hlsl_product_order_rotates_buffer_select(ctx, select));
    ctx->inst_reg_is_scrambled = NULL;
    CHECK(hlsl_product_order_rotates_buffer_select(ctx, select));
    test_hlsl_analysis_destroy(ctx);
    CHECK(check_shifted_buffer_select(program, select));
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        if (!mode) {
            CHECK(strstr(source.buf, ").yzx = asuint("));
        }
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    return check_fixture(4, "alpha", false) && check_fixture(5, "alpha", false) &&
                   check_fixture(4, "blend", true) && check_fixture(5, "blend", true) &&
                   check_fixture(4, "inplace", true) && check_fixture(5, "inplace", true) &&
                   check_clamped(4) && check_clamped(5) && check_half_clamp(4) &&
                   check_half_clamp(5) && check_curve_clamp(4) && check_curve_clamp(5) &&
                   check_paired_response(4) && check_paired_response(5) && check_normal_sum(4) &&
                   check_normal_sum(5) && check_final_blend(4) && check_final_blend(5) &&
                   check_shared_mad(4, "shared_mad") && check_shared_mad(5, "shared_mad") &&
                   check_shared_mad(4, "shared_mad_scalar") &&
                   check_shared_mad(5, "shared_mad_scalar") && check_unit_pair(4, true) &&
                   check_unit_pair(5, true) && check_unit_pair(4, false) &&
                   check_unit_pair(5, false) && check_buffer_select(4) && check_buffer_select(5)
               ? 0
               : 1;
}
