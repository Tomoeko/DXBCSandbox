// SPDX-License-Identifier: GPL-3.0-only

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

enum { CODE_COUNT = 14, FIRST = 2, TEMP_COUNT = 3 };

static DXBCOperand operand(DXBCOperandType type, int reg, unsigned mask) {
    DXBCOperand value = {0};
    value.type = type;
    value.register_index = reg;
    value.register_index_dim = 1;
    value.index_has_immediate[0] = true;
    value.index_values[0] = (unsigned)reg;
    value.destination_mask = (uint8_t)mask;
    value.swizzle_mode = 1;
    for (unsigned lane = 0; lane < 4; ++lane) {
        value.swizzle[lane] = (uint8_t)lane;
    }
    return value;
}

static DXBCOperand scalar(DXBCOperandType type, int reg, unsigned lane) {
    DXBCOperand value = operand(type, reg, 0);
    value.swizzle_mode = 2;
    for (unsigned component = 0; component < 4; ++component) {
        value.swizzle[component] = (uint8_t)lane;
    }
    return value;
}

static USILInstruction move(DXBCOperand destination, DXBCOperand source) {
    USILInstruction code = {0};
    code.opcode = USIL_OP_MOV;
    code.operand_count = 2;
    code.operands[0] = destination;
    code.operands[1] = source;
    return code;
}

static void init_code(
    USILInstruction code[CODE_COUNT], int clip, int work, int projected, unsigned projected_lane) {
    memset(code, 0, sizeof(*code) * CODE_COUNT);
    code[0] = move(operand(OPERAND_TYPE_TEMP, clip, 240), operand(OPERAND_TYPE_INPUT, 0, 0));
    code[1] = move(operand(OPERAND_TYPE_TEMP, projected, 240), operand(OPERAND_TYPE_INPUT, 1, 0));
    USILInstruction *group = code + FIRST;
    for (unsigned item = 0; item < 4; ++item) {
        group[item].opcode = item == 3 ? USIL_OP_ADD : USIL_OP_MUL;
        group[item].operand_count = 3;
    }
    group[0].operands[0] = operand(OPERAND_TYPE_TEMP, work, 80);
    group[0].operands[1] = operand(OPERAND_TYPE_TEMP, clip, 0);
    const uint8_t source[4] = {0, 0, 3, 0};
    memcpy(group[0].operands[1].swizzle, source, sizeof(source));
    DXBCOperand half = {0};
    half.type = OPERAND_TYPE_IMMEDIATE32;
    half.imm_value_count = half.immediate_word_count = 4;
    half.imm_values[0] = half.immediate_words[0] = UINT32_C(0x3f000000);
    half.imm_values[2] = half.immediate_words[2] = UINT32_C(0x3f000000);
    group[0].operands[2] = half;
    group[1].operands[0] = operand(OPERAND_TYPE_TEMP, projected, 16u << projected_lane);
    group[1].operands[1] = scalar(OPERAND_TYPE_TEMP, clip, 1);
    DXBCOperand projection = scalar(OPERAND_TYPE_CONSTANT_BUFFER, 0, 0);
    projection.register_index_dim = 2;
    projection.index_has_immediate[1] = true;
    group[1].operands[2] = projection;
    group[2].operands[0] = operand(OPERAND_TYPE_TEMP, work, 128);
    group[2].operands[1] = scalar(OPERAND_TYPE_TEMP, projected, projected_lane);
    half.imm_value_count = half.immediate_word_count = 1;
    half.swizzle_mode = 2;
    group[2].operands[2] = half;
    group[3].operands[0] = operand(OPERAND_TYPE_OUTPUT, 0, 48);
    group[3].operands[1] = scalar(OPERAND_TYPE_TEMP, work, 2);
    group[3].operands[2] = operand(OPERAND_TYPE_TEMP, work, 0);
    const uint8_t pair[4] = {0, 3, 0, 0};
    memcpy(group[3].operands[2].swizzle, pair, sizeof(pair));
    code[CODE_COUNT - 1].opcode = USIL_OP_RET;
}

