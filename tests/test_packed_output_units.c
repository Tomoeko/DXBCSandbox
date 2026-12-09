// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_emitter_internal.h"

#include <stdio.h>
#include <string.h>

#define CHECK(value)                                                                                \
    do {                                                                                           \
        if (!(value)) {                                                                            \
            fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #value);                            \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static bool load_fixture(
    const char *kind, bool first, unsigned model, HLSLAnalysisFixture *fixture) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_packed_output_%s_%s_sm%u.dxbc.b64",
        DXBC_PACKED_OUTPUT_FIXTURE_DIRECTORY,
        kind,
        first ? "first" : "last",
        model);
    return length > 0 && (size_t)length < sizeof(path) &&
           test_hlsl_analysis_fixture_load(path, fixture);
}

static int check_emission(const char *kind, bool first, unsigned model) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture(kind, first, model, &fixture));
    const USILProgram *program = &fixture.program;
    CHECK(program->output_count == 3);
    const DXBCSignatureElement *word = program->outputs + (first ? 1 : 2);
    const DXBCSignatureElement *floating = program->outputs + (first ? 2 : 1);
    const bool packed = word->register_id == floating->register_id;
    CHECK(word->component_type == (!strcmp(kind, "uint") ? 1u : 2u));
    CHECK(floating->component_type == 3 && (!packed || !(word->mask & floating->mask)));
    CHECK(word->mask == 1 || word->mask == 8);
    HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
    StringBuilder source;
    sb_init(&source);
    CHECK(hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options));
    CHECK((strstr(source.buf, "_words") != NULL) == packed);
    if (packed) {
        CHECK(strstr(source.buf, "nointerpolation float3"));
        HLSLEmitterContext ctx = {.program = program, .is_vertex = true};
        ctx.output_word_masks[word->register_id] = word->mask;
        char value[128];
        CHECK(hlsl_format_vertex_output_value(&ctx, word, word->mask, value, sizeof(value)));
        char returned[160];
        snprintf(returned, sizeof(returned), " = %s;", value);
        const char *first_return = strstr(source.buf, returned);
        CHECK(first_return && strstr(first_return + strlen(returned), returned));
        CHECK((strstr(value, "asint(") != NULL) == (word->component_type == 2));
        CHECK(strstr(value, "_words"));
    }
    sb_free(&source);
    test_hlsl_analysis_fixture_dispose(&fixture);
    return 0;
}

static int check_rejected_storage(unsigned mutation) {
    HLSLAnalysisFixture fixture = {0};
    CHECK(load_fixture("uint", false, 4, &fixture));
    USILProgram *program = &fixture.program;
    CHECK(program->instruction_count <= 16 && program->temp_count <= 4);
    DXBCSignatureElement *word = program->outputs + 2;
    DXBCSignatureElement *floating = program->outputs + 1;
    CHECK(word->register_id == floating->register_id);
    USILInstruction *store = NULL;
    for (int index = 0; index < program->instruction_count; ++index) {
        USILInstruction *code = program->instructions + index;
        if (code->operand_count && code->operands[0].type == OPERAND_TYPE_OUTPUT &&
            code->operands[0].register_index == (int)word->register_id &&
            ((unsigned)code->operands[0].destination_mask >> 4u) == word->mask) {
            CHECK(!store);
            store = code;
        }
    }
    CHECK(store && store->opcode == USIL_OP_AND);
    const USILInstruction original_store = *store;
    bool flags[4][4] = {{0}};
    LoopOptimizationInfo loops[16] = {0};
    HLSLEmitterContext ctx = {.program = program,
        .is_vertex = true,
        .emit_mode = HLSL_EMIT_MODE_RECOMPILE,
        .temp_state_count = program->temp_count,
        .cbuffer_layouts_built = true,
        .has_int_temp = flags,
        .has_ftoi_temp = flags,
        .has_deferred_float = flags,
        .has_write_redirect = flags,
        .loop_info = loops};
    char alias[64];
    snprintf(alias, sizeof(alias), "o%u_words", word->register_id);
    const char *reserved[] = {alias};
    switch (mutation) {
        case 1:
            ctx.reserved_preprocessor_identifiers = reserved;
            ctx.reserved_preprocessor_identifier_count = 1;
            break;
        case 2:
            program->has_parsed_signature_authority = false;
            break;
        case 3:
            ctx.emit_mode = HLSL_EMIT_MODE_READABLE;
            break;
        case 4:
            store->saturate = true;
            break;
        case 5:
            store->precise_mask = 1;
            break;
        case 6:
            store->opcode = USIL_OP_MUL;
            break;
        case 7:
            store->operands[0].destination_mask = 240;
            break;
        case 8:
            store->operands[1].has_abs = true;
            break;
        case 9:
            floating->mask |= word->mask;
            break;
        case 10:
            floating->min_precision = 1;
            break;
        case 11:
            program->has_stage_contract = false;
            break;
        case 12:
            ctx.high_level_interface = true;
            break;
        case 13:
            store->operands[1].type = OPERAND_TYPE_OUTPUT;
            store->operands[1].register_index = (int)word->register_id;
            store->operands[1].index_values[0] = word->register_id;
            break;
        case 14:
            program->program_type = DXBC_PROGRAM_TYPE_PIXEL;
            break;
        case 15:
            word->component_type = 0;
            break;
        case 16:
            store->operand_count = DXBC_MAX_OPERANDS + 1;
            break;
        case 17:
            store->opcode = USIL_OP_NOP;
            store->operand_count = 0;
            break;
        case 18:
            ctx.readable_screen_pos_helper = alias;
            break;
    }
    CHECK(build_hlsl_storage_plan(&ctx));
    CHECK(hlsl_output_word_mask(&ctx, word->register_id) == (mutation == 0 ? word->mask : 0u));
    CHECK(!hlsl_output_word_mask(&ctx, HLSL_SM5_IO_REGISTER_COUNT));
    CHECK(!hlsl_output_word_mask(NULL, word->register_id));
    if (mutation == 0) {
        CHECK(hlsl_output_uses_word_storage(
            &ctx, &store->operands[0], store->operands[0].destination_mask));
        CHECK(!hlsl_output_uses_word_storage(&ctx, &store->operands[0], 240));
        CHECK(!hlsl_output_uses_word_storage(&ctx, &store->operands[1], 0));
        CHECK(!hlsl_output_uses_word_storage(&ctx, NULL, 0));
        StringBuilder output;
        sb_init(&output);
        ctx.sb = &output;
        char short_value[2];
        CHECK(!hlsl_format_vertex_output_value(
            &ctx, word, word->mask, short_value, sizeof(short_value)));
        CHECK(!sb_ok(&output));
        sb_free(&output);
    }
    free_hlsl_storage_plan(&ctx);
    CHECK(!hlsl_output_word_mask(&ctx, word->register_id));
    *store = original_store;
    test_hlsl_analysis_fixture_dispose(&fixture);
    return 0;
}

int main(void) {
    for (unsigned model = 4; model <= 5; ++model) {
        for (int first = 0; first < 2; ++first) {
            CHECK(check_emission("uint", first != 0, model) == 0);
            CHECK(check_emission("int", first != 0, model) == 0);
        }
    }
    for (unsigned mutation = 0; mutation < 19; ++mutation) {
        CHECK(check_rejected_storage(mutation) == 0);
    }
    return 0;
}
