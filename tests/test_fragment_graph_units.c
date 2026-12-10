// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_emitter_internal.h"
#include "translation/hlsl_branch_vector.h"
#include "translation/hlsl_product_order.h"
#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(value) do { if (!(value)) { \
    fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #value); return 1; \
} } while (0)

enum { CODE_COUNT = 14, TEMP_COUNT = 4, PRODUCER = 3, VECTOR_USE = 8, SCALAR_USE = 10 };

static DXBCOperand operand(DXBCOperandType type, int reg, unsigned mask) {
    DXBCOperand result = {0};
    result.type = type;
    result.register_index = reg;
    result.register_index_dim = 1;
    result.index_has_immediate[0] = true;
    result.index_values[0] = (unsigned)reg;
    result.destination_mask = (uint8_t)mask;
    result.swizzle_mode = 1;
    for (unsigned lane = 0; lane < 4; ++lane) {
        result.swizzle[lane] = (uint8_t)lane;
    }
    return result;
}

static DXBCOperand scalar(DXBCOperandType type, int reg, unsigned lane) {
    DXBCOperand result = operand(type, reg, 0);
    result.swizzle_mode = 2;
    for (unsigned index = 0; index < 4; ++index) {
        result.swizzle[index] = (uint8_t)lane;
    }
    return result;
}

static USILInstruction move(int reg, unsigned mask, int input) {
    USILInstruction result = {0};
    result.opcode = USIL_OP_MOV;
    result.operand_count = 2;
    result.operands[0] = operand(OPERAND_TYPE_TEMP, reg, mask);
    result.operands[1] = operand(OPERAND_TYPE_INPUT, input, 0);
    return result;
}

static void init_code(USILInstruction code[CODE_COUNT], unsigned first_lane, unsigned scalar_lane) {
    memset(code, 0, sizeof(*code) * CODE_COUNT);
    code[0] = move(0, 240, 0);
    code[1] = move(1, 240, 1);
    code[PRODUCER].opcode = USIL_OP_MUL;
    code[PRODUCER].operand_count = 3;
    code[PRODUCER].operands[0] = operand(OPERAND_TYPE_TEMP, 2, 192);
    code[PRODUCER].operands[1] = operand(OPERAND_TYPE_TEMP, 0, 0);
    code[PRODUCER].operands[1].swizzle[2] = (uint8_t)first_lane;
    code[PRODUCER].operands[1].swizzle[3] = (uint8_t)((first_lane + 1) % 4);
    code[PRODUCER].operands[2] = scalar(OPERAND_TYPE_TEMP, 1, scalar_lane);
    code[VECTOR_USE].opcode = USIL_OP_MAD;
    code[VECTOR_USE].operand_count = 4;
    code[VECTOR_USE].operands[0] = operand(OPERAND_TYPE_TEMP, 3, 192);
    code[VECTOR_USE].operands[1] = code[PRODUCER].operands[2];
    code[VECTOR_USE].operands[2] = code[PRODUCER].operands[1];
    code[VECTOR_USE].operands[3] = operand(OPERAND_TYPE_INPUT, 2, 0);
    code[SCALAR_USE] = code[VECTOR_USE];
    code[SCALAR_USE].operands[0] = operand(OPERAND_TYPE_TEMP, 1, 16u << scalar_lane);
    code[SCALAR_USE].operands[1] = scalar(OPERAND_TYPE_TEMP, 1, scalar_lane);
    code[SCALAR_USE].operands[2] = scalar(OPERAND_TYPE_TEMP, 0, first_lane);
    code[CODE_COUNT - 1].opcode = USIL_OP_RET;
}

static int check_case(unsigned first_lane, unsigned scalar_lane, int mutation) {
    USILInstruction code[CODE_COUNT];
    init_code(code, first_lane, scalar_lane);
    USILProgram program = {0};
    program.instructions = code;
    program.instruction_count = program.instruction_alloc = CODE_COUNT;
    program.temp_count = TEMP_COUNT;
    program.program_type = DXBC_PROGRAM_TYPE_PIXEL;
    program.shader_model_major = 4;
    program.has_stage_contract = true;
    program.has_parsed_signature_authority = true;
    strcpy(program.shader_type_model, "ps_4_0");
    bool skip[CODE_COUNT] = {0};
    int ids[CODE_COUNT] = {0};
    bool definitions[CODE_COUNT] = {0};
    bool reverse[CODE_COUNT] = {0};
    unsigned short components[CODE_COUNT] = {0};
    int owners[CODE_COUNT];
    signed char swaps[CODE_COUNT] = {0};
    for (unsigned index = 0; index < CODE_COUNT; ++index) {
        owners[index] = -1;
    }
    DXBCOperand relative = scalar(OPERAND_TYPE_TEMP, 0, 0);
    uint32_t extension = 0x41;
    switch (mutation) {
        case 1:
            code[6] = move(0, 240, 3);
            break;
        case 2:
            code[6] = move(2, 240, 3);
            break;
        case 3:
            code[PRODUCER].precise_mask = 1;
            break;
        case 4:
            code[PRODUCER].saturate = true;
            break;
        case 5:
            skip[PRODUCER] = true;
            break;
        case 6:
            owners[PRODUCER] = PRODUCER;
            break;
        case 7:
            code[VECTOR_USE].precise_mask = code[SCALAR_USE].precise_mask = 1;
            break;
        case 8:
            code[2].opcode = USIL_OP_IF;
            code[2].operand_count = 1;
            code[2].operands[0] = scalar(OPERAND_TYPE_INPUT, 3, 0);
            code[4].opcode = USIL_OP_ENDIF;
            break;
        case 9:
            code[4].opcode = USIL_OP_IF;
            code[4].operand_count = 1;
            code[4].operands[0] = scalar(OPERAND_TYPE_INPUT, 3, 0);
            code[9].opcode = USIL_OP_ENDIF;
            break;
        case 10:
            code[PRODUCER].operands[1].min_precision = 1;
            break;
        case 11:
            code[PRODUCER].operands[1].rel_op0 = &relative;
            break;
        case 12:
            code[PRODUCER].operands[1].extended_token_count = 1;
            code[PRODUCER].operands[1].extended_tokens = &extension;
            break;
        case 13:
            code[PRODUCER].operands[1].index_values[0] ^= 1u;
            break;
        case 14:
            code[PRODUCER].operands[1].index_has_immediate[0] = false;
            break;
        case 15:
            code[PRODUCER].operands[1].has_abs = true;
            break;
        case 16:
            code[PRODUCER].operands[1].has_neg = true;
            break;
        case 17:
            code[PRODUCER].operands[0].destination_mask = 80;
            break;
        case 18:
            program.has_parsed_signature_authority = false;
            break;
        case 19:
            program.shader_model_major = 5;
            strcpy(program.shader_type_model, "ps_5_0");
            break;
        case 20:
            for (unsigned index = 0; index < CODE_COUNT; ++index) {
                for (int item = 1; item < code[index].operand_count; ++item) {
                    DXBCOperand *value = &code[index].operands[item];
                    if (value->type == OPERAND_TYPE_TEMP && value->register_index == 1) {
                        value->type = OPERAND_TYPE_CONSTANT_BUFFER;
                        value->register_index_dim = 2;
                        value->rel_offset0 = 7;
                        value->index_values[1] = 7;
                        value->index_has_immediate[1] = true;
                    }
                }
            }
            break;
        case 21:
            for (unsigned index = VECTOR_USE; index <= SCALAR_USE; index += 2) {
                const DXBCOperand temporary = code[index].operands[1];
                code[index].operands[1] = code[index].operands[2];
                code[index].operands[2] = temporary;
            }
            break;
    }
    HLSLEmitterContext ctx = {0};
    ctx.program = &program;
    ctx.emit_mode = HLSL_EMIT_MODE_RECOMPILE;
    ctx.temp_state_count = TEMP_COUNT;
    ctx.skip_instruction = skip;
    ctx.saved_mul_id = ids;
    ctx.saved_mul_is_definition = definitions;
    ctx.saved_mul_reverse_definition = reverse;
    ctx.saved_mul_components = components;
    ctx.compiler_model.claim_owner = owners;
    ctx.compiler_model.swap_binary_operands = swaps;
    CHECK(build_control_flow_graph(&ctx));
    CHECK(compute_dominance(&ctx.cfg));
    CHECK(build_hlsl_ssa_graph(&ctx));
    CHECK(build_hlsl_use_def_graph(&ctx));
    hlsl_detect_shared_fragment_products(&ctx);
    const bool accepted = mutation == 0 || mutation == 2 || mutation == 9 || mutation == 19 ||
                          mutation == 20 || mutation == 21;
    CHECK(definitions[PRODUCER] == accepted);
    CHECK((ids[VECTOR_USE] != 0) == accepted);
    CHECK((ids[SCALAR_USE] != 0) == accepted);
    if (accepted) {
        CHECK(reverse[PRODUCER] == (mutation != 21));
        CHECK(components[VECTOR_USE] == 0x204);
        CHECK(components[SCALAR_USE] == 0x100);
    }
    free_hlsl_use_def_graph(&ctx);
    free_hlsl_ssa_graph(&ctx);
    free_control_flow_graph(&ctx);
    return 0;
}

