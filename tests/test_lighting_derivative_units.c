// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #condition); return false; \
} } while (0)

enum { TEMPS = 6, CAPACITY = 16, DOT = 2, FIRST = 3, EXTENT = FIRST + 5 };

typedef struct {
    int reg;
    int lane;
} Lane;

static uint32_t negative_token = 65;
static uint32_t absolute_token = 129;

static DXBCOperand temporary(Lane lane, bool destination) {
    DXBCOperand result = {.type = OPERAND_TYPE_TEMP,
        .register_index = lane.reg,
        .register_index_dim = 1,
        .index_has_immediate = {true},
        .index_values = {(uint32_t)lane.reg},
        .destination_mask = (uint8_t)(destination ? 16 << lane.lane : 0),
        .swizzle_mode = 2};
    for (int component = 0; component < 4; ++component) {
        result.swizzle[component] = (uint8_t)lane.lane;
    }
    return result;
}

static DXBCOperand vector(int reg, int mask) {
    DXBCOperand result = temporary((Lane){reg, 0}, true);
    result.destination_mask = (uint8_t)mask;
    result.swizzle_mode = 1;
    for (int lane = 0; lane < 4; ++lane) {
        result.swizzle[lane] = (uint8_t)lane;
    }
    return result;
}

static DXBCOperand literal(uint32_t bits) {
    DXBCOperand result = {
        .type = OPERAND_TYPE_IMMEDIATE32, .imm_value_count = 4, .immediate_word_count = 4};
    for (int lane = 0; lane < 4; ++lane) {
        result.imm_values[lane] = result.immediate_words[lane] = bits;
    }
    return result;
}

static DXBCOperand modified(DXBCOperand operand, bool negative) {
    operand.has_neg = negative;
    operand.has_abs = !negative;
    operand.extended_token_count = 1;
    operand.extended_tokens = negative ? &negative_token : &absolute_token;
    return operand;
}

static USILInstruction binary(
    USILOpcode opcode, DXBCOperand destination, DXBCOperand a, DXBCOperand b) {
    USILInstruction result = {.opcode = opcode, .operand_count = 3};
    result.operands[0] = destination;
    result.operands[1] = a;
    result.operands[2] = b;
    return result;
}

static USILInstruction unary(USILOpcode opcode, DXBCOperand destination, DXBCOperand source) {
    USILInstruction result = binary(opcode, destination, source, (DXBCOperand){0});
    result.operand_count = 2;
    return result;
}

static int build_graph(USILInstruction code[CAPACITY],
    const Lane roles[3],
    bool separate_dot,
    int subtraction,
    unsigned order) {
    const Lane dot = separate_dot ? (Lane){3, 3} : roles[0];
    code[0] = unary(USIL_OP_MOV, vector(4, 112), literal(UINT32_C(0x3e800000)));
    code[1] = unary(USIL_OP_MOV, vector(5, 112), literal(UINT32_C(0x3f400000)));
    code[DOT] = binary(USIL_OP_DP3, temporary(dot, true), vector(4, 0), vector(5, 0));
    code[FIRST] = binary(USIL_OP_MAD,
        temporary(roles[0], true),
        temporary(dot, false),
        literal(UINT32_C(0x3f000000)));
    code[FIRST].operand_count = 4;
    code[FIRST].operands[3] = literal(UINT32_C(0x3f000000));
    code[FIRST + 1] =
        unary(USIL_OP_DERIV_RTX_COARSE, temporary(roles[1], true), temporary(roles[0], false));
    code[FIRST + 2] =
        unary(USIL_OP_DERIV_RTY_COARSE, temporary(roles[2], true), temporary(roles[0], false));
    code[FIRST + 3] = binary(USIL_OP_ADD,
        temporary(roles[1], true),
        modified(temporary(roles[order & 1 ? 1 : 2], false), false),
        modified(temporary(roles[order & 1 ? 2 : 1], false), false));
    const DXBCOperand lower[] = {
        modified(temporary(roles[1], false), true), literal(UINT32_C(0x3f200000))};
    code[FIRST + 4] = binary(USIL_OP_ADD,
        temporary(roles[2], true),
        lower[(order >> 1) & 1u],
        lower[1u ^ ((order >> 1) & 1u)]);
    const DXBCOperand upper[] = {temporary(roles[1], false), literal(UINT32_C(0x3f800000))};
    code[EXTENT] = binary(USIL_OP_ADD,
        temporary(roles[1], true),
        upper[(order >> 2) & 1u],
        upper[1u ^ ((order >> 2) & 1u)]);
    int next = EXTENT + 1;
    if (subtraction == 0) {
        const DXBCOperand pair =
            vector(roles[0].reg, (16 << roles[0].lane) | (16 << roles[1].lane));
        DXBCOperand source = pair;
        source.destination_mask = 0;
        const DXBCOperand inputs[] = {modified(temporary(roles[2], false), true), source};
        code[next++] =
            binary(USIL_OP_ADD, pair, inputs[(order >> 3) & 1u], inputs[1u ^ ((order >> 3) & 1u)]);
    } else {
        for (int step = 0; step < 2; ++step) {
            const int role = subtraction == 1 ? step : 1 - step;
            const DXBCOperand inputs[] = {
                modified(temporary(roles[2], false), true), temporary(roles[role], false)};
            code[next++] = binary(USIL_OP_ADD,
                temporary(roles[role], true),
                inputs[(order >> 3) & 1u],
                inputs[1u ^ ((order >> 3) & 1u)]);
        }
    }
    code[next++] = binary(USIL_OP_DIV,
        temporary(roles[1], true),
        literal(UINT32_C(0x3f800000)),
        temporary(roles[1], false));
    code[next] = binary(USIL_OP_MUL,
        temporary(roles[0], true),
        temporary(roles[(order >> 3) & 1u], false),
        temporary(roles[1u ^ ((order >> 3) & 1u)], false));
    code[next++].saturate = true;
    code[next++] = (USILInstruction){.opcode = USIL_OP_RET};
    return next;
}

