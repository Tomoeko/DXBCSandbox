// SPDX-License-Identifier: GPL-3.0-only
#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_source_quality.h"
#include "translation/hlsl_uniform_product.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            return false; \
        } \
    } while (0)

typedef struct {
    SerializedVariable variables[2];
    SerializedConstantBuffer buffer;
    SerializedResourceParam binding;
    SerializedProgramParameters parameters;
} Metadata;

static void metadata_init(Metadata *metadata) {
    metadata->variables[0] =
        (SerializedVariable){.name = "coefficient", .layout = {48, 0, 0, 1, 0, 0}};
    metadata->variables[1] = (SerializedVariable){.name = "offset", .layout = {52, 0, 0, 1, 0, 0}};
    metadata->buffer = (SerializedConstantBuffer){
        .name = "ControlledInputs", .size = 96, .var_count = 2, .variables = metadata->variables};
    metadata->binding = (SerializedResourceParam){.name = metadata->buffer.name,
        .bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER,
        .bind_index = 2};
    metadata->parameters = (SerializedProgramParameters){.cb_count = 1,
        .constant_buffers = &metadata->buffer,
        .res_count = 1,
        .resources = &metadata->binding};
}

static bool check_emission(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_uniform_product_sm%u.dxbc.b64",
        DXBC_UNIFORM_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    Metadata metadata = {0};
    metadata_init(&metadata);
    CHECK(fixture.program.instructions[0].opcode == USIL_OP_MUL);
    for (unsigned readable = 0; readable < 2; ++readable) {
        for (unsigned common = 0; common < 2; ++common) {
            HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
            options.mode = readable ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
            HLSLSourceQualityResult quality;
            options.source_quality = &quality;
            const SerializedProgramParameters *stage = common ? NULL : &metadata.parameters;
            const SerializedProgramParameters *shared = common ? &metadata.parameters : NULL;
            StringBuilder source;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(&fixture.program, &source, stage, shared, NULL, &options));
            CHECK(strstr(source.buf,
                model == 4 ? "precise float dxbc_uniform_product_0 = coefficient * "
                           : "static const float dxbc_uniform_product_0 = coefficient * "));
            CHECK(strstr(source.buf, "r0.x = dxbc_uniform_product_0;"));
            CHECK(!strstr(source.buf, "packoffset"));
            CHECK(strstr(source.buf, "float2 cb2_pad_56;") && strstr(source.buf, "float4 cb2_5;"));
            CHECK(quality.classification != HLSL_SOURCE_QUALITY_CLEAN &&
                  quality.counts.incomplete_units);
            StringBuilder repeated;
            sb_init(&repeated);
            CHECK(
                hlsl_emit_with_options(&fixture.program, &repeated, stage, shared, NULL, &options));
            CHECK(source.len == repeated.len && !strcmp(source.buf, repeated.buf));
            sb_free(&repeated);
            sb_free(&source);
            const char *reserved = "dxbc_uniform_product_0";
            options.reserved_preprocessor_identifiers = &reserved;
            options.reserved_preprocessor_identifier_count = 1;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(&fixture.program, &source, stage, shared, NULL, &options));
            CHECK(strstr(source.buf,
                model == 4 ? "precise float dxbc_uniform_product_0_1 = "
                           : "static const float dxbc_uniform_product_0_1 = "));
            sb_free(&source);
            reserved = "cb2_pad_56";
            sb_init(&source);
            CHECK(hlsl_emit_with_options(&fixture.program, &source, stage, shared, NULL, &options));
            CHECK(!strstr(source.buf, "float dxbc_uniform_product_"));
            CHECK(strstr(source.buf, "coefficient : packoffset(c3)"));
            sb_free(&source);
        }
    }
    for (unsigned mutation = 0; mutation < 12; ++mutation) {
        const USILInstruction original = fixture.program.instructions[0];
        USILInstruction *code = &fixture.program.instructions[0];
        switch (mutation) {
            case 0:
                code->saturate = true;
                break;
            case 1:
                code->precise_mask = 1;
                break;
            case 2:
                code->operands[1].has_abs = true;
                break;
            case 3:
                code->operands[1].has_neg = true;
                break;
            case 4:
                code->operands[2].min_precision = 1;
                break;
            case 5:
                code->operands[1].index_representations[1] = 2;
                break;
            case 6:
                code->operands[2].immediate_words[0] ^= 1;
                break;
            case 7:
                metadata.variables[0].layout[2] = 1;
                break;
            case 8:
                metadata.variables[0].layout[3] = 2;
                break;
            case 9:
                fixture.program.has_parsed_signature_authority = false;
                break;
            case 10:
                fixture.program.has_stage_contract = false;
                break;
            case 11:
                code->operands[0].destination_mask = 48;
                break;
        }
        StringBuilder source;
        sb_init(&source);
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        const bool emitted = hlsl_emit_with_options(
            &fixture.program, &source, &metadata.parameters, NULL, NULL, &options);
        CHECK(!emitted || !strstr(source.buf, "float dxbc_uniform_product_"));
        sb_free(&source);
        fixture.program.instructions[0] = original;
        fixture.program.has_parsed_signature_authority = true;
        fixture.program.has_stage_contract = true;
        metadata_init(&metadata);
    }
    StringBuilder source;
    sb_init(&source);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
    CHECK(!strstr(source.buf, "float dxbc_uniform_product_"));
    sb_free(&source);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

