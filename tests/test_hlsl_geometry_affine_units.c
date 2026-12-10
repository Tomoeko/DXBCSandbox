// SPDX-License-Identifier: GPL-3.0-only

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_emitter.h"
#include "translation/hlsl_source_quality.h"
#include "test_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

#ifndef DXBC_AFFINE_FIXTURE_DIRECTORY
#define DXBC_AFFINE_FIXTURE_DIRECTORY "tests/fixtures"
#endif

typedef struct {
    DXBCDocument document;
    DXBCContainer semantic;
    DXBCStageContract contract;
    USILProgram program;
} Fixture;

static bool fixture_load(Fixture *fixture, const char *name) {
    *fixture = (Fixture){0};
    dxbc_document_init(&fixture->document);
    dxbc_stage_contract_init(&fixture->contract);
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_geometry_affine_%s.dxbc.b64",
        DXBC_AFFINE_FIXTURE_DIRECTORY,
        name);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    uint8_t *bytes = NULL;
    size_t size = 0;
    CHECK(test_fixture_decode_base64(path, &bytes, &size));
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

static void fixture_dispose(Fixture *fixture) {
    usil_free(&fixture->program);
    dxbc_stage_contract_free(&fixture->contract);
    dxbc_free(&fixture->semantic);
    dxbc_document_free(&fixture->document);
}

static bool rejected(USILProgram *program, const HLSLEmitOptions *options) {
    StringBuilder output;
    sb_init(&output);
    sb_append(&output, "preserved output\n");
    HLSLEmitDiagnostic diagnostic;
    CHECK(!hlsl_emit_with_options_diagnostic(
        program, &output, NULL, NULL, NULL, options, &diagnostic));
    CHECK(diagnostic.status != HLSL_EMIT_STATUS_OK);
    CHECK(output.len == strlen("preserved output\n") && !strcmp(output.buf, "preserved output\n"));
    sb_free(&output);
    return true;
}

static bool verify_positive(const char *name) {
    Fixture fixture;
    CHECK(fixture_load(&fixture, name));
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    sb_init(&source);
    HLSLEmitDiagnostic diagnostic;
    const bool emitted = hlsl_emit_with_options_diagnostic(
        &fixture.program, &source, NULL, NULL, NULL, &options, &diagnostic);
    if (!emitted) {
        fprintf(stderr,
            "%s: %s / %s at %d\n",
            name,
            hlsl_emit_phase_name(diagnostic.phase),
            hlsl_emit_reason_name(diagnostic.reason),
            diagnostic.instruction_index);
    }
    CHECK(emitted);
    CHECK(strstr(source.buf, "float3 dxbc_affine_mix("));
    const bool indexed_projection =
        !strcmp(name, "stereo") || !strcmp(name, "uniform") || !strcmp(name, "packing");
    CHECK(strstr(source.buf,
        indexed_projection ? "float4 dxbc_affine_project(float3 p, uint matrix_index)"
                           : "float4 dxbc_affine_project(float3 p)"));
    CHECK(strstr(source.buf,
        indexed_projection ? "cb2_affine_matrices[matrix_index][1] * p.y" : "get_cb2(1) * p.y"));
    if (indexed_projection) {
        CHECK(strstr(source.buf, "row_major float4x4 cb2_affine_matrices[3] : packoffset(c7)"));
        CHECK(!strstr(source.buf, "get_cb2("));
    }
    CHECK(strstr(source.buf, "dxbc_affine_offsets[3]"));
    CHECK(strstr(source.buf, "dxbc_affine_append_pair(dxbc_stream, output, input"));
    if (!strcmp(name, "indexed")) {
        CHECK(strstr(source.buf, "input[asint("));
    }
    const char *preserved = source.buf;
    StringBuilder repeated;
    sb_init(&repeated);
    CHECK(hlsl_emit_with_options(&fixture.program, &repeated, NULL, NULL, NULL, &options));
    CHECK(source.len == repeated.len && !strcmp(preserved, repeated.buf));
    sb_free(&repeated);

    HLSLSourceQualityResult quality;
    options.source_quality = &quality;
    sb_init(&repeated);
    CHECK(hlsl_emit_with_options(&fixture.program, &repeated, NULL, NULL, NULL, &options));
    CHECK(quality.emission_status == HLSL_EMIT_STATUS_OK &&
          quality.classification != HLSL_SOURCE_QUALITY_CLEAN);
    CHECK(quality.counts.incomplete_units > 0);
    CHECK(source.len == repeated.len && !strcmp(preserved, repeated.buf));
    sb_free(&repeated);
    options.source_quality = NULL;
    options.mode = HLSL_EMIT_MODE_READABLE;
    sb_init(&repeated);
    CHECK(hlsl_emit_with_options(&fixture.program, &repeated, NULL, NULL, NULL, &options));
    CHECK(strstr(repeated.buf, "dxbc_affine_append_pair("));
    sb_free(&repeated);
    options.mode = HLSL_EMIT_MODE_HIGH_LEVEL_CANDIDATE;
    CHECK(rejected(&fixture.program, &options));
    sb_free(&source);
    fixture_dispose(&fixture);
    return true;
}