static int check_branch(unsigned pair_lane, unsigned scalar_lane, int mutation) {
    USILInstruction code[11] = {0};
    code[0].opcode = USIL_OP_IF;
    code[0].operand_count = 1;
    code[0].operands[0] = scalar(OPERAND_TYPE_INPUT, 3, 0);
    code[1] = move(0, 48u << pair_lane, 0);
    code[2] = move(1, 16u << scalar_lane, 1);
    code[3] = code[2];
    code[3].opcode = USIL_OP_SQRT;
    code[3].operands[1] = scalar(OPERAND_TYPE_TEMP, 1, scalar_lane);
    code[4].opcode = USIL_OP_ELSE;
    for (unsigned item = 0; item < 2; ++item) {
        code[5 + item] = code[1 + item];
        DXBCOperand *value = &code[5 + item].operands[1];
        *value = (DXBCOperand){.type = OPERAND_TYPE_IMMEDIATE32,
            .swizzle_mode = 2,
            .imm_value_count = 1,
            .immediate_word_count = 1};
        value->imm_values[0] = value->immediate_words[0] = item ? 0x3f800000u : 0;
    }
    code[7].opcode = USIL_OP_ENDIF;
    code[8] = move(0, 48u << pair_lane, 0);
    code[8].operands[0].type = OPERAND_TYPE_OUTPUT;
    code[8].operands[1] = operand(OPERAND_TYPE_TEMP, 0, 0);
    code[9] = move(1, 16u << scalar_lane, 1);
    code[9].operands[0].type = OPERAND_TYPE_OUTPUT;
    code[9].operands[1] = operand(OPERAND_TYPE_TEMP, 1, 0);
    code[10].opcode = USIL_OP_RET;
    switch (mutation) {
        case 1:
            code[1] = (USILInstruction){0};
            break;
        case 2:
            code[3].precise_mask = 1;
            break;
        case 3:
            code[5].operands[1].imm_values[0] = 1;
            break;
        case 4:
            code[6].operands[1].immediate_words[0] = 0;
            break;
        case 5:
            code[5].operands[0].min_precision = 1;
            break;
        case 6:
            code[6].operands[0].destination_mask = 48;
            break;
        case 7:
            code[5].saturate = true;
            break;
        case 8:
            code[5].operands[1].has_neg = true;
            break;
        case 9:
            code[3].operands[0].destination_mask = (uint8_t)(16u << ((scalar_lane + 1) % 4));
            break;
    }
    USILProgram program = {.instructions = code,
        .instruction_count = 11,
        .instruction_alloc = 11,
        .temp_count = 2,
        .program_type = DXBC_PROGRAM_TYPE_PIXEL,
        .shader_model_major = 4,
        .has_stage_contract = true,
        .has_parsed_signature_authority = true};
    strcpy(program.shader_type_model, "ps_4_0");
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    CHECK(ctx);
    int owners[11];
    for (unsigned index = 0; index < 11; ++index) {
        owners[index] = -1;
    }
    ctx->compiler_model.claim_owner = owners;
    if (mutation == 10) {
        ctx->skip_instruction[6] = true;
    }
    if (mutation == 11) {
        owners[3] = 0;
    }
    if (mutation == 12) {
        program.has_parsed_signature_authority = false;
    }
    if (mutation == 13) {
        ctx->emit_mode = HLSL_EMIT_MODE_READABLE;
    }
    if (mutation == 14) {
        ctx->cfg.instruction_flow[3].parent = -1;
    }
    CHECK(hlsl_branch_vector_matches(ctx, 0) == (mutation == 0));
    CHECK(!hlsl_branch_vector_matches(ctx, -1));
    CHECK(!hlsl_branch_vector_matches(ctx, 11));
    if (mutation == 0) {
        CHECK(hlsl_branch_vector_prepare(ctx));
        CHECK(ctx->branch_vector_plan);
        CHECK(ctx->compiler_model.replacement_count == 1);
        hlsl_branch_vector_dispose(ctx);
        hlsl_branch_vector_dispose(ctx);
    }
    test_hlsl_analysis_destroy(ctx);
    return 0;
}

static int check_packed_orders(int mutation) {
    USILInstruction code[CODE_COUNT] = {0};
    code[0] = move(0, 240, 0);
    code[1] = move(1, 240, 1);
    code[2].opcode = USIL_OP_IF;
    code[2].operand_count = 1;
    code[2].operands[0] = scalar(OPERAND_TYPE_INPUT, 2, 0);
    code[3].opcode = USIL_OP_MUL;
    code[3].operand_count = 3;
    code[3].operands[0] = operand(OPERAND_TYPE_TEMP, 3, 112);
    code[3].operands[1] = operand(OPERAND_TYPE_TEMP, 0, 0);
    code[3].operands[1].swizzle[0] = 1;
    code[3].operands[1].swizzle[1] = 2;
    code[3].operands[1].swizzle[2] = 3;
    code[3].operands[2] = operand(OPERAND_TYPE_TEMP, 1, 0);
    code[4] = code[3];
    code[4].operands[0] = operand(OPERAND_TYPE_TEMP, 2, 176);
    code[4].operands[1].swizzle[3] = 3;
    code[4].operands[2] = operand(OPERAND_TYPE_TEMP, 2, 0);
    code[5].opcode = USIL_OP_MIN;
    code[5].operand_count = 3;
    code[5].operands[0] = operand(OPERAND_TYPE_TEMP, 2, 176);
    code[5].operands[1] = operand(OPERAND_TYPE_TEMP, 3, 0);
    code[5].operands[1].swizzle[3] = 2;
    code[5].operands[2] = operand(OPERAND_TYPE_TEMP, 2, 0);
    code[8].opcode = USIL_OP_ELSE;
    code[9] = code[4];
    code[9].operands[2] = operand(OPERAND_TYPE_TEMP, 1, 0);
    code[9].operands[2].swizzle[3] = 2;
    code[10].opcode = USIL_OP_MOV;
    code[10].operand_count = 2;
    code[10].operands[0] = operand(OPERAND_TYPE_TEMP, 2, 64);
    code[10].operands[1] = (DXBCOperand){.type = OPERAND_TYPE_IMMEDIATE32,
        .swizzle_mode = 2,
        .imm_value_count = 1,
        .immediate_word_count = 1};
    code[10].operands[1].imm_values[0] = code[10].operands[1].immediate_words[0] = 0x3f800000u;
    code[11].opcode = USIL_OP_ENDIF;
    code[13].opcode = USIL_OP_RET;
    switch (mutation) {
        case 1:
            code[4].operands[1].swizzle[3] = 0;
            break;
        case 2:
            code[5].operands[1].swizzle[3] = 1;
            break;
        case 3:
            code[5].saturate = true;
            break;
        case 4:
            code[9].operands[2].swizzle[3] = 1;
            break;
        case 5:
            code[10].operands[1].imm_values[0] = 0;
            break;
        case 6:
            code[9].precise_mask = 1;
            break;
        case 7:
            code[9].operands[1].has_abs = true;
            break;
        case 8:
            code[3].operands[1].swizzle[0] = 0;
            break;
        case 9:
            code[3].precise_mask = 1;
            break;
        case 10:
        case 11: {
            DXBCOperand value = code[3].operands[1];
            code[3].operands[1] = code[3].operands[2];
            code[3].operands[2] = value;
            if (mutation == 10) {
                value = code[9].operands[1];
                code[9].operands[1] = code[9].operands[2];
                code[9].operands[2] = value;
            }
            break;
        }
    }
    USILProgram program = {.instructions = code,
        .instruction_count = CODE_COUNT,
        .instruction_alloc = CODE_COUNT,
        .temp_count = TEMP_COUNT,
        .program_type = DXBC_PROGRAM_TYPE_PIXEL,
        .shader_model_major = 4,
        .has_stage_contract = true,
        .has_parsed_signature_authority = true};
    strcpy(program.shader_type_model, "ps_4_0");
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    CHECK(ctx);
    int owners[CODE_COUNT];
    int ids[CODE_COUNT] = {0};
    bool definitions[CODE_COUNT] = {0};
    bool reverse[CODE_COUNT] = {0};
    unsigned short components[CODE_COUNT] = {0};
    signed char swaps[CODE_COUNT] = {0};
    for (unsigned index = 0; index < CODE_COUNT; ++index) {
        owners[index] = -1;
    }
    ctx->saved_mul_id = ids;
    ctx->saved_mul_is_definition = definitions;
    ctx->saved_mul_reverse_definition = reverse;
    ctx->saved_mul_components = components;
    ctx->compiler_model.claim_owner = owners;
    ctx->compiler_model.swap_binary_operands = swaps;
    hlsl_detect_shared_fragment_products(ctx);
    CHECK((swaps[5] != 0) == (mutation == 0 || (mutation >= 4 && mutation <= 7) || mutation >= 10));
    CHECK((swaps[9] != 0) == ((mutation >= 0 && mutation <= 3) || mutation == 10));
    test_hlsl_analysis_destroy(ctx);
    return 0;
}