static int check_case(
    unsigned model, int clip, int work, int projected, unsigned projected_lane, unsigned mutation) {
    USILInstruction code[CODE_COUNT];
    init_code(code, clip, work, projected, projected_lane);
    USILProgram program = {.instructions = code,
        .instruction_count = CODE_COUNT,
        .instruction_alloc = CODE_COUNT,
        .temp_count = TEMP_COUNT,
        .program_type = DXBC_PROGRAM_TYPE_VERTEX,
        .shader_model_major = (uint8_t)model,
        .has_stage_contract = true,
        .has_parsed_signature_authority = true};
    snprintf(program.shader_type_model, sizeof(program.shader_type_model), "vs_%u_0", model);
    DXBCSignatureElement output = {.component_type = 3, .mask = 15};
    program.outputs = &output;
    program.output_count = program.output_alloc = 1;
    bool skip[CODE_COUNT] = {0};
    int owners[CODE_COUNT];
    for (unsigned index = 0; index < CODE_COUNT; ++index) {
        owners[index] = -1;
    }
    DXBCOperand relative = scalar(OPERAND_TYPE_TEMP, clip, 0);
    uint32_t extension = 1;
    const char *reserved[] = {"dxbc_half_projection_2"};
    bool flags[TEMP_COUNT][4] = {{0}};
    LoopOptimizationInfo loops[CODE_COUNT] = {0};
    HLSLEmitterContext ctx = {.program = &program,
        .emit_mode = HLSL_EMIT_MODE_RECOMPILE,
        .temp_state_count = TEMP_COUNT,
        .skip_instruction = skip};
    ctx.compiler_model.claim_owner = owners;
    ctx.cbuffer_layouts_built = true;
    ctx.has_int_temp = flags;
    ctx.has_ftoi_temp = flags;
    ctx.has_deferred_float = flags;
    ctx.has_write_redirect = flags;
    ctx.loop_info = loops;
    if (mutation >= 32) {
        code[5].operands[0] = operand(OPERAND_TYPE_TEMP, work, 48);
        ctx.use_uint_temps = mutation == 33;
        if (mutation == 36) {
            ctx.has_int_temp = NULL;
        }
        if (mutation == 34 || mutation == 35) {
            code[6] = move(operand(OPERAND_TYPE_OUTPUT, 1, 16),
                scalar(OPERAND_TYPE_TEMP, work, mutation == 34 ? 2 : 0));
        }
    }
    switch (mutation) {
        case 1:
            code[2].operands[2].immediate_words[2] ^= 1;
            break;
        case 2:
            code[2].operands[2].imm_values[0] ^= 1;
            break;
        case 3:
            code[2].operands[1].swizzle[2] = 2;
            break;
        case 4:
            code[5].operands[0].destination_mask = 80;
            break;
        case 5:
            code[4].operands[1].swizzle[0] = (uint8_t)((projected_lane + 1) % 4);
            break;
        case 6:
            code[3].operands[2].rel_op1 = &relative;
            break;
        case 7:
            code[2].operands[0].register_index = clip;
            code[2].operands[0].index_values[0] = (unsigned)clip;
            break;
        case 8:
            ctx.emit_mode = HLSL_EMIT_MODE_READABLE;
            break;
        case 9:
            program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
            break;
        case 10:
            program.has_parsed_signature_authority = false;
            break;
        case 11:
            code[2].precise_mask = 1;
            break;
        case 12:
            code[3].saturate = true;
            break;
        case 15:
            code[2].operands[1].has_abs = true;
            break;
        case 17:
            code[4].operands[1].min_precision = 1;
            break;
        case 18:
            output.component_type = 1;
            break;
        case 19:
            skip[4] = true;
            break;
        case 20:
            owners[5] = 1;
            break;
        case 23:
            code[6] = move(operand(OPERAND_TYPE_OUTPUT, 1, 16), scalar(OPERAND_TYPE_TEMP, work, 0));
            break;
        case 24:
            code[6] = move(operand(OPERAND_TYPE_OUTPUT, 1, 16),
                scalar(OPERAND_TYPE_TEMP, projected, projected_lane));
            break;
        case 25:
            code[6] = move(operand(OPERAND_TYPE_OUTPUT, 1, 16), scalar(OPERAND_TYPE_TEMP, work, 1));
            break;
        case 26:
            code[6] =
                move(operand(OPERAND_TYPE_TEMP, work, 240), operand(OPERAND_TYPE_INPUT, 1, 0));
            code[7] = move(operand(OPERAND_TYPE_OUTPUT, 1, 16), scalar(OPERAND_TYPE_TEMP, work, 0));
            break;
        case 27:
        case 28:
            code[6].opcode = USIL_OP_IF;
            code[6].operand_count = 1;
            code[6].operands[0] = scalar(OPERAND_TYPE_INPUT, 2, 0);
            code[7] =
                move(operand(OPERAND_TYPE_TEMP, work, 240), operand(OPERAND_TYPE_INPUT, 1, 0));
            code[8].opcode = USIL_OP_ELSE;
            if (mutation == 27) {
                code[9] = code[7];
            }
            code[10].opcode = USIL_OP_ENDIF;
            code[11] =
                move(operand(OPERAND_TYPE_OUTPUT, 1, 16), scalar(OPERAND_TYPE_TEMP, work, 0));
            break;
        case 29:
            code[6] =
                move(operand(OPERAND_TYPE_OUTPUT, 1, 240), operand(OPERAND_TYPE_TEMP, clip, 0));
            break;
        case 31:
            ctx.reserved_preprocessor_identifiers = reserved;
            ctx.reserved_preprocessor_identifier_count = 1;
            break;
    }
    CHECK(build_control_flow_graph(&ctx));
    CHECK(compute_dominance(&ctx.cfg));
    if (!build_hlsl_ssa_graph(&ctx)) {
        fprintf(stderr,
            "SSA setup: model=%u clip=%d work=%d projected=%d lane=%u mutation=%u\n",
            model,
            clip,
            work,
            projected,
            projected_lane,
            mutation);
        return 1;
    }
    CHECK(build_hlsl_use_def_graph(&ctx));
    /* Exercise the recognizer's own validation against malformed metadata
     * without asking the graph builder to accept an invalid instruction. */
    if (mutation == 13) {
        code[4].sync_flags = 1;
    }
    if (mutation == 14) {
        code[5].has_resource_dimension = true;
    }
    if (mutation == 16) {
        code[3].operands[2].extended_token_count = 1;
        code[3].operands[2].extended_tokens = &extension;
    }
    if (mutation == 30) {
        program.indexable_temp_count = 1;
    }
    if (mutation == 21) {
        code[2].operands[1].index_values[0] += 1;
    }
    if (mutation == 22) {
        ctx.ssa.operand_ssa_vars[((FIRST + 3) * DXBC_MAX_OPERANDS + 1) * 4] = -1;
    }
    const bool accepted = mutation == 0 || (mutation >= 25 && mutation <= 27) || mutation == 29 ||
                          mutation == 31 || mutation == 32 || mutation == 33 || mutation == 35;
    CHECK(hlsl_compiler_single_screen_position_matches(&ctx, FIRST) == accepted);
    CHECK(!hlsl_compiler_single_screen_position_matches(&ctx, -1));
    CHECK(!hlsl_compiler_single_screen_position_matches(&ctx, CODE_COUNT));
    CHECK(!hlsl_compiler_single_screen_position_matches(NULL, FIRST));
    if (mutation == 0 || mutation == 31) {
        ctx.compiler_model.claim_owner = NULL;
        CHECK(analyze_d3dcompiler_model(&ctx));
        CHECK(ctx.compiler_model.screen_projections[FIRST].valid == (mutation == 0));
        if (mutation == 0) {
            CHECK(ctx.compiler_model.screen_projections[FIRST].kind ==
                  HLSL_COMPILER_SCREEN_PROJECTION_SINGLE_HALF);
            CHECK(!skip[FIRST] && skip[FIRST + 1] && skip[FIRST + 2] && skip[FIRST + 3]);
            CHECK(!skip[FIRST - 1] && !skip[FIRST + 4]);
        } else {
            CHECK(!skip[FIRST] && !skip[FIRST + 1] && !skip[FIRST + 2] && !skip[FIRST + 3]);
        }
        free_d3dcompiler_model(&ctx);
    }
    free_hlsl_use_def_graph(&ctx);
    free_hlsl_ssa_graph(&ctx);
    free_control_flow_graph(&ctx);
    return 0;
}

int main(void) {
    for (unsigned model = 4; model <= 5; ++model) {
        for (int clip = 0; clip < TEMP_COUNT; ++clip) {
            for (int work = 0; work < TEMP_COUNT; ++work) {
                if (clip == work) {
                    continue;
                }
                const int projected = 3 - clip - work;
                for (unsigned lane = 0; lane < 4; ++lane) {
                    for (unsigned mutation = 0; mutation < 37; ++mutation) {
                        CHECK(check_case(model, clip, work, projected, lane, mutation) == 0);
                    }
                }
            }
        }
    }
    puts("Verified 1776 synthetic screen-coordinate graph cases");
    return 0;
}
