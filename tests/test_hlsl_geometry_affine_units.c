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
    CHECK(strstr(source.buf, "float4 dxbc_affine_project(float3 p)"));
    CHECK(strstr(source.buf, "get_cb2(1) * p.y"));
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
                fixture.program.inputs[0].mask &= (uint8_t)~1u;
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

int main(void) {
    return verify_positive("blend") && verify_positive("tagged") && verify_positive("indexed") &&
                   verify_positive("integer") && verify_integer_copy_provenance() &&
                   verify_mutations() && verify_negative("interrupted_pair") &&
                   verify_negative("unpaired_tail") && verify_negative("live_escape")
               ? 0
               : 1;
}