static int response_case(USILInstruction *code,
    int count,
    int temp_count,
    int first,
    int second,
    bool accepted,
    bool raw,
    int collision,
    unsigned shader_model) {
    USILProgram program = {.instructions = code,
        .instruction_count = count,
        .instruction_alloc = count,
        .temp_count = temp_count,
        .program_type = DXBC_PROGRAM_TYPE_PIXEL,
        .shader_model_major = 4,
        .has_stage_contract = true,
        .has_parsed_signature_authority = true};
    program.shader_model_major = (uint8_t)shader_model;
    strcpy(program.shader_type_model, shader_model == 5 ? "ps_5_0" : "ps_4_0");
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    CHECK(ctx && count <= 20);
    int owners[20];
    signed char swaps[20] = {0};
    for (unsigned index = 0; index < 20; ++index) {
        owners[index] = -1;
    }
    if (collision >= 0) {
        owners[collision] = 0;
    }
    ctx->compiler_model.claim_owner = owners;
    ctx->compiler_model.swap_binary_operands = swaps;
    ctx->use_uint_temps = raw;
    hlsl_detect_response_operand_order(ctx);
    for (int index = 0; index < count; ++index) {
        CHECK((swaps[index] != 0) == (accepted && (index == first || index == second)));
    }
    test_hlsl_analysis_destroy(ctx);
    return 0;
}

static USILInstruction arithmetic(
    USILOpcode opcode, DXBCOperand destination, DXBCOperand left, DXBCOperand right) {
    USILInstruction result = {.opcode = opcode, .operand_count = 3};
    result.operands[0] = destination;
    result.operands[1] = left;
    result.operands[2] = right;
    return result;
}

static DXBCOperand buffer(int row) {
    DXBCOperand result = operand(OPERAND_TYPE_CONSTANT_BUFFER, 0, 0);
    result.register_index_dim = 2;
    result.index_has_immediate[1] = true;
    result.index_values[1] = (unsigned)row;
    result.rel_offset0 = row;
    return result;
}

static DXBCOperand one(void) {
    DXBCOperand result = {
        .type = OPERAND_TYPE_IMMEDIATE32, .imm_value_count = 4, .immediate_word_count = 4};
    for (unsigned lane = 0; lane < 4; ++lane) {
        result.imm_values[lane] = result.immediate_words[lane] = 0x3f800000u;
    }
    return result;
}

static int check_masked_response(unsigned weight_lane, int mutation) {
    USILInstruction code[10] = {0};
    for (unsigned index = 0; index < 3; ++index) {
        code[index] = move((int)index, 240, (int)index);
    }
    DXBCOperand packed = operand(OPERAND_TYPE_TEMP, 0, 176);
    DXBCOperand color = operand(OPERAND_TYPE_TEMP, 1, 0);
    color.swizzle[3] = 2;
    DXBCOperand uniform = buffer(1);
    uniform.swizzle[3] = 2;
    code[3] = arithmetic(USIL_OP_MUL, packed, scalar(OPERAND_TYPE_TEMP, 0, weight_lane), uniform);
    code[4] = arithmetic(USIL_OP_MUL, packed, color, operand(OPERAND_TYPE_TEMP, 0, 0));
    code[5] = arithmetic(
        USIL_OP_AND, packed, operand(OPERAND_TYPE_TEMP, 0, 0), scalar(OPERAND_TYPE_INPUT, 3, 0));
    DXBCOperand base = operand(OPERAND_TYPE_TEMP, 2, 0);
    base.swizzle[1] = 2;
    code[6] = arithmetic(USIL_OP_ADD, packed, operand(OPERAND_TYPE_TEMP, 0, 0), base);
    code[7] = arithmetic(USIL_OP_MOVC, packed, buffer(3), operand(OPERAND_TYPE_TEMP, 0, 0));
    code[7].operand_count = 4;
    code[7].operands[1].swizzle_mode = 2;
    code[7].operands[3] = base;
    code[9].opcode = USIL_OP_RET;
    switch (mutation) {
        case 1:
            code[4].operands[0].destination_mask = 112;
            break;
        case 2:
            code[3].operands[2].index_values[1] = 2;
            break;
        case 3:
            code[3].operands[2].swizzle[3] = 3;
            break;
        case 4:
            code[5].operands[2].swizzle_mode = 1;
            code[5].operands[2].swizzle[1] = 1;
            break;
        case 5:
            code[6].operands[1].swizzle[3] = 2;
            break;
        case 6:
            code[7].operands[3].swizzle[1] = 1;
            break;
        case 7:
            code[5].precise_mask = 1;
            break;
        case 8:
            code[4].operands[1].has_abs = true;
            break;
        case 9:
            code[6].saturate = true;
            break;
        case 10:
            code[7].operands[1].min_precision = 1;
            break;
    }
    return response_case(
        code, 10, 3, 4, 6, mutation == 0, mutation != 11, mutation == 12 ? 5 : -1, 4);
}

static int check_scalar_response(unsigned weight_lane, unsigned response_lane, int mutation) {
    USILInstruction code[15] = {0};
    for (unsigned index = 0; index < 4; ++index) {
        code[index] = move((int)index, 240, (int)index);
    }
    const DXBCOperand a = scalar(OPERAND_TYPE_TEMP, 0, weight_lane);
    const DXBCOperand b = scalar(OPERAND_TYPE_TEMP, 1, response_lane);
    const DXBCOperand a_destination = operand(OPERAND_TYPE_TEMP, 0, 16u << weight_lane);
    const DXBCOperand b_destination = operand(OPERAND_TYPE_TEMP, 1, 16u << response_lane);
    code[4] = arithmetic(USIL_OP_MUL, a_destination, a, scalar(OPERAND_TYPE_TEMP, 2, 0));
    code[5] = arithmetic(USIL_OP_MUL, b_destination, scalar(OPERAND_TYPE_TEMP, 2, 1), b);
    code[6] = arithmetic(USIL_OP_MUL, a_destination, a, b);
    DXBCOperand negative = scalar(OPERAND_TYPE_TEMP, 2, 2);
    uint32_t negate_token = 0x41u;
    negative.has_neg = true;
    negative.extended_token_count = 1;
    negative.extended_tokens = &negate_token;
    code[7] = arithmetic(USIL_OP_ADD, b_destination, negative, one());
    negative = operand(OPERAND_TYPE_TEMP, 3, 0);
    negative.has_neg = true;
    negative.extended_token_count = 1;
    negative.extended_tokens = &negate_token;
    const DXBCOperand vector = operand(OPERAND_TYPE_TEMP, 4, 112);
    code[8] = arithmetic(USIL_OP_ADD, vector, negative, one());
    const DXBCOperand square = scalar(OPERAND_TYPE_TEMP, 5, 3);
    const DXBCOperand square_destination = operand(OPERAND_TYPE_TEMP, 5, 128);
    code[9] = arithmetic(USIL_OP_MUL, square_destination, b, b);
    code[10] = arithmetic(USIL_OP_MUL, square_destination, square, square);
    code[11] = arithmetic(USIL_OP_MUL, vector, square, operand(OPERAND_TYPE_TEMP, 4, 0));
    code[12] = arithmetic(USIL_OP_MAD, vector, operand(OPERAND_TYPE_TEMP, 4, 0), b);
    code[12].operand_count = 4;
    code[12].operands[3] = operand(OPERAND_TYPE_TEMP, 3, 0);
    code[13] = arithmetic(USIL_OP_MUL, vector, a, operand(OPERAND_TYPE_TEMP, 4, 0));
    code[14].opcode = USIL_OP_RET;
    switch (mutation) {
        case 1:
            code[6].operands[1].swizzle[0] = (uint8_t)((weight_lane + 1) % 4);
            break;
        case 2:
            code[6].operands[2].swizzle[0] = (uint8_t)((response_lane + 1) % 4);
            break;
        case 3:
            code[7].operands[2].immediate_words[response_lane] = 0;
            break;
        case 4:
            code[8].operands[2].imm_values[1] = 0;
            break;
        case 5:
            code[9].operands[1].swizzle[0] = (uint8_t)((response_lane + 1) % 4);
            break;
        case 6:
            code[10].operands[2].swizzle[0] = 0;
            break;
        case 7:
            code[11].operands[2].swizzle[1] = 0;
            break;
        case 8:
            code[12].operands[3].swizzle[2] = 0;
            break;
        case 9:
            code[13].operands[1].swizzle[0] = (uint8_t)((weight_lane + 1) % 4);
            break;
        case 10:
            code[5].precise_mask = 1;
            break;
        case 11:
            code[12].saturate = true;
            break;
    }
    return response_case(code, 15, 6, 5, -1, mutation == 0, true, mutation == 12 ? 10 : -1, 4);
}