static bool verify_mutations(void) {
    Fixture fixture;
    CHECK(fixture_load(&fixture, "indexed"));
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    int multiply = -1;
    int relative = -1;
    int relative_operand = -1;
    for (int index = 0; index < fixture.program.instruction_count; ++index) {
        const USILInstruction *instruction = &fixture.program.instructions[index];
        if (instruction->opcode == USIL_OP_MUL) {
            multiply = index;
        }
        for (int operand = 0; operand < instruction->operand_count; ++operand) {
            if (instruction->operands[operand].type == OPERAND_TYPE_INPUT &&
                instruction->operands[operand].rel_op0) {
                relative = index;
                relative_operand = operand;
            }
        }
    }
    CHECK(multiply >= 0 && relative >= 0);
    for (int mutation = 0; mutation < 12; ++mutation) {
        const DXBCSignatureElement input = fixture.program.inputs[0];
        const DXBCSignatureElement output = fixture.program.outputs[1];
        const USILInstruction original_multiply = fixture.program.instructions[multiply];
        DXBCOperand *root =
            fixture.program.instructions[relative].operands[relative_operand].rel_op0;
        const DXBCOperand original_root = *root;
        switch (mutation) {
            case 0:
                fixture.program.inputs[0].min_precision = 1;
                break;
            case 1:
                fixture.program.inputs[0].mask = (uint8_t)(fixture.program.inputs[0].mask & ~1u);
                break;
            case 2:
                fixture.program.inputs[0].component_type = 2;
                break;
            case 3:
                fixture.program.outputs[1].register_id = fixture.program.outputs[0].register_id;
                break;
            case 4:
                fixture.program.outputs[1].min_precision = 1;
                break;
            case 5:
                fixture.program.outputs[1].component_type = 2;
                break;
            case 6:
                fixture.program.instructions[multiply].precise_mask = 15;
                break;
            case 7:
                fixture.program.instructions[multiply].saturate = true;
                break;
            case 8:
                root->has_neg = true;
                break;
            case 9:
                root->has_abs = true;
                break;
            case 10:
                root->swizzle_mode = 1;
                break;
            case 11:
                root->register_index = fixture.program.temp_count;
                break;
        }
        CHECK(rejected(&fixture.program, &options));
        fixture.program.inputs[0] = input;
        fixture.program.outputs[1] = output;
        fixture.program.instructions[multiply] = original_multiply;
        *root = original_root;
    }
    const char *reserved[] = {"dxbc_affine_offsets"};
    options.reserved_preprocessor_identifiers = reserved;
    options.reserved_preprocessor_identifier_count = 1;
    CHECK(rejected(&fixture.program, &options));
    fixture_dispose(&fixture);
    return true;
}

static bool verify_negative(const char *name) {
    Fixture fixture;
    CHECK(fixture_load(&fixture, name));
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    CHECK(rejected(&fixture.program, &options));
    fixture_dispose(&fixture);
    return true;
}