static bool check_storage_and_lanes(void) {
    for (unsigned rotation = 0; rotation < 4; ++rotation) {
        for (unsigned integer = 0; integer < 3; ++integer) {
            char path[1024];
            const int length = snprintf(path,
                sizeof(path),
                "%s/compiler_uniform_product_sm4.dxbc.b64",
                DXBC_UNIFORM_FIXTURE_DIRECTORY);
            CHECK(length > 0 && (size_t)length < sizeof(path));
            HLSLAnalysisFixture fixture = {0};
            CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
            USILProgram *program = &fixture.program;
            USILInstruction *output = &program->instructions[program->instruction_count - 2];
            CHECK(output->opcode == USIL_OP_MOV);
            USILInstruction live_use = *output;
            live_use.opcode = integer == 1 ? USIL_OP_NOT : integer == 2 ? USIL_OP_AND : USIL_OP_MOV;
            live_use.operand_count = integer == 2 ? 3 : 2;
            live_use.operands[1] = program->instructions[2].operands[1];
            live_use.operands[2] = live_use.operands[1];
            program->instructions[4] = program->instructions[3];
            program->instructions[3] = program->instructions[2];
            program->instructions[2] = live_use;
            for (int index = 0; index < program->instruction_count; ++index) {
                USILInstruction *code = &program->instructions[index];
                for (int operand_index = 0; operand_index < code->operand_count; ++operand_index) {
                    DXBCOperand *operand = &code->operands[operand_index];
                    if (operand->type != OPERAND_TYPE_TEMP) {
                        continue;
                    }
                    const int mask = operand->destination_mask;
                    operand->destination_mask = 0;
                    for (unsigned lane = 0; lane < 4; ++lane) {
                        if (mask & (16 << lane)) {
                            operand->destination_mask |= 16 << ((lane + rotation) % 4);
                        }
                        operand->swizzle[lane] = (operand->swizzle[lane] + rotation) % 4;
                    }
                }
            }
            Metadata metadata = {0};
            metadata_init(&metadata);
            HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
            StringBuilder source;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(
                program, &source, &metadata.parameters, NULL, NULL, &options));
            CHECK(strstr(source.buf, "precise float dxbc_uniform_product_0 = "));
            char expected[128];
            const int count = snprintf(expected,
                sizeof(expected),
                "r0.%c = %sdxbc_uniform_product_0%s;",
                "xyzw"[rotation],
                integer ? "asuint(" : "",
                integer ? ")" : "");
            CHECK(count > 0 && (size_t)count < sizeof(expected));
            if (!strstr(source.buf, expected)) {
                fprintf(stderr, "%s\n", source.buf);
                CHECK(false);
            }
            CHECK(strstr(source.buf, "o0.w = "));
            sb_free(&source);
            test_hlsl_analysis_fixture_dispose(&fixture);
        }
    }
    return true;
}