static int check_modulated_weight(
    unsigned weight_lane, unsigned other_lane, unsigned model, int mutation) {
    USILInstruction code[9] = {0};
    for (unsigned index = 0; index < 3; ++index) {
        code[index] = move((int)index, 240, (int)index);
    }
    code[3] = arithmetic(USIL_OP_MAD,
        operand(OPERAND_TYPE_TEMP, 1, 240),
        scalar(OPERAND_TYPE_TEMP, 0, 2),
        operand(OPERAND_TYPE_TEMP, 1, 0));
    code[3].operand_count = 4;
    code[3].operands[3] = operand(OPERAND_TYPE_TEMP, 2, 0);
    code[4] = arithmetic(USIL_OP_MUL,
        operand(OPERAND_TYPE_TEMP, 0, 16u << weight_lane),
        scalar(OPERAND_TYPE_TEMP, 0, weight_lane),
        scalar(OPERAND_TYPE_TEMP, 0, other_lane));
    const DXBCOperand rgb = operand(OPERAND_TYPE_TEMP, 0, 112);
    code[5] = arithmetic(USIL_OP_MUL, rgb, scalar(OPERAND_TYPE_TEMP, 0, weight_lane), buffer(7));
    code[6] = arithmetic(
        USIL_OP_MUL, rgb, operand(OPERAND_TYPE_TEMP, 0, 0), operand(OPERAND_TYPE_TEMP, 1, 0));
    code[7] = arithmetic(
        USIL_OP_MUL, rgb, scalar(OPERAND_TYPE_TEMP, 1, 3), operand(OPERAND_TYPE_TEMP, 0, 0));
    code[8].opcode = USIL_OP_RET;
    switch (mutation) {
        case 1:
            code[3].precise_mask = 1;
            break;
        case 2:
            code[4].saturate = true;
            break;
        case 3:
            code[5].operands[2].index_values[1] = 8;
            break;
        case 4:
            code[5].operands[2].swizzle[1] = 2;
            break;
        case 5:
            code[6].operands[2].swizzle[1] = 0;
            break;
        case 6:
            code[7].operands[1].swizzle[0] = 2;
            break;
        case 7:
            code[7].operands[2].swizzle[2] = 1;
            break;
        case 8:
            code[5].operands[1].swizzle[0] = (uint8_t)((weight_lane + 1) % 4);
            break;
        case 9:
            code[4].operands[1].swizzle[0] = (uint8_t)((weight_lane + 1) % 4);
            break;
        case 10:
            code[4].operands[2].min_precision = 1;
            break;
        case 11:
            code[3].operands[0].destination_mask = 112;
            break;
    }
    return response_case(code,
        9,
        3,
        4,
        -1,
        mutation == 0 && weight_lane != other_lane,
        true,
        mutation == 12 ? 6 : -1,
        model);
}

static int check_rgb_response(unsigned alpha_lane,
    unsigned weight_lane,
    unsigned coefficient_lane,
    unsigned model,
    int mutation) {
    USILInstruction code[10] = {0};
    for (int index = 0; index < 4; ++index) {
        code[index] = move(index, 240, index);
    }
    DXBCOperand negative = operand(OPERAND_TYPE_TEMP, 1, 0);
    uint32_t negate_token = 0x41u;
    negative.has_neg = true;
    negative.extended_token_count = 1;
    negative.extended_tokens = &negate_token;
    DXBCOperand coefficient = buffer(3);
    coefficient.swizzle_mode = 2;
    for (unsigned lane = 0; lane < 4; ++lane) {
        coefficient.swizzle[lane] = (uint8_t)coefficient_lane;
    }
    const DXBCOperand rgb = operand(OPERAND_TYPE_TEMP, 1, 112);
    code[4] = arithmetic(USIL_OP_MAD, rgb, negative, coefficient);
    code[4].operand_count = 4;
    code[4].operands[3] = scalar(OPERAND_TYPE_TEMP, 0, alpha_lane);
    code[5] = arithmetic(USIL_OP_MUL, rgb, operand(OPERAND_TYPE_TEMP, 1, 0), buffer(1));
    DXBCOperand alpha_uniform = buffer(1);
    alpha_uniform.swizzle_mode = 2;
    for (unsigned lane = 0; lane < 4; ++lane) {
        alpha_uniform.swizzle[lane] = 3;
    }
    code[6] = arithmetic(USIL_OP_MUL,
        operand(OPERAND_TYPE_TEMP, 0, 16u << alpha_lane),
        scalar(OPERAND_TYPE_TEMP, 3, weight_lane),
        alpha_uniform);
    code[7] = arithmetic(
        USIL_OP_MUL, rgb, operand(OPERAND_TYPE_TEMP, 2, 0), operand(OPERAND_TYPE_TEMP, 1, 0));
    code[8] = arithmetic(USIL_OP_MAD,
        operand(OPERAND_TYPE_TEMP, 0, 240u ^ (16u << alpha_lane)),
        operand(OPERAND_TYPE_TEMP, 1, 0),
        scalar(OPERAND_TYPE_TEMP, 0, alpha_lane));
    code[8].operand_count = 4;
    code[8].operands[3] = operand(OPERAND_TYPE_TEMP, 0, 0);
    unsigned component = 0;
    unsigned first_lane = alpha_lane == 0 ? 1 : 0;
    for (unsigned lane = 0; lane < 4; ++lane) {
        if (lane != alpha_lane) {
            code[8].operands[1].swizzle[lane] = (uint8_t)component++;
        }
    }
    if (mutation == 28) {
        code[6].operands[0] = operand(OPERAND_TYPE_TEMP, 1, 16u << alpha_lane);
        code[8].operands[2] = scalar(OPERAND_TYPE_TEMP, 1, alpha_lane);
    }
    code[9].opcode = USIL_OP_RET;
    switch (mutation) {
        case 1:
            code[4].operands[1].has_neg = false;
            code[4].operands[1].extended_token_count = 0;
            code[4].operands[1].extended_tokens = NULL;
            break;
        case 2:
            code[4].precise_mask = 1;
            break;
        case 3:
            code[7].saturate = true;
            break;
        case 4:
            code[4].operands[2].min_precision = 1;
            break;
        case 5:
            code[5].operands[2].swizzle[1] = 0;
            break;
        case 6:
            code[6].operands[2].index_values[1] = 2;
            code[6].operands[2].rel_offset0 = 2;
            break;
        case 7:
            code[6].operands[2].swizzle[0] = 2;
            break;
        case 8:
            code[7].operands[1].type = OPERAND_TYPE_INPUT;
            break;
        case 9:
            code[7].operands[2].swizzle[1] = 2;
            break;
        case 10:
            code[8].operands[1].swizzle[first_lane] = 2;
            break;
        case 11:
            code[8].operands[2].swizzle[0] = (uint8_t)((alpha_lane + 1) % 4);
            break;
        case 12:
            code[8].operands[3].swizzle[first_lane] = (uint8_t)((first_lane + 1) % 4);
            break;
        case 13:
            code[4].operands[3].swizzle[0] = (uint8_t)((alpha_lane + 1) % 4);
            break;
        case 14:
            code[4].operands[0] = operand(OPERAND_TYPE_TEMP, 2, 112);
            break;
        case 20:
            code[7].operands[1] = operand(OPERAND_TYPE_TEMP, 1, 0);
            break;
        case 21:
            code[6].operands[1].type = OPERAND_TYPE_INPUT;
            break;
        case 22:
            code[8].operands[0].destination_mask = 240;
            break;
        case 23:
            code[4].operands[1].type = OPERAND_TYPE_INPUT;
            break;
        case 24:
            code[4].operands[3] = scalar(OPERAND_TYPE_TEMP, 2, alpha_lane);
            break;
        case 25:
            code[4].operands[3].type = OPERAND_TYPE_INPUT;
            break;
        case 26:
            code[8].operands[3].type = OPERAND_TYPE_INPUT;
            break;
        case 29:
            code[4].operands[1].swizzle[0] = 1;
            code[4].operands[1].swizzle[1] = 2;
            code[4].operands[1].swizzle[2] = 3;
            break;
        case 30:
            code[8].operands[0].register_index = 3;
            code[8].operands[0].index_values[0] = 3;
            code[8].operands[3] = operand(OPERAND_TYPE_TEMP, 3, 0);
            break;
        case 31:
            code[8].operands[0].destination_mask = 112;
            code[8].operands[1] = operand(OPERAND_TYPE_TEMP, 1, 0);
            break;
        case 32:
            code[4].operands[3] = scalar(OPERAND_TYPE_TEMP, 1, 0);
            break;
        case 33:
            code[4].operands[1].swizzle[1] = 0;
            break;
        case 34:
            code[4].operands[3] = operand(OPERAND_TYPE_TEMP, 0, 0);
            break;
        case 35:
            code[8].operands[0].destination_mask = 48;
            break;
        case 36:
            code[4].operands[2].swizzle_mode = 1;
            for (unsigned lane = 0; lane < 4; ++lane) {
                code[4].operands[2].swizzle[lane] = (uint8_t)lane;
            }
            break;
    }
    return response_case(code,
        10,
        4,
        7,
        -1,
        mutation == 0 || mutation == 13 || mutation == 24 || (mutation == 28 && alpha_lane == 3) ||
            (mutation >= 29 && mutation <= 32),
        mutation != 27,
        mutation >= 15 && mutation <= 19 ? mutation - 11 : -1,
        model);
}

