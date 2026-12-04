// SPDX-License-Identifier: GPL-3.0-only
#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "test_fixture.h"
#include "translation/usil.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #condition);          \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static int check_forwarded_signature_boundaries(USILProgram *program) {
    CHECK(program->has_parsed_signature_authority && program->input_count == 6 &&
          program->output_count == 6 && program->signature_declaration_count == 12);
    CHECK(usil_signature_authority_is_valid(program));
    for (unsigned mutation = 0; mutation < 24; ++mutation) {
        const DXBCSignatureElement layer = program->inputs[2];
        const DXBCSignatureElement viewport = program->inputs[3];
        const DXBCSignatureElement clip = program->inputs[4];
        const DXBCSignatureElement cull = program->inputs[5];
        const USILSignatureDeclaration position_declaration = program->signature_declarations[0];
        const USILSignatureDeclaration layer_declaration = program->signature_declarations[2];
        const USILSignatureDeclaration output_layer_declaration =
            program->signature_declarations[8];
        switch (mutation) {
            case 0:
                program->program_type = DXBC_PROGRAM_TYPE_VERTEX;
                break;
            case 1:
                program->has_stage_contract = false;
                break;
            case 2:
                program->geometry.valid = false;
                break;
            case 3:
                program->geometry.input_vertex_count = 2;
                break;
            case 4:
                program->signature_declarations[2].has_array_element_count = false;
                break;
            case 5:
                program->signature_declarations[2].array_element_count = 2;
                break;
            case 6:
                program->inputs[2].system_value = 1;
                break;
            case 7:
                program->inputs[2].system_value = 6;
                break;
            case 8:
                program->inputs[2].component_type = 3;
                break;
            case 9:
                program->inputs[2].semantic_index = 1;
                break;
            case 10:
                program->inputs[2].semantic_name[0] = 'X';
                break;
            case 11:
                program->inputs[2].min_precision = 1;
                break;
            case 12:
                program->inputs[2].stream_index = 1;
                break;
            case 13:
                program->inputs[2].interpolation_mode = 1;
                break;
            case 14:
                program->inputs[2].mask = 3;
                break;
            case 15:
                program->inputs[3].system_value = 4;
                break;
            case 16:
                program->inputs[3].component_type = 2;
                break;
            case 17:
                program->inputs[4].system_value = 3;
                break;
            case 18:
                program->inputs[4].component_type = 1;
                break;
            case 19:
                program->inputs[4].semantic_index = 2;
                break;
            case 20:
                program->inputs[5].semantic_name[0] = 'X';
                break;
            case 21:
                program->signature_declarations[0].kind = USIL_SIGNATURE_DECL_INPUT;
                program->signature_declarations[0].has_system_value = false;
                program->signature_declarations[0].system_value_name = 0;
                break;
            case 22:
                program->signature_declarations[8].kind = USIL_SIGNATURE_DECL_OUTPUT;
                program->signature_declarations[8].has_system_value = false;
                program->signature_declarations[8].system_value_name = 0;
                break;
            case 23:
                program->signature_declarations[2].mask = 2;
                break;
        }
        CHECK(!usil_signature_authority_is_valid(program));
        program->program_type = DXBC_PROGRAM_TYPE_GEOMETRY;
        program->has_stage_contract = true;
        program->geometry.valid = true;
        program->geometry.input_vertex_count = 1;
        program->inputs[2] = layer;
        program->inputs[3] = viewport;
        program->inputs[4] = clip;
        program->inputs[5] = cull;
        program->signature_declarations[0] = position_declaration;
        program->signature_declarations[2] = layer_declaration;
        program->signature_declarations[8] = output_layer_declaration;
        CHECK(usil_signature_authority_is_valid(program));
    }
    return 0;
}

static int check_forwarded_geometry(const char *fixture, unsigned model) {
    uint8_t *bytes = NULL;
    size_t size = 0;
    CHECK(test_fixture_decode_base64(fixture, &bytes, &size));
    DXBCDocument document;
    dxbc_document_init(&document);
    DXBCDocumentDiagnostic diagnostic;
    DXBCContainer semantic = {0};
    DXBCStageContract contract;
    dxbc_stage_contract_init(&contract);
    DXBCStageContractDiagnostic contract_diagnostic;
    CHECK(dxbc_document_parse(&document, bytes, size, &diagnostic));
    CHECK(dxbc_document_decode_semantic(&document, &semantic));
    CHECK(dxbc_stage_contract_decode(&document, &semantic, &contract, &contract_diagnostic));
    USILProgram program;
    CHECK(usil_translate_with_stage_contract(&program, &semantic, &contract));
    CHECK(program.shader_model_major == model && program.geometry.input_vertex_count == 1);
    const unsigned system_values[] = {1, 0, 4, 5, 2, 3};
    for (unsigned index = 0; index < 6; ++index) {
        CHECK(program.inputs[index].system_value == system_values[index]);
        CHECK(program.outputs[index].system_value == system_values[index]);
        const USILSignatureDeclaration *declaration = &program.signature_declarations[index];
        CHECK(declaration->has_array_element_count && declaration->array_element_count == 1);
        CHECK(declaration->has_system_value == (index == 0));
        CHECK(declaration->kind ==
              (index == 0 ? USIL_SIGNATURE_DECL_INPUT_SIV : USIL_SIGNATURE_DECL_INPUT));
    }
    CHECK(check_forwarded_signature_boundaries(&program) == 0);
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&semantic);
    dxbc_document_free(&document);
    mem_free(bytes, size);
    return 0;
}

int main(void) {
    CHECK(check_forwarded_geometry(DXBC_FORWARDED_GS_SM4_FIXTURE, 4) == 0);
    CHECK(check_forwarded_geometry(DXBC_FORWARDED_GS_SM5_FIXTURE, 5) == 0);
    puts("geometry signature tests passed");
    return 0;
}