static bool verify_integer_copy_provenance(void) {
    Fixture fixture;
    CHECK(fixture_load(&fixture, "integer"));
    USILProgram *program = &fixture.program;
    int integer_field = -1;
    for (int field = 0; field < program->output_count; ++field) {
        if (program->outputs[field].component_type == 1 &&
            program->outputs[field].system_value == 0) {
            CHECK(integer_field < 0);
            integer_field = field;
        }
    }
    CHECK(integer_field >= 0);
    const DXBCSignatureElement *output = &program->outputs[integer_field];
    CHECK(output->mask == 1);
    const int temporary = program->temp_count++;
    int first_copy = -1;
    for (int index = 0; index + 1 < program->instruction_count; ++index) {
        USILInstruction *copy = &program->instructions[index];
        if (copy->opcode != USIL_OP_MOV || copy->operands[0].type != OPERAND_TYPE_OUTPUT ||
            copy->operands[0].register_index != (int)output->register_id ||
            copy->operands[0].destination_mask != 0x10) {
            continue;
        }
        USILInstruction *paired = &program->instructions[index + 1];
        CHECK(paired->opcode == USIL_OP_MOV && paired->operands[0].type == OPERAND_TYPE_OUTPUT &&
              paired->operands[0].register_index == (int)output->register_id &&
              paired->operands[0].destination_mask == 0x20);
        copy->operands[0].type = OPERAND_TYPE_TEMP;
        copy->operands[0].register_index = temporary;
        copy->operands[0].index_values[0] = (uint32_t)temporary;
        paired->operands[0].destination_mask = 0x30;
        paired->operands[1] = copy->operands[0];
        paired->operands[1].destination_mask = 0;
        paired->operands[1].swizzle_mode = 2;
        memset(paired->operands[1].swizzle, 0, sizeof(paired->operands[1].swizzle));
        if (first_copy < 0 && index > program->instruction_count / 2) {
            first_copy = index;
        }
    }
    CHECK(first_copy >= 0);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    sb_init(&source);
    CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
    sb_free(&source);

    USILInstruction *copy = &program->instructions[first_copy];
    const USILInstruction original = *copy;
    /* Floating add-zero has the same dyadic polynomial, but cannot establish
     * integer bit identity for arbitrary input payloads. */
    copy->opcode = USIL_OP_ADD;
    copy->operand_count = 3;
    copy->operands[2] = (DXBCOperand){
        .type = OPERAND_TYPE_IMMEDIATE32, .imm_value_count = 1, .immediate_word_count = 1};
    CHECK(rejected(program, &options));
    *copy = original;
    copy->operands[1].index_values[0] = 1;
    copy->operands[1].register_index = 1;
    CHECK(rejected(program, &options));
    *copy = original;
    program->outputs[integer_field].component_type = 2;
    CHECK(rejected(program, &options));
    program->outputs[integer_field].component_type = 1;
    fixture_dispose(&fixture);
    return true;
}

static bool verify_stereo_boundaries(void) {
    for (unsigned mutation = 0; mutation < 12; ++mutation) {
        Fixture fixture;
        CHECK(fixture_load(&fixture, "stereo"));
        USILProgram *program = &fixture.program;
        DXBCOperand *matrix = NULL;
        USILInstruction *shift = NULL;
        for (int index = 0; index < program->instruction_count; ++index) {
            USILInstruction *instruction = &program->instructions[index];
            if (!shift && instruction->opcode == USIL_OP_ISHL) {
                shift = instruction;
            }
            for (int operand = 0; operand < instruction->operand_count; ++operand) {
                DXBCOperand *source = &instruction->operands[operand];
                if (!matrix && source->type == OPERAND_TYPE_CONSTANT_BUFFER &&
                    source->register_index == 2 && source->rel_op1) {
                    matrix = source;
                }
            }
        }
        CHECK(matrix && shift);
        const DXBCOperand original_matrix = *matrix;
        const DXBCOperand original_relative = *matrix->rel_op1;
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        const char *reserved[] = {mutation == 9 ? "matrix_index" : "cb2_affine_matrices"};
        switch (mutation) {
            case 0:
                shift->operands[2].imm_values[0] = 3;
                shift->operands[2].immediate_words[0] = 3;
                break;
            case 1:
                shift->operands[1].index_values[0] = 1;
                shift->operands[1].register_index = 1;
                break;
            case 2:
                shift->operands[1].has_neg = true;
                break;
            case 3:
                matrix->rel_op1->swizzle_mode = 1;
                break;
            case 4:
                matrix->rel_op1->register_index = program->temp_count;
                matrix->rel_op1->index_values[0] = (uint32_t)program->temp_count;
                break;
            case 5:
                matrix->index_values[1] += 4;
                matrix->rel_offset0 += 4;
                break;
            case 6:
                matrix->rel_op1 = NULL;
                matrix->index_representations[1] = 0;
                break;
            case 7:
                for (int buffer = 0; buffer < program->cbuffer_count; ++buffer) {
                    if (program->cbuffers[buffer].reg_idx == 2) {
                        ++program->cbuffers[buffer].size;
                    }
                }
                break;
            case 8:
            case 9:
                options.reserved_preprocessor_identifiers = reserved;
                options.reserved_preprocessor_identifier_count = 1;
                break;
            case 10:
                for (int index = 0; index < program->instruction_count; ++index) {
                    USILInstruction *instruction = &program->instructions[index];
                    for (int operand = 0; operand < instruction->operand_count; ++operand) {
                        DXBCOperand *source = &instruction->operands[operand];
                        if (source->type == OPERAND_TYPE_CONSTANT_BUFFER &&
                            source->register_index == 2 &&
                            (source->index_values[1] == 8 || source->index_values[1] == 9)) {
                            source->index_values[1] = 17 - source->index_values[1];
                            source->rel_offset0 = (int)source->index_values[1];
                        }
                    }
                }
                break;
            case 11:
                shift->operands[1].swizzle[0] = 0;
                break;
        }
        CHECK(rejected(program, &options));
        options.mode = HLSL_EMIT_MODE_READABLE;
        CHECK(rejected(program, &options));
        *matrix = original_matrix;
        *matrix->rel_op1 = original_relative;
        fixture_dispose(&fixture);
    }
    return true;
}