static int check_blended_alpha(unsigned first_coefficient_lane,
    unsigned second_coefficient_lane,
    unsigned excluded_output_lane,
    unsigned model,
    int mutation) {
    USILInstruction code[10] = {0};
    for (int index = 0; index < 4; ++index) {
        code[index] = move(index, 240, index);
    }
    DXBCOperand first_coefficient = buffer(3);
    DXBCOperand second_coefficient = buffer(3);
    first_coefficient.swizzle_mode = second_coefficient.swizzle_mode = 2;
    for (unsigned lane = 0; lane < 4; ++lane) {
        first_coefficient.swizzle[lane] = (uint8_t)first_coefficient_lane;
        second_coefficient.swizzle[lane] = (uint8_t)second_coefficient_lane;
    }
    const DXBCOperand color = operand(OPERAND_TYPE_TEMP, 1, 112);
    const DXBCOperand color_source = operand(OPERAND_TYPE_TEMP, 1, 0);
    const DXBCOperand intermediate = operand(OPERAND_TYPE_TEMP, 2, 112);
    const DXBCOperand intermediate_source = operand(OPERAND_TYPE_TEMP, 2, 0);
    code[4] = arithmetic(USIL_OP_MAD, color, first_coefficient, intermediate_source);
    code[4].operand_count = 4;
    code[4].operands[3] = color_source;
    code[5] = arithmetic(USIL_OP_MAD, intermediate, color_source, operand(OPERAND_TYPE_TEMP, 3, 0));
    code[5].operand_count = 4;
    uint32_t negate_token = 0x41u;
    code[5].operands[3] = color_source;
    code[5].operands[3].has_neg = true;
    code[5].operands[3].extended_token_count = 1;
    code[5].operands[3].extended_tokens = &negate_token;
    code[6] = arithmetic(USIL_OP_MAD, color, second_coefficient, intermediate_source);
    code[6].operand_count = 4;
    code[6].operands[3] = color_source;
    code[7] = arithmetic(USIL_OP_MUL,
        operand(OPERAND_TYPE_TEMP, 1, 128),
        scalar(OPERAND_TYPE_TEMP, 3, 3),
        scalar(OPERAND_TYPE_TEMP, 1, 3));
    code[8] = arithmetic(USIL_OP_MAD,
        operand(OPERAND_TYPE_TEMP, 0, 240u ^ (16u << excluded_output_lane)),
        scalar(OPERAND_TYPE_TEMP, 1, 3),
        color_source);
    code[8].operand_count = 4;
    code[8].operands[3] = operand(OPERAND_TYPE_TEMP, 0, 0);
    unsigned component = 0;
    const unsigned first_lane = excluded_output_lane == 0 ? 1 : 0;
    for (unsigned lane = 0; lane < 4; ++lane) {
        if (lane != excluded_output_lane) {
            code[8].operands[2].swizzle[lane] = (uint8_t)component++;
        }
    }
    code[9].opcode = USIL_OP_RET;
    switch (mutation) {
        case 1:
            code[4].operands[1].index_values[1] = 4;
            break;
        case 2:
            code[6].operands[1].index_values[1] = 4;
            code[6].operands[1].rel_offset0 = 4;
            break;
        case 3:
            code[6].operands[1].swizzle[0] = (uint8_t)first_coefficient_lane;
            break;
        case 4:
            code[5].operands[3].has_neg = false;
            code[5].operands[3].extended_token_count = 0;
            code[5].operands[3].extended_tokens = NULL;
            break;
        case 5:
            code[5].operands[3].register_index = 0;
            code[5].operands[3].index_values[0] = 0;
            break;
        case 6:
            code[5].operands[1].swizzle[1] = 2;
            break;
        case 7:
            code[6].operands[3].swizzle[1] = 2;
            break;
        case 8:
            code[6].operands[2].swizzle[1] = 2;
            break;
        case 9:
            code[7].operands[1].swizzle[0] = 2;
            break;
        case 10:
            code[7].operands[2] = scalar(OPERAND_TYPE_TEMP, 2, 3);
            break;
        case 11:
            code[7].operands[0].destination_mask = 16;
            break;
        case 12:
            code[8].operands[1].swizzle[0] = 2;
            break;
        case 13:
            code[8].operands[2].swizzle[first_lane] = 2;
            break;
        case 14:
            code[8].operands[3].swizzle[first_lane] = (uint8_t)((first_lane + 1) % 4);
            break;
        case 15:
            code[4].precise_mask = 1;
            break;
        case 16:
            code[7].saturate = true;
            break;
        case 17:
            code[5].saturate = true;
            break;
        case 18:
            code[6].operands[1].min_precision = 1;
            break;
        case 25:
            code[5].operands[2].type = OPERAND_TYPE_INPUT;
            break;
        case 26:
            code[4].operands[3].type = OPERAND_TYPE_INPUT;
            break;
        case 27:
            code[8].operands[0].destination_mask = 48;
            break;
        case 28:
            code[5].operands[2] = intermediate_source;
            code[7].operands[1] = scalar(OPERAND_TYPE_TEMP, 2, 3);
            break;
        case 29:
            code[4].operands[2].type = OPERAND_TYPE_INPUT;
            break;
        case 30:
            code[4].operands[2].swizzle[1] = 2;
            break;
    }
    return response_case(code,
        10,
        4,
        7,
        -1,
        mutation == 0 && first_coefficient_lane != second_coefficient_lane,
        mutation != 24,
        mutation >= 19 && mutation <= 23 ? mutation - 15 : -1,
        model);
}

static int check_complement_fence(uint32_t coefficient_bits,
    unsigned complement_lane,
    unsigned weight_lane,
    bool shared_register,
    unsigned model,
    int mutation) {
    USILInstruction code[8] = {0};
    code[0] = move(0, 240, 0);
    code[1] = move(1, 240, 1);
    DXBCOperand mask = one();
    DXBCOperand literal = one();
    for (unsigned lane = 0; lane < 4; ++lane) {
        mask.imm_values[lane] = mask.immediate_words[lane] = UINT32_C(0x7fffffff);
        literal.imm_values[lane] = literal.immediate_words[lane] = coefficient_bits;
    }
    code[2] = arithmetic(USIL_OP_AND,
        operand(OPERAND_TYPE_TEMP, 0, 16u << weight_lane),
        scalar(OPERAND_TYPE_INPUT, 0, weight_lane),
        mask);
    DXBCOperand coefficient = buffer(1);
    coefficient.swizzle_mode = 2;
    uint32_t negate_token = 0x41u;
    coefficient.has_neg = true;
    coefficient.extended_token_count = 1;
    coefficient.extended_tokens = &negate_token;
    for (unsigned lane = 0; lane < 4; ++lane) {
        coefficient.swizzle[lane] = 2;
    }
    const DXBCOperand complement = operand(OPERAND_TYPE_TEMP, 1, 16u << complement_lane);
    code[3] = arithmetic(USIL_OP_MAD, complement, coefficient, literal);
    code[3].operand_count = 4;
    code[3].operands[3] = literal;
    DXBCOperand negative = scalar(OPERAND_TYPE_TEMP, 1, complement_lane);
    negative.has_neg = true;
    negative.extended_token_count = 1;
    negative.extended_tokens = &negate_token;
    code[4] = arithmetic(USIL_OP_ADD, complement, negative, one());
    const int weight_reg = shared_register ? 1 : 0;
    code[5] = arithmetic(USIL_OP_ADD,
        operand(OPERAND_TYPE_TEMP, weight_reg, 16u << weight_lane),
        scalar(OPERAND_TYPE_TEMP, weight_reg, weight_lane),
        scalar(OPERAND_TYPE_TEMP, 1, complement_lane));
    code[5].saturate = true;
    code[6] = arithmetic(USIL_OP_MOV,
        operand(OPERAND_TYPE_OUTPUT, 0, 240),
        scalar(OPERAND_TYPE_TEMP, weight_reg, weight_lane),
        (DXBCOperand){0});
    code[6].operand_count = 2;
    code[7].opcode = USIL_OP_RET;
    switch (mutation) {
        case 4:
            code[3].operands[3].imm_values[complement_lane] ^= 1u;
            code[3].operands[3].immediate_words[complement_lane] ^= 1u;
            break;
        case 5:
            code[4].operands[2].imm_values[complement_lane] ^= 1u;
            code[4].operands[2].immediate_words[complement_lane] ^= 1u;
            break;
        case 6:
        case 7: {
            DXBCOperand *value = &code[mutation == 6 ? 3 : 4].operands[1];
            value->has_neg = false;
            value->extended_token_count = 0;
            value->extended_tokens = NULL;
            break;
        }
        case 8:
            code[5].saturate = false;
            break;
        case 9:
            code[3].precise_mask = 1;
            break;
        case 10:
            code[5].precise_mask = 1;
            break;
        case 11:
            code[4].precise_mask = 1;
            break;
        case 13:
            code[3].operands[1].min_precision = 1;
            break;
        case 14:
            code[5].operands[2].swizzle[0] = (uint8_t)((complement_lane + 1) % 4);
            break;
        case 15:
            code[4].operands[1].swizzle[0] = (uint8_t)((complement_lane + 1) % 4);
            break;
        case 16:
            code[5].operands[1].swizzle[0] = (uint8_t)((weight_lane + 1) % 4);
            break;
        case 17:
            code[5].operands[0].destination_mask = (uint8_t)(16 << ((weight_lane + 1) % 4));
            break;
        case 27:
            code[5].operands[1].has_abs = true;
            break;
        case 30:
            code[3].operands[3].immediate_words[complement_lane] ^= 1u;
            break;
    }
    USILProgram program = {.instructions = code,
        .instruction_count = 8,
        .instruction_alloc = 8,
        .temp_count = 2,
        .program_type = DXBC_PROGRAM_TYPE_PIXEL,
        .shader_model_major = (uint8_t)model,
        .has_stage_contract = true,
        .has_parsed_signature_authority = true};
    snprintf(program.shader_type_model, sizeof(program.shader_type_model), "ps_%u_0", model);
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    CHECK(ctx);
    int owners[8];
    for (unsigned index = 0; index < 8; ++index) {
        owners[index] = -1;
    }
    bool integers[2][4] = {{false}};
    bool conversions[2][4] = {{false}};
    bool deferred[2][4] = {{false}};
    bool redirects[2][4] = {{false}};
    ctx->has_int_temp = integers;
    ctx->has_ftoi_temp = conversions;
    ctx->has_deferred_float = deferred;
    ctx->has_write_redirect = redirects;
    ctx->compiler_model.claim_owner = owners;
    ctx->use_uint_temps = mutation != 1;
    if (mutation == 2) {
        ctx->emit_mode = HLSL_EMIT_MODE_READABLE;
    }
    if (mutation == 3) {
        program.has_parsed_signature_authority = false;
    }
    if (mutation == 12) {
        code[3].operands[1].index_values[1] = 2;
    }
    if (mutation == 18) {
        code[5].operands[0].type = OPERAND_TYPE_OUTPUT;
    }
    if (mutation == 19) {
        integers[1][complement_lane] = true;
    }
    if (mutation == 20) {
        conversions[1][complement_lane] = true;
    }
    if (mutation == 21) {
        deferred[1][complement_lane] = true;
    }
    if (mutation == 22) {
        redirects[1][complement_lane] = true;
    }
    if (mutation == 23) {
        ctx->has_write_redirect = NULL;
    }
    if (mutation >= 24 && mutation <= 26) {
        owners[mutation - 21] = 0;
    }
    if (mutation == 28) {
        ctx->skip_instruction[4] = true;
    }
    if (mutation == 29) {
        ctx->skip_instruction[5] = true;
    }
    if (mutation == 31) {
        code[4].operands[2].immediate_word_count = 3;
    }
    const bool accepted = mutation == 0 && (!shared_register || complement_lane != weight_lane);
    CHECK(hlsl_response_fences_saturated_complement(ctx, 4) == accepted);
    CHECK(!hlsl_response_fences_saturated_complement(ctx, -1));
    CHECK(!hlsl_response_fences_saturated_complement(ctx, 8));
    CHECK(!hlsl_response_fences_saturated_complement(NULL, 4));
    test_hlsl_analysis_destroy(ctx);
    if (accepted && !shared_register && complement_lane == 0 && weight_lane == 1 &&
        coefficient_bits == UINT32_C(0x3e800000)) {
        DXBCSignatureElement inputs[2] = {0};
        for (unsigned index = 0; index < 2; ++index) {
            snprintf(inputs[index].semantic_name, sizeof(inputs[index].semantic_name), "TEXCOORD");
            inputs[index].semantic_index = inputs[index].register_id = index;
            inputs[index].component_type = 3;
            inputs[index].mask = inputs[index].rw_mask = 15;
            inputs[index].interpolation_mode = 2;
        }
        DXBCSignatureElement output = {.component_type = 3, .mask = 15, .system_value = 64};
        snprintf(output.semantic_name, sizeof(output.semantic_name), "SV_Target");
        USILSignatureDeclaration declarations[3] = {{0}};
        for (unsigned index = 0; index < 3; ++index) {
            const bool input = index < 2;
            declarations[index].kind =
                input ? USIL_SIGNATURE_DECL_INPUT_PS : USIL_SIGNATURE_DECL_OUTPUT;
            declarations[index].operand_type = input ? OPERAND_TYPE_INPUT : OPERAND_TYPE_OUTPUT;
            declarations[index].source_instruction_index = index;
            declarations[index].has_signature_register = true;
            declarations[index].register_id = input ? index : 0;
            declarations[index].mask = 15;
            declarations[index].has_interpolation = input;
            declarations[index].interpolation_mode = input ? 2 : 0;
        }
        USILConstantBuffer constant_buffer = {.reg_idx = 0, .size = 2};
        program.inputs = inputs;
        program.input_count = program.input_alloc = 2;
        program.outputs = &output;
        program.output_count = program.output_alloc = 1;
        program.signature_declarations = declarations;
        program.signature_declaration_count = program.signature_declaration_alloc = 3;
        program.cbuffers = &constant_buffer;
        program.cbuffer_count = program.cbuffer_alloc = 1;
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        StringBuilder source;
        sb_init(&source);
        HLSLEmitDiagnostic diagnostic;
        const bool emitted = hlsl_emit_with_options_diagnostic(
            &program, &source, NULL, NULL, NULL, &options, &diagnostic);
        if (!emitted) {
            fprintf(stderr,
                "Complement emission: %s / %s at %d\n",
                hlsl_emit_phase_name(diagnostic.phase),
                hlsl_emit_reason_name(diagnostic.reason),
                diagnostic.instruction_index);
        }
        CHECK(emitted);
        CHECK(strstr(source.buf, "[branch] if ((r1.x & ~r1.x) != 0u)"));
        sb_free(&source);
    }
    return 0;
}

