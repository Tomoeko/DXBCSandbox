// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_uv_rotation.h"
#include "translation/hlsl_scalar_value.h"
#include "translation/hlsl_source_quality.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static void dispose_analysis(HLSLEmitterContext *ctx) {
    hlsl_uv_rotation_dispose(ctx);
    hlsl_uv_rotation_dispose(ctx);
    test_hlsl_analysis_destroy(ctx);
}

static bool check_guards(USILProgram *program) {
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && hlsl_uv_rotation_matches(ctx, 0));
    CHECK(!hlsl_uv_rotation_matches(ctx, -1));
    CHECK(!hlsl_uv_rotation_matches(ctx, program->instruction_count));
    HLSLScalarValue cosine;
    CHECK(hlsl_scalar_value(ctx, 3, 2, 0, &cosine));
    CHECK(ctx->ssa.ssa_var_defs[cosine.variable] == 0);
    CHECK(cosine.operand.register_index == program->instructions[0].operands[1].register_index);
    const int slot = (3 * DXBC_MAX_OPERANDS + 2) * 4;
    ctx->ssa.operand_ssa_vars[slot] = ctx->ssa.operand_ssa_vars[0];
    CHECK(!hlsl_scalar_value(ctx, 3, 2, 0, &cosine));
    CHECK(!hlsl_uv_rotation_matches(ctx, 0));
    ctx->ssa.operand_ssa_vars[slot] = cosine.variable;
    CHECK(hlsl_uv_rotation_matches(ctx, 0));
    for (int node = 0; node < 6; ++node) {
        USILInstruction *instruction = program->instructions + node;
        instruction->saturate = true;
        CHECK(!hlsl_uv_rotation_matches(ctx, 0));
        instruction->saturate = false;
        instruction->precise_mask = 1;
        CHECK(!hlsl_uv_rotation_matches(ctx, 0));
        instruction->precise_mask = 0;
        ctx->skip_instruction[node] = true;
        CHECK(!hlsl_uv_rotation_matches(ctx, 0));
        ctx->skip_instruction[node] = false;
        const int block = ctx->cfg.instruction_block[node];
        ctx->cfg.instruction_block[node] = -1;
        CHECK(!hlsl_uv_rotation_matches(ctx, 0));
        ctx->cfg.instruction_block[node] = block;
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            DXBCOperand *value = instruction->operands + operand;
            value->min_precision = 1;
            CHECK(!hlsl_uv_rotation_matches(ctx, 0));
            value->min_precision = 0;
        }
    }
    DXBCOperand *literal = &program->instructions[1].operands[2];
    for (unsigned word = 0; word < 4; ++word) {
        literal->imm_values[word] ^= 1;
        literal->immediate_words[word] ^= 1;
        CHECK(!hlsl_uv_rotation_matches(ctx, 0));
        literal->imm_values[word] ^= 1;
        literal->immediate_words[word] ^= 1;
    }
    DXBCOperand *write = &program->instructions[0].operands[1];
    const DXBCOperand saved = *write;
    *write = program->instructions[0].operands[0];
    CHECK(!hlsl_uv_rotation_matches(ctx, 0));
    *write = saved;
    program->has_parsed_signature_authority = false;
    CHECK(!hlsl_uv_rotation_matches(ctx, 0));
    program->has_parsed_signature_authority = true;
    CHECK(hlsl_uv_rotation_matches(ctx, 0));
    dispose_analysis(ctx);

    /* A later texture coordinate may not observe the suppressed cosine. */
    DXBCOperand *coordinate = &program->instructions[6].operands[1];
    const DXBCOperand original = *coordinate;
    coordinate->register_index = saved.register_index;
    coordinate->index_values[0] = (unsigned)saved.register_index;
    coordinate->swizzle_mode = 2;
    coordinate->swizzle[0] = 0;
    ctx = test_hlsl_analysis_create(program);
    CHECK(ctx && !hlsl_uv_rotation_matches(ctx, 0));
    dispose_analysis(ctx);
    *coordinate = original;
    return true;
}

static bool check_emission(USILProgram *program) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float2 dxbc_uv_point_0 = "));
        CHECK(strstr(source.buf, "dxbc_uv_point_0.x * dxbc_uv_cosine_0 - "));
        CHECK(
            quality.classification != HLSL_SOURCE_QUALITY_CLEAN && quality.counts.incomplete_units);
        StringBuilder repeated;
        sb_init(&repeated);
        CHECK(hlsl_emit_with_options(program, &repeated, NULL, NULL, NULL, &options));
        CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
        sb_free(&repeated);
        sb_free(&source);
        const char *reserved = "dxbc_uv_point_0";
        options.reserved_preprocessor_identifiers = &reserved;
        options.reserved_preprocessor_identifier_count = 1;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float2 dxbc_uv_point_0_1 = "));
        sb_free(&source);
    }
    return true;
}