static bool check_case(unsigned model,
    const Lane roles[3],
    bool separate_dot,
    int subtraction,
    unsigned order,
    int mutation) {
    USILInstruction code[CAPACITY] = {0};
    const int count = build_graph(code, roles, separate_dot, subtraction, order);
    const int reciprocal = count - 3;
    if (mutation == 1) {
        code[FIRST].operands[2] = literal(UINT32_C(0x3e800000));
    }
    if (mutation == 2) {
        code[FIRST].operands[3] = literal(UINT32_C(0x3e800000));
    }
    if (mutation >= 3 && mutation <= 6) {
        const uint32_t bits[] = {
            0, UINT32_C(0x3f800000), UINT32_C(0xbf000000), UINT32_C(0x7fc00001)};
        code[FIRST + 4].operands[1u ^ ((order >> 1) & 1u) ? 2 : 1] = literal(bits[mutation - 3]);
    }
    if (mutation == 7) {
        code[EXTENT].operands[((order >> 2) & 1u) ? 1 : 2] = literal(0);
    }
    if (mutation == 8) {
        code[reciprocal].operands[1] = literal(0);
    }
    if (mutation == 9) {
        code[count - 2].saturate = false;
    }
    if (mutation == 10) {
        code[FIRST + 1].opcode = USIL_OP_DERIV_RTX_FINE;
    }
    if (mutation == 11) {
        code[FIRST + 2].opcode = USIL_OP_DERIV_RTY_FINE;
    }
    if (mutation == 12) {
        code[DOT].opcode = USIL_OP_DP4;
    }
    if (mutation == 13) {
        code[DOT].operands[0].destination_mask |= 16
                                                  << ((code[DOT].operands[0].swizzle[0] + 1) % 4);
    }
    if (mutation == 14) {
        code[DOT].operands[1] = modified(code[DOT].operands[1], true);
    }
    if (mutation == 15) {
        code[FIRST].operands[1] = temporary((Lane){3, 2}, false);
    }
    if (mutation == 16) {
        code[FIRST + 1].operands[1] = temporary(roles[2], false);
    }
    if (mutation == 17) {
        code[FIRST + 2].operands[1] = temporary(roles[1], false);
    }
    if (mutation == 18) {
        code[FIRST + 3].operands[1] = code[FIRST + 3].operands[2];
    }
    if (mutation == 19) {
        code[reciprocal].operands[2] = temporary(roles[2], false);
    }
    if (mutation == 20) {
        code[count - 2].operands[1] = temporary(roles[2], false);
    }
    if (mutation == 21) {
        code[count - 2].operands[0] = temporary(roles[2], true);
    }
    USILProgram program = {.instructions = code,
        .instruction_count = count,
        .instruction_alloc = CAPACITY,
        .temp_count = TEMPS,
        .program_type = DXBC_PROGRAM_TYPE_PIXEL,
        .shader_model_major = (uint8_t)model,
        .has_stage_contract = true,
        .has_parsed_signature_authority = true};
    snprintf(program.shader_type_model, sizeof(program.shader_type_model), "ps_%u_0", model);
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    CHECK(ctx);
    int owners[CAPACITY];
    int saved[CAPACITY] = {0};
    bool integers[TEMPS][4] = {{false}};
    bool conversions[TEMPS][4] = {{false}};
    bool deferred[TEMPS][4] = {{false}};
    bool redirects[TEMPS][4] = {{false}};
    for (int index = 0; index < CAPACITY; ++index) {
        owners[index] = -1;
    }
    ctx->compiler_model.claim_owner = owners;
    ctx->saved_mul_id = saved;
    ctx->has_int_temp = integers;
    ctx->has_ftoi_temp = conversions;
    ctx->has_deferred_float = deferred;
    ctx->has_write_redirect = redirects;
    ctx->use_uint_temps = true;
    const int covered = count - DOT - 1;
    if (mutation >= 30 && mutation < 30 + covered) {
        owners[DOT + mutation - 30] = 0;
    }
    if (mutation >= 45 && mutation < 45 + covered) {
        ctx->skip_instruction[DOT + mutation - 45] = true;
    }
    if (mutation >= 60 && mutation < 60 + covered) {
        ctx->cfg.instruction_block[DOT + mutation - 60] = -1;
    }
    if (mutation >= 75 && mutation < 75 + covered) {
        saved[DOT + mutation - 75] = 1;
    }
    if (mutation >= 90 && mutation < 90 + covered) {
        code[DOT + mutation - 90].precise_mask = 1;
    }
    if (mutation >= 105 && mutation < 105 + covered) {
        code[DOT + mutation - 105].condition_test = DXBC_INSTRUCTION_TEST_NONZERO;
    }
    if (mutation >= 120 && mutation <= 131) {
        const int role = (mutation - 120) % 3;
        bool (*flags)[4] = mutation < 123   ? integers
                           : mutation < 126 ? conversions
                           : mutation < 129 ? deferred
                                            : redirects;
        flags[roles[role].reg][roles[role].lane] = true;
    }
    if (mutation == 132) {
        ctx->use_uint_temps = false;
    }
    if (mutation == 133) {
        ctx->emit_mode = HLSL_EMIT_MODE_READABLE;
    }
    if (mutation == 134) {
        program.has_stage_contract = false;
    }
    if (mutation == 135) {
        program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
    }
    if (mutation == 136) {
        ctx->compiler_model.claim_owner = NULL;
    }
    const bool accepted = hlsl_response_fences_layered_derivative(ctx, EXTENT);
    if (accepted != (mutation == 0)) {
        fprintf(stderr,
            "SM%u tail%d order%u mutation%d accepted%d\n",
            model,
            subtraction,
            order,
            mutation,
            accepted);
    }
    CHECK(accepted == (mutation == 0));
    CHECK(!hlsl_response_fences_layered_derivative(ctx, -1));
    CHECK(!hlsl_response_fences_layered_derivative(ctx, count));
    test_hlsl_analysis_destroy(ctx);
    return true;
}