typedef enum { SAMPLED_BIAS, UNIFORM_BIAS, COMBINED_SAMPLES, COMBINED_UNIFORM } SampledColorCase;

typedef struct {
    const char *fixture_name;
    int instruction_count;
    int temp_count;
    int chain_count;
    int product;
    int sum;
    int bias;
} SampledColorLayout;

static int check_sampled_color(unsigned model, SampledColorCase kind, int mutation) {
    static const SampledColorLayout layouts[] = {[SAMPLED_BIAS] = {.fixture_name = "color",
                                                     .instruction_count = 7,
                                                     .temp_count = 2,
                                                     .chain_count = 5,
                                                     .product = 1,
                                                     .sum = 4,
                                                     .bias = 3},
        [UNIFORM_BIAS] = {.fixture_name = "uniform",
            .instruction_count = 6,
            .temp_count = 1,
            .chain_count = 3,
            .product = 1,
            .sum = 2,
            .bias = 1},
        [COMBINED_SAMPLES] = {.fixture_name = "combined",
            .instruction_count = 8,
            .temp_count = 2,
            .chain_count = 6,
            .product = 4,
            .sum = 5,
            .bias = 3},
        [COMBINED_UNIFORM] = {.fixture_name = "combined_uniform",
            .instruction_count = 8,
            .temp_count = 2,
            .chain_count = 5,
            .product = 3,
            .sum = 4,
            .bias = 3}};
    CHECK((unsigned)kind < sizeof(layouts) / sizeof(*layouts));
    const SampledColorLayout *layout = layouts + kind;
    const bool uniform = kind == UNIFORM_BIAS || kind == COMBINED_UNIFORM;
    char path[1024];
    const int length = snprintf(path,
        sizeof(path),
        "%s/compiler_sampled_%s_sm%u.dxbc.b64",
        DXBC_FRAGMENT_GRAPH_FIXTURE_DIR,
        layout->fixture_name,
        model);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    HLSLAnalysisFixture fixture = {0};
    CHECK(test_hlsl_analysis_fixture_load(path, &fixture));
    CHECK(fixture.program.instruction_count == layout->instruction_count);
    CHECK(fixture.program.temp_count == layout->temp_count);
    const int chain_count = layout->chain_count;
    const int selected = layout->product;
    const int sum = layout->sum;
    const int bias_product = layout->bias;
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&fixture.program);
    CHECK(ctx);
    int owners[8];
    for (unsigned index = 0; index < 8; ++index) {
        owners[index] = -1;
    }
    bool integers[2][4] = {{false}};
    bool conversions[2][4] = {{false}};
    bool deferred[2][4] = {{false}};
    bool redirects[2][4] = {{false}};
    ctx->has_int_temp = integers;
    ctx->has_ftoi_temp = conversions;
    ctx->has_deferred_float = deferred;
    ctx->has_write_redirect = redirects;
    ctx->compiler_model.claim_owner = owners;
    USILInstruction *code = fixture.program.instructions;
    if (mutation >= 1 && mutation <= 5) {
        code[(mutation - 1) % chain_count].saturate = true;
    } else if (mutation >= 6 && mutation <= 10) {
        code[(mutation - 6) % chain_count].precise_mask = 1;
    } else if (mutation >= 11 && mutation <= 15) {
        owners[(mutation - 11) % chain_count] = 0;
    } else if (mutation >= 16 && mutation <= 20) {
        ctx->skip_instruction[(mutation - 16) % chain_count] = true;
    }
    switch (mutation) {
        case 21:
            code[selected].operands[2].type = OPERAND_TYPE_INPUT;
            break;
        case 22:
            if (uniform) {
                code[sum].operands[3].index_values[1] = 1;
            } else {
                code[bias_product].operands[2].imm_values[1] ^= 1u;
                code[bias_product].operands[2].immediate_words[1] ^= 1u;
            }
            break;
        case 23:
            code[selected].operands[2].immediate_word_count = 3;
            break;
        case 24:
            code[selected].operands[1].swizzle[0] = 1;
            break;
        case 25:
            code[sum].operands[1].swizzle[1] = 2;
            break;
        case 26:
            code[0].operands[0].destination_mask = 48;
            break;
        case 27:
            code[sum].operands[0].type = uniform ? OPERAND_TYPE_OUTPUT : OPERAND_TYPE_TEMP;
            break;
        case 28:
            code[selected].operands[2].has_abs = true;
            break;
        case 29:
            ctx->use_uint_temps = true;
            break;
        case 30:
            ctx->emit_mode = HLSL_EMIT_MODE_READABLE;
            break;
        case 31:
            fixture.program.has_parsed_signature_authority = false;
            break;
        case 32:
            ctx->has_write_redirect = NULL;
            break;
        case 33:
            integers[0][1] = true;
            break;
        case 34:
            deferred[0][1] = true;
            break;
        case 35:
            redirects[0][1] = true;
            break;
        case 36:
            conversions[0][1] = true;
            break;
        case 37:
            code[0].opcode = USIL_OP_LD;
            break;
        case 38:
            code[sum].operands[2].type = OPERAND_TYPE_OUTPUT;
            break;
        case 39:
            code[sum].operands[0].index_values[0] = 1;
            break;
        case 40:
            code[bias_product].operands[2].imm_value_count = 5;
            break;
        case 41:
            code[sum].operands[3].swizzle[2] = 4;
            break;
        case 42:
            ctx->cfg.instruction_block[2] = -1;
            break;
        case 43:
            code[2].operands[1].swizzle[0] = 1;
            break;
        case 44:
            code[2].operands[2].swizzle[1] = 2;
            break;
        case 45:
            code[3].operands[1].swizzle[2] = 0;
            break;
        case 46:
            code[sum].saturate = true;
            break;
        case 47:
            code[sum].precise_mask = 1;
            break;
        case 48:
            owners[sum] = 0;
            break;
        case 49:
            ctx->skip_instruction[sum] = true;
            break;
    }
    const bool accepted = hlsl_response_fences_sampled_color(ctx, selected);
    if (accepted != (mutation == 0)) {
        fprintf(stderr,
            "Sampled color SM%u kind=%d mutation %d: accepted=%d\n",
            model,
            kind,
            mutation,
            accepted);
    }
    CHECK(accepted == (mutation == 0));
    CHECK(!hlsl_response_fences_sampled_color(ctx, -1));
    CHECK(!hlsl_response_fences_sampled_color(ctx, 0));
    CHECK(!hlsl_response_fences_sampled_color(ctx, fixture.program.instruction_count));
    CHECK(!hlsl_response_fences_sampled_color(NULL, 1));
    test_hlsl_analysis_destroy(ctx);
    if (mutation == 0) {
        HLSLEmitOptions options = HLSL_EMIT_RECOMPILE_OPTIONS_INIT;
        StringBuilder source;
        sb_init(&source);
        CHECK(hlsl_emit_with_options(&fixture.program, &source, NULL, NULL, NULL, &options));
        CHECK(strstr(source.buf, "[branch] if (any((asuint(r0.xyz) & ~asuint(r0.xyz)) != 0u))"));
        sb_free(&source);
    }
    test_hlsl_analysis_fixture_dispose(&fixture);
    return 0;
}

