// SPDX-License-Identifier: GPL-3.0-only

#include "test_hlsl_analysis_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #condition); return false; \
} } while (0)

enum { FIRST = 4, SPAN = 20, COUNT = 27, TEMPS = 6 };

typedef struct {
    int color;
    int second_color;
    int base;
    int blend;
    int work;
    int blend_mask;
    uint32_t alpha;
} Layout;

static uint32_t negate_token = 65;

static DXBCOperand value(DXBCOperandType type, int reg, int mask) {
    DXBCOperand result = {.type = type,
        .register_index = reg,
        .register_index_dim = 1,
        .index_has_immediate = {true},
        .index_values = {(uint32_t)reg},
        .destination_mask = mask,
        .swizzle_mode = 1,
        .swizzle = {0, 1, 2, 3}};
    return result;
}

static int component_at(int mask, unsigned ordinal) {
    for (int lane = 0; lane < 4; ++lane) {
        if (mask & (16 << lane)) {
            if (ordinal == 0) {
                return lane;
            }
            --ordinal;
        }
    }
    return -1;
}

static DXBCOperand vector(int reg, int use_mask, int producer_mask) {
    DXBCOperand result = value(OPERAND_TYPE_TEMP, reg, 0);
    unsigned ordinal = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (use_mask & (16 << lane)) {
            result.swizzle[lane] = (uint8_t)component_at(producer_mask, ordinal++);
        }
    }
    return result;
}