static bool check_fixture(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_uv_rotation_sm%u.dxbc.b64",
        DXBC_ROTATION_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    CHECK(check_guards(&fixture.program) && check_emission(&fixture.program));
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_named_packing(unsigned model, bool vector) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_uv_rotation_%spacking_sm%u.dxbc.b64",
        DXBC_ROTATION_FIXTURE_DIRECTORY,
        vector ? "vector_" : "",
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    SerializedVariable variables[] = {{.name = "tint", .layout = {32, 0, 0, 4, 0, 0}},
        {.name = "selector", .layout = {60, 0, 1, 1, 0, 0}},
        {.name = "shift", .layout = {64, 0, 0, 1, 0, 0}}};
    SerializedConstantBuffer buffer = {
        .name = "RotationInputs", .size = 80, .var_count = 3, .variables = variables};
    SerializedResourceParam binding = {
        .name = buffer.name, .bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER, .bind_index = 5};
    SerializedProgramParameters parameters = {
        .cb_count = 1, .constant_buffers = &buffer, .res_count = 1, .resources = &binding};
    USILInstruction *comparison = NULL;
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        if (fixture.program.instructions[index].opcode == USIL_OP_IEQ) {
            comparison = &fixture.program.instructions[index];
            break;
        }
    }
    CHECK(comparison && comparison->operands[1].type == OPERAND_TYPE_CONSTANT_BUFFER);
    CHECK(get_mask_component_count(comparison->operands[0].destination_mask) == (vector ? 4 : 1));
    for (unsigned mode = 0; mode < 2; ++mode) {
        for (unsigned common = 0; common < 2; ++common) {
            HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
            options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
            const SerializedProgramParameters *stage_parameters = common ? NULL : &parameters;
            const SerializedProgramParameters *common_parameters = common ? &parameters : NULL;
            StringBuilder source;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(
                &fixture.program, &source, stage_parameters, common_parameters, NULL, &options));
            CHECK(strstr(source.buf, "float2 dxbc_uv_point_0 = "));
            CHECK(strstr(source.buf, "float4 tint;") && strstr(source.buf, "int selector;") &&
                  strstr(source.buf, "float shift;"));
            CHECK(strstr(source.buf, "float4 cb5_0;") && strstr(source.buf, "float4 cb5_1;") &&
                  strstr(source.buf, "float3 cb5_pad_48;") &&
                  strstr(source.buf, "float3 cb5_pad_68;"));
            CHECK(!strstr(source.buf, "packoffset"));
            sb_free(&source);

            const DXBCOperand first = comparison->operands[1];
            comparison->operands[1] = comparison->operands[2];
            comparison->operands[2] = first;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(
                &fixture.program, &source, stage_parameters, common_parameters, NULL, &options));
            CHECK(strstr(source.buf, "int selector : packoffset(c3.w)"));
            sb_free(&source);
            comparison->operands[2] = comparison->operands[1];
            comparison->operands[1] = first;

            DXBCOperand *center = &fixture.program.instructions[1].operands[2];
            center->imm_values[1] ^= 1;
            center->immediate_words[1] ^= 1;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(
                &fixture.program, &source, stage_parameters, common_parameters, NULL, &options));
            CHECK(!strstr(source.buf, "float2 dxbc_uv_point_0 = ") &&
                  strstr(source.buf, "int selector : packoffset(c3.w)"));
            sb_free(&source);
            center->imm_values[1] ^= 1;
            center->immediate_words[1] ^= 1;
        }
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_coordinate_order(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_uv_coordinate_sm%u.dxbc.b64",
        DXBC_ROTATION_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
    CHECK(ctx);
    int subtract = -1;
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        if (hlsl_uv_coordinate_matches(ctx, index)) {
            CHECK(subtract == -1);
            subtract = index;
        }
    }
    CHECK(subtract >= 0);
    CHECK(!hlsl_uv_coordinate_matches(ctx, -1));
    CHECK(!hlsl_uv_coordinate_matches(ctx, fixture.program.instruction_count));
    const int mask = fixture.program.instructions[subtract].operands[0].destination_mask;
    int first_lane = 0;
    while (!(mask & (16 << first_lane))) {
        ++first_lane;
    }
    HLSLScalarValue offset;
    CHECK(hlsl_scalar_value(ctx, subtract, 1, first_lane, &offset));
    const int scroll = ctx->ssa.ssa_var_defs[offset.variable] - 2;
    CHECK(scroll >= 0);
    const int nodes[] = {scroll, scroll + 1, scroll + 2, subtract, subtract + 1};
    for (unsigned item = 0; item < sizeof(nodes) / sizeof(nodes[0]); ++item) {
        const int index = nodes[item];
        USILInstruction *node = fixture.program.instructions + index;
        node->saturate = true;
        CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
        node->saturate = false;
        node->precise_mask = 1;
        CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
        node->precise_mask = 0;
        ctx->skip_instruction[index] = true;
        CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
        ctx->skip_instruction[index] = false;
        const int block = ctx->cfg.instruction_block[index];
        ctx->cfg.instruction_block[index] = -1;
        CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
        ctx->cfg.instruction_block[index] = block;
        for (int operand = 0; operand < node->operand_count; ++operand) {
            node->operands[operand].min_precision = 1;
            CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
            node->operands[operand].min_precision = 0;
        }
    }
    DXBCOperand *literal = &fixture.program.instructions[scroll].operands[1];
    for (unsigned word = 0; word < 4; ++word) {
        literal->imm_values[word] = UINT32_C(0x80000000);
        literal->immediate_words[word] = UINT32_C(0x80000000);
        CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
        literal->imm_values[word] = 0;
        literal->immediate_words[word] = 0;
    }
    DXBCOperand *denominator = &fixture.program.instructions[subtract + 1].operands[2];
    const DXBCOperand saved = *denominator;
    denominator->swizzle[first_lane] ^= 1;
    CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
    *denominator = saved;
    DXBCOperand *vector = &fixture.program.instructions[scroll + 1].operands[1];
    const DXBCOperand buffer = *vector;
    vector->index_has_immediate[1] = false;
    CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
    *vector = buffer;
    fixture.program.has_parsed_signature_authority = false;
    CHECK(!hlsl_uv_coordinate_matches(ctx, subtract));
    fixture.program.has_parsed_signature_authority = true;
    CHECK(hlsl_uv_coordinate_matches(ctx, subtract));
    dispose_analysis(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "uint4(0u, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu)"));
        CHECK(strstr(source.buf, ").yx = asuint("));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static DXBCOperand packet_temporary(int reg, int mask, unsigned swizzle) {
    DXBCOperand value = {.type = OPERAND_TYPE_TEMP,
        .register_index = reg,
        .register_index_dim = 1,
        .destination_mask = (uint8_t)mask,
        .swizzle_mode = mask ? 0 : 1};
    value.index_has_immediate[0] = true;
    value.index_values[0] = (unsigned)reg;
    for (int lane = 0; lane < 4; ++lane) {
        value.swizzle[lane] = (uint8_t)((swizzle >> (2 * lane)) & 3u);
    }
    return value;
}