static DXBCOperand fog_buffer(int row, unsigned lane) {
    DXBCOperand result = buffer(row);
    result.swizzle_mode = 2;
    for (unsigned component = 0; component < 4; ++component) {
        result.swizzle[component] = (uint8_t)lane;
    }
    return result;
}

typedef enum {
    FOG_LINEAR_RESPONSE,
    FOG_EXP_RESPONSE,
    FOG_EXP2_RESPONSE,
    FOG_EXP2_UNCLAMPED_RESPONSE
} FogResponse;

static int check_retained_fog_product(
    unsigned model, unsigned lane, int gap, FogResponse response, int mutation) {
    enum { CAPACITY = 64, PRODUCT = 5 };
    USILInstruction code[CAPACITY] = {0};
    for (int reg = 0; reg < 4; ++reg) {
        code[reg] = move(reg, 240, reg % 2);
    }
    DXBCOperand zero = one();
    for (unsigned component = 0; component < 4; ++component) {
        zero.imm_values[component] = zero.immediate_words[component] = 0;
    }
    code[4] = arithmetic(
        USIL_OP_MAX, operand(OPERAND_TYPE_TEMP, 2, 112), operand(OPERAND_TYPE_TEMP, 2, 0), zero);
    code[PRODUCT] = arithmetic(USIL_OP_MUL,
        operand(OPERAND_TYPE_TEMP, 0, 112),
        operand(OPERAND_TYPE_TEMP, 1, 0),
        operand(OPERAND_TYPE_TEMP, 0, 0));
    const int blend = response == FOG_LINEAR_RESPONSE ? 5 : response == FOG_EXP2_RESPONSE ? 8 : 7;
    const int exponential = response == FOG_EXP_RESPONSE ? 5 : 6;
    const int padding = mutation == 83 ? 39 - blend : gap == 33 ? 38 - blend : gap;
    for (int index = 0; index < padding; ++index) {
        code[6 + index] = move(5, 16, index % 2);
    }
    const int first = 7 + padding;
    code[first - 1] = arithmetic(USIL_OP_MAD,
        operand(OPERAND_TYPE_TEMP, 3, 112),
        operand(OPERAND_TYPE_TEMP, 1, 0),
        scalar(OPERAND_TYPE_INPUT, 1, 3));
    code[first - 1].operand_count = 4;
    code[first - 1].operands[3] = operand(OPERAND_TYPE_TEMP, 2, 0);
    const DXBCOperand weight = scalar(OPERAND_TYPE_TEMP, 4, lane);
    const DXBCOperand destination = operand(OPERAND_TYPE_TEMP, 4, 16u << lane);
    code[first] =
        arithmetic(USIL_OP_DIV, destination, scalar(OPERAND_TYPE_INPUT, 0, 2), fog_buffer(3, 0));
    DXBCOperand negative = weight;
    uint32_t negate_token = 0x41;
    negative.has_neg = true;
    negative.extended_token_count = 1;
    negative.extended_tokens = &negate_token;
    code[first + 1] = arithmetic(USIL_OP_ADD, destination, negative, one());
    code[first + 2] = arithmetic(USIL_OP_MUL, destination, weight, fog_buffer(3, 3));
    code[first + 3] = arithmetic(USIL_OP_MAX, destination, weight, zero);
    code[first + 4] = arithmetic(USIL_OP_MAD, destination, weight, fog_buffer(1, 1));
    code[first + 4].operand_count = 4;
    code[first + 4].operands[3] = fog_buffer(1, 2);
    code[first + 4].saturate = true;
    if (response != FOG_LINEAR_RESPONSE) {
        code[first + 4] = arithmetic(USIL_OP_MUL, destination, weight, fog_buffer(1, 1));
        if (response >= FOG_EXP2_RESPONSE) {
            code[first + 5] = arithmetic(USIL_OP_MUL, destination, weight, negative);
        }
        code[first + exponential] = arithmetic(
            USIL_OP_EXP, destination, response == FOG_EXP_RESPONSE ? negative : weight, zero);
        code[first + exponential].operand_count = 2;
        if (response != FOG_EXP2_UNCLAMPED_RESPONSE) {
            code[first + blend - 1] = arithmetic(USIL_OP_MIN, destination, weight, one());
        }
    }
    code[first + blend] = arithmetic(
        USIL_OP_MAD, operand(OPERAND_TYPE_TEMP, 3, 112), weight, operand(OPERAND_TYPE_TEMP, 0, 0));
    code[first + blend].operand_count = 4;
    code[first + blend].operands[3] = operand(OPERAND_TYPE_TEMP, 3, 0);
    code[first + blend + 1] = arithmetic(
        USIL_OP_MOV, operand(OPERAND_TYPE_OUTPUT, 0, 112), operand(OPERAND_TYPE_TEMP, 3, 0), zero);
    code[first + blend + 1].operand_count = 2;
    code[first + blend + 2].opcode = USIL_OP_RET;
    const int count = first + blend + 3;
    const int critical[] = {
        4, PRODUCT, first - 1, first, first + 1, first + 2, first + 3, first + 4, first + blend};
    if (mutation >= 1 && mutation <= 9) {
        code[critical[mutation - 1]].precise_mask = 1;
    } else if (mutation >= 10 && mutation <= 18) {
        code[critical[mutation - 10]].saturate = !code[critical[mutation - 10]].saturate;
    } else if (mutation >= 46 && mutation <= 54) {
        code[critical[mutation - 46]].operands[0].min_precision = 1;
    }
    switch (mutation) {
        case 61:
            code[PRODUCT].operands[1].swizzle[0] = 1;
            break;
        case 62:
            code[PRODUCT].operands[2].swizzle[1] = 2;
            break;
        case 63:
            code[first - 1].operands[3] = operand(OPERAND_TYPE_TEMP, 1, 0);
            break;
        case 64:
            code[first + blend].operands[2] = operand(OPERAND_TYPE_TEMP, 1, 0);
            break;
        case 65:
            code[first + blend].operands[3] = operand(OPERAND_TYPE_TEMP, 2, 0);
            break;
        case 66:
            code[first + blend].operands[1] = scalar(OPERAND_TYPE_TEMP, 4, (lane + 1) % 4);
            break;
        case 67:
            code[first + 2].operands[2] = fog_buffer(2, 3);
            break;
        case 68:
            code[first + 2].operands[2] = fog_buffer(3, 0);
            break;
        case 69:
            if (response == FOG_LINEAR_RESPONSE) {
                code[first + 4].operands[3] = fog_buffer(2, 2);
            } else {
                code[first + 4].operands[2] = fog_buffer(7, 1);
            }
            break;
        case 70:
            if (response == FOG_LINEAR_RESPONSE) {
                code[first + 4].operands[3] = fog_buffer(1, 1);
            } else {
                code[first + 4].operands[2].min_precision = 1;
            }
            break;
        case 71:
            code[first + 1].operands[2] = zero;
            break;
        case 72:
            code[first + 3].operands[2] = one();
            break;
        case 73:
            code[first + 4].operands[1] = scalar(OPERAND_TYPE_TEMP, 4, (lane + 1) % 4);
            break;
        case 74:
            code[first + 1].operands[1].swizzle[0] = (uint8_t)((lane + 1) % 4);
            break;
        case 75:
            code[first + 2].operands[1] = scalar(OPERAND_TYPE_TEMP, 4, (lane + 1) % 4);
            break;
        case 76:
            code[first + 3].operands[1] = scalar(OPERAND_TYPE_TEMP, 4, (lane + 1) % 4);
            break;
        case 77:
            code[first].operands[1] = scalar(OPERAND_TYPE_TEMP, 1, 2);
            break;
        case 79:
            code[4].operands[2] = one();
            break;
        case 80:
            code[PRODUCT].operands[1] = operand(OPERAND_TYPE_TEMP, 0, 0);
            break;
        case 84:
            code[6] = move(0, 112, 0);
            break;
        case 86:
            code[first + exponential].precise_mask = 1;
            break;
        case 87:
            code[first + exponential].saturate = true;
            break;
        case 91:
            if (response == FOG_EXP2_UNCLAMPED_RESPONSE) {
                code[first + exponential].operands[1] = scalar(OPERAND_TYPE_TEMP, 3, lane);
            } else {
                code[first + blend - 1].operands[2] = zero;
            }
            break;
        case 92:
            for (unsigned component = 0; component < 4; ++component) {
                code[first + exponential].operands[1].swizzle[component] =
                    (uint8_t)((lane + 1) % 4);
            }
            break;
        case 93:
            code[first + exponential].operands[1] =
                response == FOG_EXP_RESPONSE ? weight : negative;
            break;
        case 95:
            code[first + 5].operands[2].swizzle[0] = (uint8_t)((lane + 1) % 4);
            break;
        case 96:
            code[first + 5].operands[2] = weight;
            break;
        case 97:
            code[first + 4].operands[2].index_values[1] ^= 1u;
            break;
    }
    USILConstantBuffer constant_buffer = {.reg_idx = 0, .size = 4};
    USILProgram program = {.instructions = code,
        .instruction_count = count,
        .instruction_alloc = count,
        .temp_count = 6,
        .program_type = DXBC_PROGRAM_TYPE_PIXEL,
        .shader_model_major = (uint8_t)model,
        .has_stage_contract = true,
        .has_parsed_signature_authority = true,
        .cbuffers = &constant_buffer,
        .cbuffer_count = 1,
        .cbuffer_alloc = 1};
    snprintf(program.shader_type_model, sizeof(program.shader_type_model), "ps_%u_0", model);
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    if (!ctx) {
        fprintf(stderr,
            "Fog analysis SM%u lane%u gap%d response%d mutation%d\n",
            model,
            lane,
            gap,
            response,
            mutation);
    }
    CHECK(ctx);
    int owners[CAPACITY];
    int saved[CAPACITY] = {0};
    for (int index = 0; index < CAPACITY; ++index) {
        owners[index] = -1;
    }
    ctx->compiler_model.claim_owner = owners;
    ctx->saved_mul_id = saved;
    ctx->use_uint_temps = true;
    if (mutation >= 19 && mutation <= 27) {
        owners[critical[mutation - 19]] = 0;
    } else if (mutation >= 28 && mutation <= 36) {
        ctx->skip_instruction[critical[mutation - 28]] = true;
    } else if (mutation >= 37 && mutation <= 45) {
        ctx->cfg.instruction_block[critical[mutation - 37]] = -1;
    }
    switch (mutation) {
        case 55:
            saved[PRODUCT] = 1;
            break;
        case 56:
            ctx->use_uint_temps = false;
            break;
        case 57:
            ctx->emit_mode = HLSL_EMIT_MODE_READABLE;
            break;
        case 58:
            program.has_stage_contract = false;
            break;
        case 59:
            program.has_parsed_signature_authority = false;
            break;
        case 60:
            program.shader_model_minor = 1;
            break;
        case 78:
            ctx->compiler_model.claim_owner = NULL;
            break;
        case 81:
            constant_buffer.dynamic_indexed = true;
            break;
        case 82:
            program.cbuffer_count = 0;
            break;
        case 85:
            --program.instruction_alloc;
            break;
        case 88:
            ctx->skip_instruction[first + exponential] = true;
            break;
        case 89:
            owners[first + exponential] = 0;
            break;
        case 90:
            ctx->cfg.instruction_block[first + exponential] = -1;
            break;
        case 94:
            code[first + exponential].operand_count = 3;
            break;
    }
    const bool accepted = hlsl_product_order_reverses_final_blend(ctx, PRODUCT);
    if (accepted != (mutation == 0)) {
        fprintf(stderr,
            "Fog SM%u lane%u gap%d response%d mutation%d accepted%d\n",
            model,
            lane,
            gap,
            response,
            mutation,
            accepted);
    }
    CHECK(accepted == (mutation == 0));
    test_hlsl_analysis_destroy(ctx);
    return 0;
}

