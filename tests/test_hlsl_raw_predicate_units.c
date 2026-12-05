// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"
#include "translation/hlsl_emitter.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static DXBCOperand temporary(int mask, uint8_t lane) {
    return (DXBCOperand){.type = OPERAND_TYPE_TEMP,
        .register_index = 0,
        .register_index_dim = 1,
        .index_has_immediate = {true},
        .destination_mask = mask,
        .swizzle_mode = 1,
        .swizzle = {lane, lane, lane, lane}};
}

static DXBCOperand literal(uint32_t bits) {
    return (DXBCOperand){.type = OPERAND_TYPE_IMMEDIATE32,
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 3},
        .imm_values = {bits},
        .immediate_words = {bits},
        .imm_value_count = 1,
        .immediate_word_count = 1};
}

static bool check_native_emission(const USILProgram *program) {
    for (unsigned readable = 0; readable < 2; ++readable) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = readable ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        const bool emitted = hlsl_emit_with_options(program, &source, NULL, NULL, NULL, &options);
        const bool raw = emitted && strstr(source.buf, "if (asuint(r0.x))") &&
                         strstr(source.buf, "clip(asuint(r0.y) ? -1.0f : 1.0f)");
        sb_free(&source);
        CHECK(raw);
    }
    return true;
}

static bool check_loop_emission(const USILProgram *original, bool raw_storage, bool nonzero) {
    USILProgram program = *original;
    USILInstruction code[13] = {
        original->instructions[0], original->instructions[1], original->instructions[2]};
    if (!raw_storage) {
        code[2].opcode = USIL_OP_MOV;
        code[2].operand_count = 2;
    }
    code[3] = (USILInstruction){.opcode = USIL_OP_IADD,
        .operand_count = 3,
        .operands = {temporary(32, 1), temporary(0, 1), literal(1)}};
    code[4].opcode = USIL_OP_LOOP;
    code[5] = (USILInstruction){.opcode = USIL_OP_IADD,
        .operand_count = 3,
        .operands = {temporary(32, 1), temporary(0, 1), literal(UINT32_MAX)}};
    const uint32_t test = nonzero ? DXBC_INSTRUCTION_TEST_NONZERO : DXBC_INSTRUCTION_TEST_ZERO;
    code[6] = (USILInstruction){.opcode = USIL_OP_BREAKC,
        .operand_count = 1,
        .operands = {temporary(0, 0)},
        .condition_test = test};
    code[7] = (USILInstruction){.opcode = USIL_OP_CONTINUEC,
        .operand_count = 1,
        .operands = {temporary(0, 1)},
        .condition_test = test};
    code[8].opcode = USIL_OP_BREAK;
    code[9].opcode = USIL_OP_ENDLOOP;
    code[10] = (USILInstruction){.opcode = USIL_OP_DISCARD,
        .operand_count = 1,
        .operands = {temporary(0, 1)},
        .condition_test = test};
    bool output = false;
    for (int index = 0; index < original->instruction_count; ++index) {
        const USILInstruction *instruction = original->instructions + index;
        if (instruction->opcode == USIL_OP_MOV &&
            instruction->operands[0].type == OPERAND_TYPE_OUTPUT) {
            CHECK(!output);
            code[11] = *instruction;
            output = true;
        }
    }
    CHECK(output);
    code[12].opcode = USIL_OP_RET;
    program.instructions = code;
    program.instruction_count = program.instruction_alloc = 13;
    for (unsigned readable = 0; readable < 2; ++readable) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        options.mode = readable ? HLSL_EMIT_MODE_READABLE : HLSL_EMIT_MODE_RECOMPILE;
        StringBuilder source;
        sb_init(&source);
        const bool emitted = hlsl_emit_with_options(&program, &source, NULL, NULL, NULL, &options);
        char expected[128];
        const char *condition = raw_storage ? "asuint(r0.x)" : "asuint(asuint(r0.x))";
        snprintf(expected, sizeof(expected), "if (%s%s) break;", nonzero ? "" : "!", condition);
        const bool branch = emitted && strstr(source.buf, expected);
        condition = raw_storage ? "asuint(r0.y)" : "asuint(asuint(r0.y))";
        snprintf(expected, sizeof(expected), "if (%s%s) continue;", nonzero ? "" : "!", condition);
        const bool continued = emitted && strstr(source.buf, expected);
        const bool storage = emitted && strstr(source.buf, raw_storage ? "uint4 r0" : "float4 r0");
        sb_free(&source);
        CHECK(branch && continued && storage);
    }
    return true;
}

static bool check_model(unsigned model) {
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_raw_predicate_sm%u.dxbc.b64",
        DXBC_RAW_PREDICATE_FIXTURE_DIRECTORY,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    CHECK(fixture.program.instruction_count >= 3 &&
          fixture.program.instructions[0].opcode == USIL_OP_ROUND_NE &&
          fixture.program.instructions[1].opcode == USIL_OP_FTOI &&
          fixture.program.instructions[2].opcode == USIL_OP_AND);
    bool result = check_native_emission(&fixture.program);
    for (unsigned raw = 0; result && raw < 2; ++raw) {
        for (unsigned nonzero = 0; result && nonzero < 2; ++nonzero) {
            result = check_loop_emission(&fixture.program, raw != 0, nonzero != 0);
        }
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return result;
}

int main(void) {
    return check_model(4) && check_model(5) ? 0 : 1;
}
