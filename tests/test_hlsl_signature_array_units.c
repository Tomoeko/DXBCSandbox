// SPDX-License-Identifier: GPL-3.0-only
#include "translation/hlsl_emitter_internal.h"
#include "test_hlsl_analysis_fixture.h"
#include <stdio.h>
#include <string.h>

#define CHECK(condition)                                                                            \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #condition);          \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static void init_fields(DXBCSignatureElement fields[5]) {
    memset(fields, 0, 5 * sizeof(*fields));
    snprintf(fields[0].semantic_name, sizeof(fields[0].semantic_name), "SV_POSITION");
    fields[0].component_type = 3;
    fields[0].mask = 15;
    fields[0].system_value = 1;
    for (int field = 1; field < 5; ++field) {
        snprintf(fields[field].semantic_name, sizeof(fields[field].semantic_name), "TEXCOORD");
        fields[field].semantic_index = (uint32_t)(field - 1);
        fields[field].register_id = (uint32_t)field;
        fields[field].component_type = 3;
        fields[field].mask = 3;
    }
}

static int verify_vertex_arrays(void) {
    for (int mutation = 0; mutation < 10; ++mutation) {
        DXBCSignatureElement fields[5];
        init_fields(fields);
        USILProgram program = {0};
        program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
        program.shader_model_major = 5;
        program.has_stage_contract = true;
        program.has_parsed_signature_authority = true;
        program.outputs = fields;
        program.output_count = 5;
        program.output_alloc = 5;
        snprintf(program.shader_type_model, sizeof(program.shader_type_model), "vs_5_0");
        HLSLEmitterContext context = {0};
        StringBuilder source;
        sb_init(&source);
        context.program = &program;
        context.sb = &source;
        context.is_vertex = true;
        if (mutation == 1) {
            program.has_stage_contract = false;
        }
        if (mutation == 2) {
            program.has_parsed_signature_authority = false;
        }
        if (mutation == 3) {
            fields[2].register_id = 1;
        }
        if (mutation == 4) {
            fields[2].semantic_index = 7;
        }
        if (mutation == 5) {
            fields[2].mask = 12;
        }
        if (mutation == 6) {
            fields[2].min_precision = 1;
        }
        if (mutation == 7) {
            context.emit_mode = HLSL_EMIT_MODE_READABLE;
        }
        if (mutation == 8) {
            program.program_type = DXBC_PROGRAM_TYPE_GEOMETRY;
        }
        if (mutation == 9) {
            snprintf(fields[2].semantic_name, sizeof(fields[2].semantic_name), "texcoord");
        }
        emit_io_structs(&context, "Input", "Output");
        CHECK(sb_ok(&source));
        CHECK((strstr(source.buf, "float2 o1[4] : TEXCOORD0;") != NULL) == (mutation == 0));
        if (mutation == 0) {
            CHECK(!strstr(source.buf, "float2 o2 :"));
            for (int field = 1; field < 5; ++field) {
                char actual[64];
                char expected[64];
                snprintf(expected, sizeof(expected), "o1[%d]", field - 1);
                CHECK(hlsl_output_field_name(
                    &context, &fields[field], field, actual, sizeof(actual)));
                CHECK(strcmp(actual, expected) == 0);
            }
            emit_return_block(&context);
            CHECK(sb_ok(&source));
            CHECK(strstr(source.buf, "output.o1[3] = o4.xy;"));
        }
        sb_free(&source);
    }
    return 0;
}

static int verify_pixel_arrays(void) {
    DXBCSignatureElement fields[5];
    init_fields(fields);
    DXBCSignatureElement output = {0};
    snprintf(output.semantic_name, sizeof(output.semantic_name), "SV_Target");
    output.component_type = 3;
    output.mask = 15;
    USILProgram program = {0};
    program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program.shader_model_major = 5;
    program.has_stage_contract = true;
    program.has_parsed_signature_authority = true;
    program.inputs = fields;
    program.input_count = 5;
    program.input_alloc = 5;
    program.outputs = &output;
    program.output_count = 1;
    program.output_alloc = 1;
    snprintf(program.shader_type_model, sizeof(program.shader_type_model), "ps_5_0");
    HLSLEmitterContext context = {0};
    StringBuilder source;
    sb_init(&source);
    context.program = &program;
    context.sb = &source;
    emit_io_structs(&context, "Input", "Output");
    bool used[HLSL_SM5_IO_REGISTER_COUNT] = {true, true, true, true, true};
    emit_entry_point_declarations(&context, "main", "Input", "Output", used, used);
    CHECK(sb_ok(&source));
    CHECK(strstr(source.buf, "float2 v1[4] : TEXCOORD0;"));
    CHECK(strstr(source.buf, "v4.xy = input.v1[3];"));
    sb_free(&source);
    return 0;
}