int main(void) {
    static const int fog_gaps[] = {0, 11, 33};
    for (unsigned model = 4; model <= 5; ++model) {
        for (unsigned lane = 0; lane < 4; ++lane) {
            for (unsigned gap = 0; gap < sizeof(fog_gaps) / sizeof(*fog_gaps); ++gap) {
                for (FogResponse response = FOG_LINEAR_RESPONSE;
                    response <= FOG_EXP2_UNCLAMPED_RESPONSE;
                    ++response) {
                    const int last = response == FOG_LINEAR_RESPONSE ? 85
                                     : response == FOG_EXP_RESPONSE  ? 94
                                                                     : 97;
                    for (int mutation = 0; mutation <= last; ++mutation) {
                        CHECK(check_retained_fog_product(
                                  model, lane, fog_gaps[gap], response, mutation) == 0);
                    }
                }
            }
        }
    }
    /* Controlled fixtures use compile flags 32768 and strip flags 7. Wine and
     * Release wibo produce identical complete containers for both models. */
    for (unsigned model = 4; model <= 5; ++model) {
        for (int mutation = 0; mutation <= 42; ++mutation) {
            CHECK(check_sampled_color(model, SAMPLED_BIAS, mutation) == 0);
            CHECK(check_sampled_color(model, UNIFORM_BIAS, mutation) == 0);
        }
        for (int mutation = 0; mutation <= 49; ++mutation) {
            CHECK(check_sampled_color(model, COMBINED_SAMPLES, mutation) == 0);
            CHECK(check_sampled_color(model, COMBINED_UNIFORM, mutation) == 0);
        }
    }
    static const uint32_t coefficients[] = {
        UINT32_C(0x3e800000), UINT32_C(0x3f000000), UINT32_C(0x3fa00000)};
    for (unsigned model = 4; model <= 5; ++model) {
        for (unsigned coefficient = 0; coefficient < 3; ++coefficient) {
            for (unsigned complement = 0; complement < 4; ++complement) {
                for (unsigned weight = 0; weight < 4; ++weight) {
                    for (int shared = 0; shared < 2; ++shared) {
                        for (int mutation = 0; mutation < 32; ++mutation) {
                            CHECK(check_complement_fence(coefficients[coefficient],
                                      complement,
                                      weight,
                                      shared != 0,
                                      model,
                                      mutation) == 0);
                        }
                    }
                }
            }
        }
    }
    for (unsigned model = 4; model <= 5; ++model) {
        for (unsigned first = 0; first < 4; ++first) {
            for (unsigned second = 0; second < 4; ++second) {
                for (unsigned output_lane = 0; output_lane < 4; ++output_lane) {
                    for (int mutation = 0; mutation < 31; ++mutation) {
                        CHECK(
                            check_blended_alpha(first, second, output_lane, model, mutation) == 0);
                    }
                }
            }
        }
    }
    for (unsigned model = 4; model <= 5; ++model) {
        for (unsigned alpha = 0; alpha < 4; ++alpha) {
            for (unsigned weight = 0; weight < 4; ++weight) {
                for (unsigned coefficient = 0; coefficient < 4; ++coefficient) {
                    for (int mutation = 0; mutation < 37; ++mutation) {
                        CHECK(check_rgb_response(alpha, weight, coefficient, model, mutation) == 0);
                    }
                }
            }
        }
    }
    for (unsigned model = 4; model <= 5; ++model) {
        for (unsigned weight_lane = 0; weight_lane < 4; ++weight_lane) {
            for (unsigned other_lane = 0; other_lane < 4; ++other_lane) {
                for (int mutation = 0; mutation <= 12; ++mutation) {
                    CHECK(check_modulated_weight(weight_lane, other_lane, model, mutation) == 0);
                }
            }
        }
    }
    for (unsigned weight_lane = 0; weight_lane < 4; ++weight_lane) {
        for (int mutation = 0; mutation <= 12; ++mutation) {
            CHECK(check_masked_response(weight_lane, mutation) == 0);
        }
        for (unsigned response_lane = 0; response_lane < 4; ++response_lane) {
            for (int mutation = 0; mutation <= 12; ++mutation) {
                CHECK(check_scalar_response(weight_lane, response_lane, mutation) == 0);
            }
        }
    }
    for (unsigned first_lane = 0; first_lane < 4; ++first_lane) {
        for (unsigned scalar_lane = 0; scalar_lane < 4; ++scalar_lane) {
            for (int mutation = 0; mutation <= 21; ++mutation) {
                CHECK(check_case(first_lane, scalar_lane, mutation) == 0);
            }
        }
    }
    for (unsigned pair_lane = 0; pair_lane < 3; ++pair_lane) {
        for (unsigned scalar_lane = 0; scalar_lane < 4; ++scalar_lane) {
            for (int mutation = 0; mutation <= 14; ++mutation) {
                CHECK(check_branch(pair_lane, scalar_lane, mutation) == 0);
            }
        }
    }
    for (int mutation = 0; mutation <= 11; ++mutation) {
        CHECK(check_packed_orders(mutation) == 0);
    }
    return 0;
}