static DXBCOperand packet_literal(uint32_t bits) {
    DXBCOperand value = {.type = OPERAND_TYPE_IMMEDIATE32,
        .swizzle_mode = 2,
        .imm_value_count = 1,
        .immediate_word_count = 1};
    value.imm_values[0] = value.immediate_words[0] = bits;
    return value;
}

static bool check_coordinate_packet(unsigned model) {
    char path[1024];
    snprintf(path,
        sizeof(path),
        "%s/compiler_uv_join_sm%u.dxbc.b64",
        DXBC_ROTATION_FIXTURE_DIRECTORY,
        model);
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    const USILInstruction *level = NULL;
    const USILInstruction *gradient = NULL;
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        const USILInstruction *instruction = fixture.program.instructions + index;
        if (instruction->opcode == USIL_OP_SAMPLE_L) {
            level = instruction;
        } else if (instruction->opcode == USIL_OP_SAMPLE_D) {
            gradient = instruction;
        }
    }
    CHECK(level && gradient);
    DXBCOperand input = packet_temporary(0, 0, 0xe4u);
    input.type = OPERAND_TYPE_INPUT;
    DXBCOperand upper_input = input;
    upper_input.swizzle[2] = 0;
    upper_input.swizzle[3] = 1;
    DXBCOperand lower_input = input;
    lower_input.swizzle[0] = 1;
    lower_input.swizzle[1] = 0;
    DXBCOperand condition = packet_temporary(1, 0, 0);
    condition.type = OPERAND_TYPE_CONSTANT_BUFFER;
    condition.register_index_dim = 2;
    condition.index_has_immediate[1] = true;
    DXBCOperand output = packet_temporary(0, 240, 0);
    output.type = OPERAND_TYPE_OUTPUT;
    /* Only the parsed interface is borrowed. This independently assembled
     * body checks a valid two-pair SSA join, not a native compiler receipt. */
    USILInstruction code[] = {{.opcode = USIL_OP_MOV,
                                  .operand_count = 2,
                                  .operands = {packet_temporary(2, 240, 0), packet_literal(0)}},
        {.opcode = USIL_OP_IF,
            .operand_count = 1,
            .condition_test = DXBC_INSTRUCTION_TEST_NONZERO,
            .operands = {condition}},
        {.opcode = USIL_OP_LOOP},
        *level,
        {.opcode = USIL_OP_BREAK},
        {.opcode = USIL_OP_ENDLOOP},
        {.opcode = USIL_OP_MOV,
            .operand_count = 2,
            .operands = {packet_temporary(3, 192, 0), packet_temporary(4, 0, 0x40u)}},
        {.opcode = USIL_OP_MOV,
            .operand_count = 2,
            .operands = {packet_temporary(3, 48, 0), packet_temporary(4, 0, 0x0eu)}},
        {.opcode = USIL_OP_ELSE},
        {.opcode = USIL_OP_MOV,
            .operand_count = 2,
            .operands = {packet_temporary(3, 192, 0), upper_input}},
        {.opcode = USIL_OP_MOV,
            .operand_count = 2,
            .operands = {packet_temporary(3, 48, 0), lower_input}},
        {.opcode = USIL_OP_ENDIF},
        *gradient,
        {.opcode = USIL_OP_AND,
            .operand_count = 3,
            .operands = {packet_temporary(6, 16, 0),
                packet_temporary(5, 0, 255u),
                packet_literal(7)}},
        {.opcode = USIL_OP_MOV,
            .operand_count = 2,
            .operands = {output, packet_temporary(5, 0, 0xe4u)}},
        {.opcode = USIL_OP_RET}};
    code[3].operands[0] = packet_temporary(4, 240, 0);
    code[3].operands[1] = input;
    code[12].operands[0] = packet_temporary(5, 240, 0);
    code[12].operands[1] = packet_temporary(3, 0, 0x0eu);
    code[12].operands[4] = packet_temporary(2, 0, 0xe4u);
    code[12].operands[5] = packet_temporary(2, 0, 0x0eu);
    USILProgram program = fixture.program;
    program.instructions = code;
    program.instruction_count = program.instruction_alloc = sizeof(code) / sizeof(*code);
    program.temp_count = 8;
    for (int index = 0; index < program.instruction_count; ++index) {
        code[index].source_instruction_index = (unsigned)index;
        snprintf(
            code[index].original_asm, sizeof(code[index].original_asm), "synthetic uv %d", index);
    }
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    HLSLTempLaneFlags flags[8] = {{false}};
    ctx->has_int_temp = flags;
    ctx->has_ftoi_temp = flags;
    ctx->has_deferred_float = flags;
    ctx->has_write_redirect = flags;
    DXBCOperand packet = {.register_index = 73, .destination_mask = 48};
    CHECK(!hlsl_uv_join_packet(NULL, 12, &packet));
    CHECK(!hlsl_uv_join_packet(ctx, -1, &packet));
    CHECK(!hlsl_uv_join_packet(ctx, 12, NULL));
    CHECK(hlsl_uv_join_packet(ctx, 12, &packet));
    CHECK(packet.register_index == 3 && packet.destination_mask == 240);
    flags[3][0] = true;
    CHECK(!hlsl_uv_join_packet(ctx, 12, &packet));
    flags[3][0] = false;
    const int block = ctx->cfg.instruction_block[12];
    HLSLBlockPhis *phis = ctx->ssa.block_phis + block;
    bool checked = false;
    for (int index = 0; index < phis->phi_count; ++index) {
        HLSLPhiNode *phi = phis->phis + index;
        if (phi->register_index == 3 && phi->component == 0) {
            const int incoming = phi->incoming_vars[1];
            phi->incoming_vars[1] = phi->incoming_vars[0];
            CHECK(!hlsl_uv_join_packet(ctx, 12, &packet));
            phi->incoming_vars[1] = incoming;
            checked = true;
        }
    }
    CHECK(checked && hlsl_uv_join_packet(ctx, 12, &packet));
    dispose_analysis(ctx);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    sb_init(&source);
    CHECK(hlsl_emit_with_options(&program, &source, NULL, NULL, NULL, &options));
    CHECK(strstr(source.buf, "r3.z & ~r3.z") && strstr(source.buf, "r3.x & ~r3.x"));
    CHECK(strstr(source.buf, "r3 = r3 + 1u;"));
    sb_free(&source);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_coordinate_join(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_uv_join_sm%u.dxbc.b64",
        DXBC_ROTATION_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
    CHECK(ctx);
    ctx->use_uint_temps = true;
    DXBCOperand coordinate = {.register_index = 123};
    CHECK(!hlsl_uv_join_coordinate(NULL, 0, &coordinate) && coordinate.register_index == 123);
    CHECK(!hlsl_uv_join_coordinate(ctx, -1, &coordinate) && coordinate.register_index == 123);
    CHECK(!hlsl_uv_join_coordinate(ctx, fixture.program.instruction_count, &coordinate));
    int sample = -1;
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        if (hlsl_uv_join_coordinate(ctx, index, &coordinate)) {
            CHECK(sample < 0 && coordinate.type == OPERAND_TYPE_TEMP &&
                  coordinate.swizzle_mode == 0 &&
                  get_mask_component_count(coordinate.destination_mask) == 2);
            sample = index;
        }
    }
    CHECK(sample > 0 && !hlsl_uv_join_coordinate(ctx, sample, NULL));
    const int branch = ctx->cfg.instruction_flow[sample - 1].jump_scope;
    const int nodes[] = {sample, sample - 1, branch};
    for (unsigned node = 0; node < sizeof(nodes) / sizeof(*nodes); ++node) {
        USILInstruction *instruction = fixture.program.instructions + nodes[node];
        instruction->precise_mask = 1;
        CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
        instruction->precise_mask = 0;
        instruction->saturate = true;
        CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
        instruction->saturate = false;
        ctx->skip_instruction[nodes[node]] = true;
        CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
        ctx->skip_instruction[nodes[node]] = false;
    }
    const int block = ctx->cfg.instruction_block[sample];
    ctx->cfg.instruction_block[sample] = ctx->cfg.block_count;
    CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    ctx->cfg.instruction_block[sample] = block;
    ctx->use_uint_temps = false;
    CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    ctx->use_uint_temps = true;
    fixture.program.has_parsed_signature_authority = false;
    CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    fixture.program.has_parsed_signature_authority = true;
    USILInstruction *instruction = fixture.program.instructions + sample;
    instruction->operands[1].min_precision = 1;
    CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    instruction->operands[1].min_precision = 0;
    instruction->operands[1].has_abs = true;
    CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    instruction->operands[1].has_abs = false;
    const int destination = instruction->operands[0].register_index;
    instruction->operands[0].register_index = instruction->operands[1].register_index;
    CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    instruction->operands[0].register_index = destination;
    const int variable = hlsl_scalar_variable(ctx, sample, 1, 0);
    HLSLPhiNode *selected = NULL;
    for (int index = 0; index < ctx->ssa.block_phis[block].phi_count; ++index) {
        HLSLPhiNode *phi = ctx->ssa.block_phis[block].phis + index;
        if (phi->ssa_var == variable) {
            selected = phi;
        }
    }
    CHECK(selected);
    const int incoming = selected->incoming_vars[1];
    selected->incoming_vars[1] = selected->incoming_vars[0];
    CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    selected->incoming_vars[1] = incoming;
    int sampled = -1;
    for (int index = branch + 1; index < sample - 1; ++index) {
        if (fixture.program.instructions[index].opcode == USIL_OP_LOOP) {
            for (int body = index + 1; body < ctx->cfg.instruction_flow[index].end; ++body) {
                if (fixture.program.instructions[body].opcode == USIL_OP_SAMPLE_L) {
                    CHECK(sampled < 0);
                    sampled = body;
                }
            }
        }
    }
    CHECK(sampled >= 0);
    ctx->skip_instruction[sampled] = true;
    CHECK(!hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    ctx->skip_instruction[sampled] = false;
    CHECK(hlsl_uv_join_coordinate(ctx, sample, &coordinate));
    dispose_analysis(ctx);
    for (unsigned mode = 0; mode < 2; ++mode) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, " & ~") && strstr(source.buf, " + 1u; }"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    hlsl_uv_rotation_dispose(NULL);
    return check_fixture(4) && check_fixture(5) && check_named_packing(4, false) &&
                   check_named_packing(5, false) && check_named_packing(4, true) &&
                   check_named_packing(5, true) && check_coordinate_order(4) &&
                   check_coordinate_order(5) && check_coordinate_join(4) &&
                   check_coordinate_join(5) && check_coordinate_packet(4) &&
                   check_coordinate_packet(5)
               ? 0
               : 1;
}