static DXBCOperand scalar(int reg, int lane) {
    DXBCOperand result = value(OPERAND_TYPE_TEMP, reg, 0);
    result.swizzle_mode = 2;
    for (int component = 0; component < 4; ++component) {
        result.swizzle[component] = (uint8_t)lane;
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

static DXBCOperand negative(DXBCOperand source) {
    source.has_neg = true;
    source.extended_token_count = 1;
    source.extended_tokens = &negate_token;
    return source;
}

static USILInstruction binary(
    USILOpcode opcode, DXBCOperand destination, DXBCOperand left, DXBCOperand right) {
    USILInstruction result = {.opcode = opcode, .operand_count = 3};
    result.operands[0] = destination;
    result.operands[1] = left;
    result.operands[2] = right;
    return result;
}

static USILInstruction mad(
    DXBCOperand destination, DXBCOperand left, DXBCOperand right, DXBCOperand addend) {
    USILInstruction result = binary(USIL_OP_MAD, destination, left, right);
    result.operand_count = 4;
    result.operands[3] = addend;
    return result;
}

static USILInstruction move(DXBCOperand destination, DXBCOperand source) {
    USILInstruction result = binary(USIL_OP_MOV, destination, source, (DXBCOperand){0});
    result.operand_count = 2;
    return result;
}

static USILInstruction sample(DXBCOperand destination, DXBCOperand uv, int resource, bool lod) {
    USILInstruction result = {
        .opcode = lod ? USIL_OP_SAMPLE_L : USIL_OP_SAMPLE, .operand_count = lod ? 5 : 4};
    result.operands[0] = destination;
    result.operands[1] = uv;
    result.operands[2] = value(OPERAND_TYPE_RESOURCE, resource, 0);
    result.operands[3] = value(OPERAND_TYPE_SAMPLER, 0, 0);
    result.operands[4] = literal(UINT32_C(0x3fa00000));
    snprintf(result.resource_dimension, sizeof(result.resource_dimension), "2d");
    return result;
}

static void build_graph(USILInstruction code[COUNT], const Layout *layout, bool additive_weight) {
    const int color = layout->color;
    const int second_color = layout->second_color;
    const int base = layout->base;
    const int blend = layout->blend;
    const int work = layout->work;
    const int mask = layout->blend_mask;
    const int layer = additive_weight ? color : blend;
    const int layer_mask = additive_weight ? 112 : mask;
    const int screen = additive_weight ? second_color : blend;
    const DXBCOperand one = literal(UINT32_C(0x3f800000));
    DXBCOperand scale = one;
    scale.imm_values[3] = scale.immediate_words[3] = layout->alpha;
    code[0] = move(value(OPERAND_TYPE_TEMP, base, 240), value(OPERAND_TYPE_INPUT, 1, 0));
    code[1] = move(value(OPERAND_TYPE_TEMP, blend, 240), value(OPERAND_TYPE_INPUT, 1, 0));
    code[2] = move(value(OPERAND_TYPE_TEMP, work, 240), value(OPERAND_TYPE_INPUT, 0, 0));
    int scratch = 0;
    while (scratch == color || scratch == base || scratch == blend || scratch == work) {
        ++scratch;
    }
    code[3] = binary(USIL_OP_AND,
        value(OPERAND_TYPE_TEMP, scratch, 16),
        value(OPERAND_TYPE_INPUT, 1, 0),
        literal(UINT32_C(0x51c73a9b)));
    USILInstruction *span = code + FIRST;
    span[0] = sample(value(OPERAND_TYPE_TEMP, color, 240), vector(work, 48, 48), 0, true);
    span[1] =
        binary(USIL_OP_MUL, value(OPERAND_TYPE_TEMP, color, 240), vector(color, 240, 240), scale);
    span[2] = binary(USIL_OP_MUL,
        value(OPERAND_TYPE_TEMP, color, 112),
        vector(base, 112, 112),
        vector(color, 112, 112));
    const DXBCOperand uv = value(OPERAND_TYPE_INPUT, 0, 0);
    span[3] = sample(value(OPERAND_TYPE_TEMP, work, 32), uv, 1, false);
    span[4] = mad(value(OPERAND_TYPE_TEMP, work, 128),
        scalar(blend, 2),
        scalar(blend, 0),
        literal(UINT32_C(0xbf800000)));
    if (additive_weight) {
        span[4] = binary(USIL_OP_ADD,
            value(OPERAND_TYPE_TEMP, work, 128),
            scalar(blend, 1),
            literal(UINT32_C(0xbf800000)));
    }
    span[5] =
        binary(USIL_OP_MUL, value(OPERAND_TYPE_TEMP, work, 32), scalar(blend, 1), scalar(work, 1));
    span[6] = binary(USIL_OP_MUL,
        value(OPERAND_TYPE_TEMP, layer, layer_mask),
        scalar(work, 1),
        vector(color, layer_mask, 112));
    span[7] = mad(value(OPERAND_TYPE_TEMP, base, 112),
        vector(layer, 112, layer_mask),
        scalar(color, 3),
        vector(base, 112, 112));
    DXBCOperand buffer = value(OPERAND_TYPE_CONSTANT_BUFFER, 3, 0);
    buffer.register_index_dim = 2;
    buffer.index_has_immediate[1] = true;
    buffer.index_values[1] = 2;
    buffer.rel_offset0 = 2;
    DXBCOperand offset = buffer;
    offset.swizzle[0] = 2;
    offset.swizzle[1] = 3;
    span[8] = mad(value(OPERAND_TYPE_TEMP, work, 48), vector(work, 48, 80), buffer, offset);
    span[9] = sample(value(OPERAND_TYPE_TEMP, second_color, 240), vector(work, 48, 48), 2, true);
    span[10] = binary(USIL_OP_MUL,
        value(OPERAND_TYPE_TEMP, work, 16),
        scalar(second_color, 3),
        literal(layout->alpha));
    span[11] = sample(value(OPERAND_TYPE_TEMP, work, 32), uv, 3, false);
    span[12] = mad(
        value(OPERAND_TYPE_TEMP, work, 64), scalar(work, 3), literal(UINT32_C(0x3f000000)), one);
    span[13] =
        binary(USIL_OP_MUL, value(OPERAND_TYPE_TEMP, work, 32), scalar(work, 2), scalar(work, 1));
    span[14] = binary(
        USIL_OP_ADD, value(OPERAND_TYPE_TEMP, blend, mask), negative(vector(base, mask, 112)), one);
    span[15] = mad(value(OPERAND_TYPE_TEMP, second_color, 112),
        negative(vector(second_color, 112, 112)),
        one,
        one);
    span[16] = mad(value(OPERAND_TYPE_TEMP, screen, layer_mask),
        negative(vector(blend, layer_mask, mask)),
        vector(second_color, layer_mask, 112),
        one);
    span[17] =
        binary(USIL_OP_MUL, value(OPERAND_TYPE_TEMP, work, 16), scalar(work, 0), scalar(work, 1));
    span[18] = binary(USIL_OP_ADD,
        value(OPERAND_TYPE_TEMP, work, 224),
        negative(vector(base, 224, 112)),
        vector(screen, 224, layer_mask));
    span[19] = mad(value(OPERAND_TYPE_TEMP, work, 112),
        scalar(work, 0),
        vector(work, 112, 224),
        vector(base, 112, 112));
    code[24] = move(value(OPERAND_TYPE_OUTPUT, 0, 112), vector(work, 112, 112));
    code[25] = move(value(OPERAND_TYPE_OUTPUT, 0, 128), one);
    code[26].opcode = USIL_OP_RET;
}

static void change_literal(DXBCOperand *operand, int lane, uint32_t bits) {
    operand->imm_values[lane] = operand->immediate_words[lane] = bits;
}

static void mutate_graph(USILInstruction span[SPAN], int mutation, bool additive_weight) {
    if (mutation >= 1 && mutation <= 20) {
        span[mutation - 1].saturate = true;
    } else if (mutation >= 21 && mutation <= 40) {
        span[mutation - 21].precise_mask = 1;
    } else if (mutation >= 121 && mutation <= 140) {
        span[mutation - 121].operands[0].min_precision = 1;
    }
    static const unsigned char edges[][2] = {{1, 1},
        {2, 1},
        {2, 2},
        {5, 2},
        {6, 1},
        {6, 2},
        {7, 1},
        {7, 2},
        {7, 3},
        {8, 2},
        {8, 3},
        {9, 1},
        {10, 1},
        {12, 1},
        {13, 1},
        {13, 2},
        {14, 1},
        {15, 1},
        {16, 1},
        {16, 2},
        {17, 1},
        {17, 2},
        {18, 1},
        {18, 2},
        {19, 1},
        {19, 2},
        {19, 3}};
    if (mutation >= 231 && mutation <= 257) {
        const unsigned char *edge = edges[mutation - 231];
        DXBCOperand *operand = &span[edge[0]].operands[edge[1]];
        const int lane = component_at(span[edge[0]].operands[0].destination_mask, 0);
        const int original =
            operand->swizzle_mode == 2 ? operand->swizzle[0] : operand->swizzle[lane];
        operand->swizzle_mode = 1;
        operand->swizzle[lane] = (uint8_t)((original + 1) % 4);
    }
    switch (mutation) {
        case 258:
            change_literal(&span[1].operands[2], 0, UINT32_C(0x3f800001));
            break;
        case 259:
            span[1].operands[2].imm_values[3] ^= 1u;
            span[1].operands[2].immediate_words[3] ^= 1u;
            break;
        case 260:
            change_literal(&span[1].operands[2], 3, 0);
            span[10].operands[2] = literal(0);
            break;
        case 261:
            change_literal(&span[1].operands[2], 3, UINT32_C(0x3f800000));
            span[10].operands[2] = literal(UINT32_C(0x3f800000));
            break;
        case 262:
            span[4].operands[additive_weight ? 2 : 3] = literal(UINT32_C(0xbf800001));
            break;
        case 263:
            span[12].operands[2] = literal(UINT32_C(0x3f000001));
            break;
        case 264:
            span[12].operands[3] = literal(UINT32_C(0x3f800001));
            break;
        case 265:
            span[14].operands[2] = literal(UINT32_C(0x3f800001));
            break;
        case 266:
            span[15].operands[2] = literal(UINT32_C(0x3f800001));
            break;
        case 267:
            span[15].operands[3] = literal(UINT32_C(0x3f800001));
            break;
        case 268:
            span[16].operands[3] = literal(UINT32_C(0x3f800001));
            break;
        case 269:
            ++span[8].operands[2].index_values[1];
            break;
        case 270:
            span[8].operands[3].swizzle[0] = 0;
            break;
        case 271:
            span[0].operands[4].immediate_word_count = 3;
            break;
        case 272:
            span[9].operands[4] = literal(UINT32_C(0x7f800000));
            break;
        case 273:
            span[5].operands[1].swizzle[0] = 2;
            break;
    }
}

static bool check_case(
    unsigned model, const Layout *layout, int mutation, bool additive_weight, bool shared_weight) {
    USILInstruction code[COUNT] = {0};
    build_graph(code, layout, additive_weight);
    if (shared_weight) {
        DXBCOperand destination = code[3].operands[0];
        destination.destination_mask = 48;
        code[3] = binary(
            USIL_OP_MUL, destination, code[FIRST + 4].operands[1], code[FIRST + 4].operands[2]);
    }
    mutate_graph(code + FIRST, mutation, additive_weight);
    USILConstantBuffer buffer = {.reg_idx = 3, .size = 3};
    USILProgram program = {.instructions = code,
        .instruction_count = COUNT,
        .instruction_alloc = COUNT,
        .temp_count = TEMPS,
        .program_type = DXBC_PROGRAM_TYPE_PIXEL,
        .shader_model_major = model,
        .has_stage_contract = true,
        .has_parsed_signature_authority = true,
        .cbuffers = &buffer,
        .cbuffer_count = 1,
        .cbuffer_alloc = 1};
    snprintf(program.shader_type_model, sizeof(program.shader_type_model), "ps_%u_0", model);
    HLSLEmitterContext *ctx = test_hlsl_analysis_create(&program);
    CHECK(ctx);
    int owners[COUNT];
    int saved[COUNT] = {0};
    bool definitions[COUNT] = {0};
    bool reverse[COUNT] = {0};
    unsigned short components[COUNT] = {0};
    signed char swaps[COUNT] = {0};
    for (int index = 0; index < COUNT; ++index) {
        owners[index] = -1;
    }
    bool integers[TEMPS][4] = {{false}};
    bool conversions[TEMPS][4] = {{false}};
    bool deferred[TEMPS][4] = {{false}};
    bool redirects[TEMPS][4] = {{false}};
    ctx->compiler_model.claim_owner = owners;
    ctx->saved_mul_id = saved;
    ctx->saved_mul_is_definition = definitions;
    ctx->saved_mul_reverse_definition = reverse;
    ctx->saved_mul_components = components;
    ctx->compiler_model.swap_binary_operands = swaps;
    ctx->has_int_temp = integers;
    ctx->has_ftoi_temp = conversions;
    ctx->has_deferred_float = deferred;
    ctx->has_write_redirect = redirects;
    ctx->use_uint_temps = true;
    if (shared_weight) {
        hlsl_detect_shared_fragment_products(ctx);
        CHECK(ctx->saved_mul_count == 1 && saved[3] == saved[FIRST + 4] && saved[3] == 1);
        CHECK(definitions[3] && !definitions[FIRST + 4]);
        CHECK(hlsl_shared_product_consumer_matches(ctx, FIRST + 4));
    }
    if (mutation >= 41 && mutation <= 60) {
        owners[FIRST + mutation - 41] = 0;
    } else if (mutation >= 61 && mutation <= 80) {
        ctx->skip_instruction[FIRST + mutation - 61] = true;
    } else if (mutation >= 81 && mutation <= 100) {
        ctx->cfg.instruction_block[FIRST + mutation - 81] = -1;
    } else if (mutation >= 101 && mutation <= 120) {
        saved[FIRST + mutation - 101] = 1;
    } else if (mutation >= 141 && mutation <= 220) {
        const int node = (mutation - 141) % SPAN;
        const DXBCOperand *destination = &code[FIRST + node].operands[0];
        const int lane = component_at(destination->destination_mask, 0);
        bool (*flags)[4] = mutation < 161   ? integers
                           : mutation < 181 ? conversions
                           : mutation < 201 ? deferred
                                            : redirects;
        flags[destination->register_index][lane] = true;
    }
    switch (mutation) {
        case 221:
            ctx->use_uint_temps = false;
            break;
        case 222:
            ctx->emit_mode = HLSL_EMIT_MODE_READABLE;
            break;
        case 223:
            program.has_stage_contract = false;
            break;
        case 224:
            program.has_parsed_signature_authority = false;
            break;
        case 225:
            program.shader_model_minor = 1;
            break;
        case 226:
            --ctx->temp_state_count;
            break;
        case 227:
            --program.instruction_alloc;
            break;
        case 228:
            ctx->compiler_model.claim_owner = NULL;
            break;
        case 229:
            ctx->has_write_redirect = NULL;
            break;
        case 230:
            program.program_type = DXBC_PROGRAM_TYPE_VERTEX;
            break;
        case 274:
            saved[FIRST + 4] = ctx->saved_mul_count + 1;
            break;
        case 275:
            definitions[FIRST + 4] = true;
            break;
        case 276:
            saved[3] += 1;
            break;
        case 277:
            definitions[3] = false;
            break;
        case 278:
            components[FIRST + 4] ^= 1u;
            break;
        case 279:
            reverse[3] = !reverse[3];
            break;
        case 280:
            components[FIRST + 4] = 0;
            break;
        case 281:
            ctx->saved_mul_is_definition = NULL;
            break;
        case 282:
            ctx->saved_mul_reverse_definition = NULL;
            break;
        case 283:
            ctx->saved_mul_components = NULL;
            break;
        case 284:
            code[3].precise_mask = 1;
            break;
        case 285:
            code[3].operands[0].destination_mask = 80;
            break;
        case 286:
            owners[3] = 0;
            break;
        case 287:
            code[3].operands[1].swizzle[0] = 1;
            break;
    }
    static const HLSLLayeredResponseAction expected[SPAN] = {HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_FENCE,
        HLSL_LAYERED_RESPONSE_FENCE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_SWAP,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_FENCE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_UNIT_MAD,
        HLSL_LAYERED_RESPONSE_FENCE,
        HLSL_LAYERED_RESPONSE_SWAP,
        HLSL_LAYERED_RESPONSE_NONE,
        HLSL_LAYERED_RESPONSE_NONE};
    for (int index = 0; index < COUNT; ++index) {
        const HLSLLayeredResponseAction wanted =
            mutation == 0 && index >= FIRST && index < FIRST + SPAN ? expected[index - FIRST]
                                                                    : HLSL_LAYERED_RESPONSE_NONE;
        const HLSLLayeredResponseAction action = hlsl_response_layered_action(ctx, index);
        if (wanted != action) {
            fprintf(stderr,
                "SM%u mutation%d index%d: expected%d got%d\n",
                model,
                mutation,
                index,
                wanted,
                action);
        }
        CHECK(wanted == action);
    }
    CHECK(hlsl_response_layered_action(NULL, FIRST) == HLSL_LAYERED_RESPONSE_NONE);
    CHECK(hlsl_response_layered_action(ctx, -1) == HLSL_LAYERED_RESPONSE_NONE);
    CHECK(hlsl_response_layered_action(ctx, COUNT) == HLSL_LAYERED_RESPONSE_NONE);
    test_hlsl_analysis_destroy(ctx);
    return true;
}

int main(void) {
    /* Controlled graphs exercise provenance and fail-closed admission. Native
     * compiler/container evidence is recorded separately. */
    static const Layout layouts[] = {{.color = 3,
                                         .base = 0,
                                         .blend = 5,
                                         .work = 1,
                                         .blend_mask = 208,
                                         .alpha = UINT32_C(0x3e800000)},
        {.color = 2,
            .base = 4,
            .blend = 0,
            .work = 5,
            .blend_mask = 224,
            .alpha = UINT32_C(0x3ec00000)},
        {.color = 5,
            .base = 2,
            .blend = 1,
            .work = 3,
            .blend_mask = 112,
            .alpha = UINT32_C(0x3f400000)}};
    for (unsigned model = 4; model <= 5; ++model) {
        for (unsigned variant = 0; variant < 2 * sizeof(layouts) / sizeof(*layouts); ++variant) {
            const unsigned layout = variant % (sizeof(layouts) / sizeof(*layouts));
            Layout current = layouts[layout];
            current.second_color = current.color;
            if (variant >= sizeof(layouts) / sizeof(*layouts)) {
                current.second_color = 0;
                while (
                    current.second_color == current.color || current.second_color == current.base ||
                    current.second_color == current.blend || current.second_color == current.work) {
                    ++current.second_color;
                }
            }
            for (unsigned additive = 0; additive < 2; ++additive) {
                for (int mutation = 0; mutation <= (additive ? 273 : 272); ++mutation) {
                    if (!check_case(model, &current, mutation, additive != 0, false)) {
                        return 1;
                    }
                }
            }
            if (!check_case(model, &current, 0, false, true)) {
                return 1;
            }
            for (int mutation = 274; mutation <= 287; ++mutation) {
                if (!check_case(model, &current, mutation, false, true)) {
                    return 1;
                }
            }
        }
    }
    return 0;
}