int main(void) {
    /* Synthetic graphs test admission and rejection. Native complete-container
     * comparison remains independent of this manually supplied stage authority. */
    const Lane layouts[][3] = {{{0, 0}, {0, 1}, {0, 2}},
        {{0, 0}, {1, 2}, {2, 1}},
        {{0, 2}, {0, 0}, {1, 3}},
        {{1, 1}, {1, 2}, {1, 0}}};
    size_t cases = 0;
    for (unsigned model = 4; model <= 5; ++model) {
        for (size_t layout = 0; layout < sizeof(layouts) / sizeof(*layouts); ++layout) {
            for (int separate = 0; separate < 2; ++separate) {
                for (int subtraction = 0; subtraction < 3; ++subtraction) {
                    if (subtraction == 0 && layouts[layout][0].reg != layouts[layout][1].reg) {
                        continue;
                    }
                    for (unsigned order = 0; order < 16; ++order) {
                        if (!check_case(model, layouts[layout], separate, subtraction, order, 0)) {
                            return 1;
                        }
                        ++cases;
                    }
                    for (int mutation = 1; mutation <= 136; ++mutation) {
                        const int covered = subtraction ? 11 : 10;
                        if ((mutation >= 22 && mutation < 30) ||
                            (mutation >= 30 && mutation < 120 && (mutation - 30) % 15 >= covered)) {
                            continue;
                        }
                        if (!check_case(
                                model, layouts[layout], separate, subtraction, 0, mutation)) {
                            return 1;
                        }
                        ++cases;
                    }
                }
            }
        }
    }
    printf("lighting derivative cases: %zu\n", cases);
    return 0;
}