static int verify_mixed_input(const char *kind, bool integer_first, unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_mixed_input_%s_%s_sm%u.dxbc.b64",
        DXBC_MIXED_INPUT_FIXTURE_DIRECTORY,
        kind,
        integer_first ? "first" : "last",
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    const USILProgram *program = &fixture.program;
    CHECK(program->input_count == 2 && program->shader_model_major == model);
    CHECK(program->inputs[0].register_id == program->inputs[1].register_id);
    const unsigned integer = integer_first ? 0 : 1;
    CHECK(program->inputs[integer].component_type == (!strcmp(kind, "uint") ? 1u : 2u));
    CHECK(program->inputs[1 - integer].component_type == 3);
    CHECK(!(program->inputs[0].mask & program->inputs[1].mask));
    CHECK((program->inputs[0].mask | program->inputs[1].mask) == 15);
    StringBuilder source;
    sb_init(&source);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    HLSLEmitDiagnostic diagnostic;
    CHECK(hlsl_emit_with_options_diagnostic(
        program, &source, NULL, NULL, NULL, &options, &diagnostic));
    CHECK(strstr(source.buf, "float4 v0 = (float4)0;"));
    CHECK(strstr(source.buf,
        integer_first ? "v0.x = asfloat(input.v0);" : "v0.w = asfloat(input.v_TEXCOORD2);"));
    CHECK(strstr(source.buf, integer_first ? "v0.yzw = input.v_TEXCOORD3;" : "v0.xyz = input.v0;"));
    sb_free(&source);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return 0;
}

static int verify_integer_input_words(const char *kind, unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_integer_input_%s_sm%u.dxbc.b64",
        DXBC_MIXED_INPUT_FIXTURE_DIRECTORY,
        kind,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    USILProgram *program = &fixture.program;
    CHECK(program->input_count == 1 && program->shader_model_major == model);
    const uint32_t type = !strcmp(kind, "uint") ? 1u : 2u;
    CHECK(program->inputs[0].component_type == type && program->inputs[0].mask == 15);
    CHECK(hlsl_input_register_carrier_type(program, 0) == type);
    CHECK(hlsl_input_register_carrier_type(program, 1) == 0);
    CHECK(hlsl_input_register_carrier_type(NULL, 0) == 0);
    StringBuilder source;
    sb_init(&source);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
    CHECK(strstr(source.buf, type == 1 ? "uint4 v0 = (uint4)0;" : "int4 v0 = (int4)0;"));
    CHECK(strstr(source.buf, "v0.xyzw = input.v0;"));
    CHECK(strstr(source.buf, "o0 = asfloat(v0);"));
    program->inputs[0].component_type = 0;
    CHECK(hlsl_input_register_carrier_type(program, 0) == 0);
    sb_free(&source);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return 0;
}

static int verify_integer_output_words(const char *kind, bool select, unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_integer_output_%s_%s_sm%u.dxbc.b64",
        DXBC_MIXED_INPUT_FIXTURE_DIRECTORY,
        kind,
        select ? "select" : "copy",
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    const USILProgram *program = &fixture.program;
    CHECK(program->output_count == 2 && program->shader_model_major == model);
    const uint32_t type = !strcmp(kind, "uint") ? 1u : 2u;
    CHECK(hlsl_input_register_carrier_type(program, 1) == type);
    CHECK(hlsl_output_register_component_type(program, 1) == type);
    for (int mode = 0; mode < 2; ++mode) {
        StringBuilder source;
        sb_init(&source);
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        CHECK(mode ? hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options)
                   : hlsl_emit(program, &source, NULL, NULL, NULL));
        CHECK(strstr(source.buf, type == 1 ? "uint4 o1 = (uint4)0;" : "int4 o1 = (int4)0;"));
        CHECK(!strstr(source.buf, "asfloat(v1)"));
        CHECK(select ? strstr(source.buf, "? v1 :") : strstr(source.buf, "o1 = v1;"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return 0;
}

int main(void) {
    CHECK(verify_vertex_arrays() == 0);
    CHECK(verify_pixel_arrays() == 0);
    for (unsigned model = 4; model <= 5; ++model) {
        CHECK(verify_integer_input_words("uint", model) == 0);
        CHECK(verify_integer_input_words("int", model) == 0);
        for (int select = 0; select < 2; ++select) {
            CHECK(verify_integer_output_words("uint", select != 0, model) == 0);
            CHECK(verify_integer_output_words("int", select != 0, model) == 0);
        }
        for (int integer_first = 0; integer_first < 2; ++integer_first) {
            CHECK(verify_mixed_input("uint", integer_first != 0, model) == 0);
            CHECK(verify_mixed_input("int", integer_first != 0, model) == 0);
        }
    }
    return 0;
}