static bool verify_named_projection(const char *fixture_name) {
    Fixture fixture;
    CHECK(fixture_load(&fixture, fixture_name));
    SerializedVariable matrix = {.name = "projectionMatrices", .layout = {112, 3, 0, 4, 1, 0}};
    SerializedConstantBuffer buffer = {
        .name = "ProjectionInputs", .size = 304, .var_count = 1, .variables = &matrix};
    SerializedResourceParam binding = {.name = "ProjectionInputs",
        .bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER,
        .bind_index = 2};
    SerializedProgramParameters parameters = {
        .cb_count = 1, .constant_buffers = &buffer, .res_count = 1, .resources = &binding};
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    for (unsigned mode = 0; mode < 2; ++mode) {
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        CHECK(hlsl_emit_with_options(&fixture.program, &source, &parameters, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float4x4 projectionMatrices[3] : packoffset(c7)"));
        CHECK(strstr(source.buf, "transpose(projectionMatrices[matrix_index])[1] * p.y"));
        CHECK(!strstr(source.buf, "get_cb2(") && !strstr(source.buf, "cb2_affine_matrices"));
        CHECK(quality.classification != HLSL_SOURCE_QUALITY_CLEAN);
        sb_free(&source);
        for (unsigned mutation = 0; mutation < 5; ++mutation) {
            const SerializedVariable original = matrix;
            const uint32_t original_size = buffer.size;
            switch (mutation) {
                case 0:
                    matrix.layout[1] = 2;
                    break;
                case 1:
                    matrix.layout[0] += 16;
                    break;
                case 2:
                    matrix.layout[3] = 3;
                    break;
                case 3:
                    matrix.layout[2] = 1;
                    break;
                case 4:
                    buffer.size -= 16;
                    break;
            }
            sb_init(&source);
            sb_append(&source, "preserved output\n");
            CHECK(!hlsl_emit_with_options(
                &fixture.program, &source, &parameters, NULL, NULL, &options));
            CHECK(!strcmp(source.buf, "preserved output\n"));
            sb_free(&source);
            matrix = original;
            buffer.size = original_size;
        }
        options.source_quality = NULL;
    }
    fixture_dispose(&fixture);
    return true;
}

static bool verify_uniform_boundaries(void) {
    for (unsigned mutation = 0; mutation < 7; ++mutation) {
        Fixture fixture;
        CHECK(fixture_load(&fixture, "uniform"));
        USILInstruction *shift = NULL;
        for (int index = 0; index < fixture.program.instruction_count; ++index) {
            if (fixture.program.instructions[index].opcode == USIL_OP_ISHL) {
                shift = &fixture.program.instructions[index];
                break;
            }
        }
        CHECK(shift && shift->operands[1].type == OPERAND_TYPE_CONSTANT_BUFFER);
        DXBCOperand *source = &shift->operands[1];
        switch (mutation) {
            case 0:
                source->index_values[1] = 2;
                source->rel_offset0 = 2;
                break;
            case 1:
                source->register_index = 2;
                source->index_values[0] = 2;
                break;
            case 2:
                source->has_abs = true;
                break;
            case 3:
                source->has_neg = true;
                break;
            case 4:
                shift->operands[2].imm_values[0] = 1;
                shift->operands[2].immediate_words[0] = 1;
                break;
            case 5:
                source->min_precision = 1;
                break;
            case 6:
                source->index_has_immediate[1] = false;
                break;
        }
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        CHECK(rejected(&fixture.program, &options));
        options.mode = HLSL_EMIT_MODE_READABLE;
        CHECK(rejected(&fixture.program, &options));
        fixture_dispose(&fixture);
    }
    return true;
}

static bool verify_natural_control_packing(const char *name) {
    Fixture fixture;
    CHECK(fixture_load(&fixture, name));
    const bool sparse = !strcmp(name, "packing");
    SerializedVariable variables[3] = {
        {.name = "displacementScale", .layout = {sparse ? 32 : 0, 0, 0, 4, 0, 0}},
        {.name = "pattern", .layout = {sparse ? 60 : 16, 0, 1, 1, 0, 0}},
        {.name = "viewIndex", .layout = {sparse ? 64 : 20, 0, 1, 1, 0, 0}}};
    SerializedConstantBuffer buffer = {
        .name = "ControlInputs", .size = sparse ? 112 : 32, .var_count = 3, .variables = variables};
    SerializedResourceParam binding = {
        .name = buffer.name, .bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER, .bind_index = 5};
    SerializedProgramParameters parameters = {
        .cb_count = 1, .constant_buffers = &buffer, .res_count = 1, .resources = &binding};
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    for (unsigned mode = 0; mode < 2; ++mode) {
        options.mode = mode ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        HLSLSourceQualityResult quality;
        options.source_quality = &quality;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, &parameters, NULL, NULL, &options));
        CHECK(strstr(source.buf, "float4 displacementScale;"));
        CHECK(strstr(source.buf, "int pattern;") && strstr(source.buf, "int viewIndex;"));
        CHECK(!strstr(source.buf, "pattern : packoffset") &&
              quality.classification != HLSL_SOURCE_QUALITY_CLEAN);
        if (sparse) {
            CHECK(strstr(source.buf, "float4 cb5_0;") && strstr(source.buf, "float4 cb5_1;"));
            CHECK(strstr(source.buf, "float3 cb5_pad_48;") &&
                  strstr(source.buf, "float3 cb5_pad_68;"));
            CHECK(strstr(source.buf, "float4 cb5_5;") && strstr(source.buf, "float4 cb5_6;"));
        }
        sb_free(&source);
        options.source_quality = NULL;

        /* A literal-first target needs its existing explicit-packing route. */
        USILInstruction *comparison = &fixture.program.instructions[0];
        CHECK(comparison->opcode == USIL_OP_IEQ &&
              comparison->operands[1].type == OPERAND_TYPE_CONSTANT_BUFFER);
        const DXBCOperand original = comparison->operands[1];
        comparison->operands[1] = comparison->operands[2];
        comparison->operands[2] = original;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, &parameters, NULL, NULL, &options));
        CHECK(strstr(source.buf,
            sparse ? "int pattern : packoffset(c3.w)" : "int pattern : packoffset(c1)"));
        sb_free(&source);
        comparison->operands[2] = comparison->operands[1];
        comparison->operands[1] = original;

        if (sparse) {
            const char *reserved[] = {"cb5_pad_48", "cb5_6"};
            for (unsigned mutation = 0; mutation < 4; ++mutation) {
                if (mutation < 2) {
                    variables[0].name = mutation ? "cb5_pad_68" : "cb5_0";
                } else {
                    options.reserved_preprocessor_identifiers = &reserved[mutation - 2];
                    options.reserved_preprocessor_identifier_count = 1;
                }
                sb_init(&source);
                sb_append(&source, "preserved output\n");
                CHECK(hlsl_emit_with_options(
                    &fixture.program, &source, &parameters, NULL, NULL, &options));
                CHECK(!strncmp(source.buf, "preserved output\n", strlen("preserved output\n")));
                CHECK(strstr(source.buf, "int pattern : packoffset(c3.w)"));
                sb_free(&source);
                variables[0].name = "displacementScale";
                options.reserved_preprocessor_identifiers = NULL;
                options.reserved_preprocessor_identifier_count = 0;
            }
        }
    }
    fixture_dispose(&fixture);
    return true;
}

int main(void) {
    return verify_positive("blend") && verify_positive("tagged") && verify_positive("indexed") &&
                   verify_positive("integer") && verify_positive("stereo") &&
                   verify_positive("uniform") && verify_positive("packing") &&
                   verify_natural_control_packing("uniform") &&
                   verify_natural_control_packing("packing") && verify_uniform_boundaries() &&
                   verify_integer_copy_provenance() && verify_stereo_boundaries() &&
                   verify_named_projection("stereo") && verify_named_projection("uniform") &&
                   verify_negative("stereo_offset_escape") && verify_negative("relative_escape") &&
                   verify_mutations() && verify_negative("interrupted_pair") &&
                   verify_negative("unpaired_tail") && verify_negative("live_escape")
               ? 0
               : 1;
}