static bool check_layout_guards(void) {
    HLSLEmitterContext *ctx = calloc(1, sizeof(*ctx));
    CHECK(ctx);
    StringBuilder source;
    sb_init(&source);
    USILProgram program = {0};
    ctx->program = &program;
    ctx->sb = &source;
    TempVariable fields[2] = {{.name = "coefficient",
                                  .byte_offset = 48,
                                  .byte_size = 4,
                                  .rows = 1,
                                  .dim = 1,
                                  .type = 0,
                                  .authority = 1},
        {.name = "selection",
            .byte_offset = 60,
            .byte_size = 4,
            .rows = 1,
            .dim = 1,
            .type = 1,
            .authority = 2}};
    HLSLCBufferLayout layout = {.reg = 2,
        .row_count = 6,
        .reflection_size_bytes = 96,
        .has_serialized_authority = true,
        .has_reflection_size_authority = true,
        .variable_count = 2,
        .variables = fields};
    CHECK(hlsl_cbuffer_natural_packing_supported(ctx, &layout, false));
    CHECK(!hlsl_cbuffer_natural_packing_supported(ctx, &layout, true));
    CHECK(hlsl_cbuffer_field_at_byte(&layout, 48) == &fields[0]);
    CHECK(!hlsl_cbuffer_field_at_byte(&layout, 52));
    for (unsigned mutation = 0; mutation < 9; ++mutation) {
        HLSLCBufferLayout candidate = layout;
        TempVariable original = fields[1];
        switch (mutation) {
            case 0:
                candidate.has_serialized_authority = false;
                break;
            case 1:
                candidate.has_reflection_size_authority = false;
                break;
            case 2:
                candidate.raw_storage = true;
                break;
            case 3:
                candidate.row_struct_storage = true;
                break;
            case 4:
                fields[1].is_matrix = true;
                break;
            case 5:
                fields[1].matrix_array_size = 2;
                break;
            case 6:
                fields[1].byte_offset = 48;
                break;
            case 7:
                fields[1].byte_offset = 96;
                break;
            case 8:
                fields[1].authority = 0;
                break;
        }
        CHECK(!hlsl_cbuffer_natural_packing_supported(ctx, &candidate, false));
        fields[1] = original;
    }
    USILInstruction comparison = {.opcode = USIL_OP_IEQ, .operand_count = 3};
    comparison.operands[0].destination_mask = 16;
    comparison.operands[1] = (DXBCOperand){.type = OPERAND_TYPE_CONSTANT_BUFFER,
        .register_index = 2,
        .register_index_dim = 2,
        .index_has_immediate = {true, true},
        .index_values = {2, 3},
        .swizzle_mode = 2,
        .swizzle = {3, 3, 3, 3}};
    comparison.operands[2] = (DXBCOperand){
        .type = OPERAND_TYPE_IMMEDIATE32, .imm_value_count = 1, .immediate_word_count = 1};
    program.instructions = &comparison;
    program.instruction_count = 1;
    CHECK(hlsl_cbuffer_natural_packing_supported(ctx, &layout, true));
    const DXBCOperand buffer_operand = comparison.operands[1];
    comparison.operands[1] = comparison.operands[2];
    comparison.operands[2] = buffer_operand;
    CHECK(!hlsl_cbuffer_natural_packing_supported(ctx, &layout, false));
    CHECK(!hlsl_cbuffer_natural_packing_supported(ctx, &layout, true));
    sb_free(&source);
    free(ctx);
    return true;
}

int main(void) {
    return check_emission(4) && check_emission(5) && check_storage_and_lanes() &&
                   check_layout_guards()
               ? 0
               : 1;
}
