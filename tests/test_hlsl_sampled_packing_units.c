// SPDX-License-Identifier: GPL-3.0-only
#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_emitter.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            return false; \
        } \
    } while (0)

static bool check_packing(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_sampled_packing_sm%u.dxbc.b64",
        DXBC_PACKING_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    SerializedVariable variables[] = {{.name = "tint", .layout = {16, 0, 0, 4, 0, 0}},
        {.name = "selection", .layout = {60, 0, 1, 1, 0, 0}}};
    SerializedConstantBuffer buffer = {
        .name = "ControlledInputs", .size = 96, .var_count = 2, .variables = variables};
    SerializedResourceParam binding = {
        .name = buffer.name, .bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER, .bind_index = 2};
    SerializedProgramParameters parameters = {
        .cb_count = 1, .constant_buffers = &buffer, .res_count = 1, .resources = &binding};
    USILInstruction *comparison = NULL;
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        if (fixture.program.instructions[index].opcode == USIL_OP_IEQ) {
            CHECK(!comparison);
            comparison = &fixture.program.instructions[index];
        }
    }
    CHECK(comparison && comparison->operands[1].type == OPERAND_TYPE_CONSTANT_BUFFER);
    for (unsigned readable = 0; readable < 2; ++readable) {
        for (unsigned common = 0; common < 2; ++common) {
            HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
            options.mode = readable ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
            const SerializedProgramParameters *stage_parameters = common ? NULL : &parameters;
            const SerializedProgramParameters *common_parameters = common ? &parameters : NULL;
            StringBuilder source;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(
                &fixture.program, &source, stage_parameters, common_parameters, NULL, &options));
            CHECK(!strstr(source.buf, "packoffset"));
            CHECK(strstr(source.buf, "float4 tint;") && strstr(source.buf, "int selection;"));
            CHECK(strstr(source.buf, "float4 cb2_0;") && strstr(source.buf, "float4 cb2_2;") &&
                  strstr(source.buf, "float3 cb2_pad_48;") && strstr(source.buf, "float4 cb2_4;") &&
                  strstr(source.buf, "float4 cb2_5;"));
            sb_free(&source);

            const DXBCOperand first = comparison->operands[1];
            comparison->operands[1] = comparison->operands[2];
            comparison->operands[2] = first;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(
                &fixture.program, &source, stage_parameters, common_parameters, NULL, &options));
            CHECK(strstr(source.buf, "int selection : packoffset(c3.w)"));
            sb_free(&source);
            comparison->operands[2] = comparison->operands[1];
            comparison->operands[1] = first;

            const char *reserved[] = {"cb2_pad_48", "cb2_5"};
            for (unsigned collision = 0; collision < 2; ++collision) {
                options.reserved_preprocessor_identifiers = &reserved[collision];
                options.reserved_preprocessor_identifier_count = 1;
                sb_init(&source);
                CHECK(hlsl_emit_with_options(&fixture.program,
                    &source,
                    stage_parameters,
                    common_parameters,
                    NULL,
                    &options));
                CHECK(strstr(source.buf, "int selection : packoffset(c3.w)"));
                sb_free(&source);
            }
            options.reserved_preprocessor_identifiers = NULL;
            options.reserved_preprocessor_identifier_count = 0;

            variables[1].layout[2] = 0;
            sb_init(&source);
            CHECK(hlsl_emit_with_options(
                &fixture.program, &source, stage_parameters, common_parameters, NULL, &options));
            CHECK(strstr(source.buf, "float selection : packoffset(c3.w)"));
            sb_free(&source);
            variables[1].layout[2] = 1;
        }
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return true;
}

int main(void) {
    return check_packing(4) && check_packing(5) ? 0 : 1;
}
