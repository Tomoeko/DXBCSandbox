// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_COMPILER_TENT_GRAPH_H
#define HLSL_COMPILER_TENT_GRAPH_H

#include "translation/usil.h"
#include "hlsl_compiler_graph.h"

/* Normal form of the independently authored comparison-filter fixture. Six
 * temporary roles, one rebased buffer row, one texture and one sampler are
 * matched from decoded operands. No serialized names or shader IDs participate. */
enum { COMPILER_TENT_INSTRUCTION_COUNT = 39, COMPILER_TENT_REGISTER_COUNT = 6 };

typedef struct {
    USILOpcode opcode;
    int destination;
    int mask;
    CompilerGraphSource sources[5];
    int source_count;
} CompilerTentInstruction;

static const CompilerTentInstruction
    COMPILER_TENT_GRAPH[COMPILER_TENT_INSTRUCTION_COUNT] =
        {
            {.opcode = USIL_OP_MAD,
                .destination = 1,
                .mask = 0x30,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 2, 1, 1}},
                        {.kind = COMPILER_GRAPH_BUFFER_A, .role = 0, .components = {2, 3, 2, 2}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x3f000000u, 0x3f000000u, 0x00000000u, 0x00000000u},
                            .word_count = 4},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_ROUND_NI,
                .destination = 1,
                .mask = 0x30,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {0, 1, 0, 0}},
                    },
                .source_count = 1},
            {.opcode = USIL_OP_MAD,
                .destination = 0,
                .mask = 0x60,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 2, 1}},
                        {.kind = COMPILER_GRAPH_BUFFER_A, .role = 0, .components = {2, 2, 3, 2}},
                        {.kind = COMPILER_GRAPH_TEMP,
                            .role = 1,
                            .components = {0, 0, 1, 0},
                            .negate = true},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_ADD,
                .destination = 2,
                .mask = 0xf0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 2, 2}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x3f000000u, 0x3f800000u, 0x3f000000u, 0x3f800000u},
                            .word_count = 4},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MUL,
                .destination = 3,
                .mask = 0x90,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {0, 0, 0, 2}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {0, 0, 0, 2}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MAD,
                .destination = 1,
                .mask = 0xc0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {0, 0, 0, 3}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x00000000u, 0x00000000u, 0x3f000000u, 0x3f000000u},
                            .word_count = 4},
                        {.kind = COMPILER_GRAPH_TEMP,
                            .role = 0,
                            .components = {1, 1, 1, 2},
                            .negate = true},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_ADD,
                .destination = 2,
                .mask = 0x50,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP,
                            .role = 0,
                            .components = {1, 1, 2, 1},
                            .negate = true},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
                            .word_count = 4},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MIN,
                .destination = 4,
                .mask = 0x30,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 2, 1, 1}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
                            .word_count = 4},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MAD,
                .destination = 2,
                .mask = 0x50,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP,
                            .role = 4,
                            .components = {0, 0, 1, 0},
                            .negate = true},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 4, .components = {0, 0, 1, 0}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {0, 0, 2, 0}},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_MAX,
                .destination = 0,
                .mask = 0x60,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 2, 1}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
                            .word_count = 4},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MAD,
                .destination = 0,
                .mask = 0x60,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP,
                            .role = 0,
                            .components = {1, 1, 2, 1},
                            .negate = true},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 2, 1}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {1, 1, 3, 1}},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_MOV,
                .destination = 4,
                .mask = 0x10,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {2, 2, 2, 2}},
                    },
                .source_count = 1},
            {.opcode = USIL_OP_MOV,
                .destination = 4,
                .mask = 0x20,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {0, 0, 0, 0}},
                    },
                .source_count = 1},
            {.opcode = USIL_OP_MOV,
                .destination = 4,
                .mask = 0x40,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 1, 1}},
                    },
                .source_count = 1},
            {.opcode = USIL_OP_MOV,
                .destination = 4,
                .mask = 0x80,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {0, 0, 0, 0}},
                    },
                .source_count = 1},
            {.opcode = USIL_OP_MUL,
                .destination = 4,
                .mask = 0xf0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 4, .components = {0, 1, 2, 3}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x3ee38da4u, 0x3ee38da4u, 0x3ee38da4u, 0x3e638da4u},
                            .word_count = 4},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MOV,
                .destination = 3,
                .mask = 0x10,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {3, 3, 3, 3}},
                    },
                .source_count = 1},
            {.opcode = USIL_OP_MOV,
                .destination = 3,
                .mask = 0x20,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {2, 2, 2, 2}},
                    },
                .source_count = 1},
            {.opcode = USIL_OP_MOV,
                .destination = 3,
                .mask = 0x40,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {2, 2, 2, 2}},
                    },
                .source_count = 1},
            {.opcode = USIL_OP_MUL,
                .destination = 2,
                .mask = 0xf0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {0, 1, 2, 3}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x3ee38da4u, 0x3ee38da4u, 0x3ee38da4u, 0x3e638da4u},
                            .word_count = 4},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_ADD,
                .destination = 3,
                .mask = 0xf0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 4, .components = {1, 3, 1, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 4, .components = {0, 2, 0, 2}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_ADD,
                .destination = 5,
                .mask = 0xf0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {1, 1, 3, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {0, 0, 2, 2}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_DIV,
                .destination = 0,
                .mask = 0x60,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 4, .components = {1, 1, 3, 1}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {2, 2, 3, 2}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_ADD,
                .destination = 0,
                .mask = 0x60,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 2, 1}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x00000000u, 0xbfc00000u, 0x3f000000u, 0x00000000u},
                            .word_count = 4},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_DIV,
                .destination = 1,
                .mask = 0xc0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {1, 1, 1, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 5, .components = {1, 1, 1, 3}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_ADD,
                .destination = 1,
                .mask = 0xc0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {2, 2, 2, 3}},
                        {.kind = COMPILER_GRAPH_LITERAL,
                            .words = {0x00000000u, 0x00000000u, 0xbfc00000u, 0x3f000000u},
                            .word_count = 4},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MUL,
                .destination = 2,
                .mask = 0x30,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 2, 1, 1}},
                        {.kind = COMPILER_GRAPH_BUFFER_A, .role = 0, .components = {0, 0, 0, 0}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MUL,
                .destination = 2,
                .mask = 0xc0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {2, 2, 2, 3}},
                        {.kind = COMPILER_GRAPH_BUFFER_A, .role = 0, .components = {1, 1, 1, 1}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MUL,
                .destination = 3,
                .mask = 0xf0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {0, 1, 2, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 5, .components = {0, 1, 2, 3}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MAD,
                .destination = 4,
                .mask = 0xf0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {0, 1, 0, 1}},
                        {.kind = COMPILER_GRAPH_BUFFER_A, .role = 0, .components = {0, 1, 0, 1}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {0, 2, 1, 2}},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_SAMPLE_C_LZ,
                .destination = 0,
                .mask = 0x20,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 4, .components = {0, 1, 0, 0}},
                        {.kind = COMPILER_GRAPH_TEXTURE, .role = 0, .components = {0, 0, 0, 0}},
                        {.kind = COMPILER_GRAPH_SAMPLER, .role = 0, .components = {0, 1, 2, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {3, 3, 3, 3}},
                    },
                .source_count = 4},
            {.opcode = USIL_OP_SAMPLE_C_LZ,
                .destination = 0,
                .mask = 0x40,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 4, .components = {2, 3, 2, 2}},
                        {.kind = COMPILER_GRAPH_TEXTURE, .role = 0, .components = {0, 0, 0, 0}},
                        {.kind = COMPILER_GRAPH_SAMPLER, .role = 0, .components = {0, 1, 2, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {3, 3, 3, 3}},
                    },
                .source_count = 4},
            {.opcode = USIL_OP_MUL,
                .destination = 0,
                .mask = 0x40,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {2, 2, 2, 2}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {1, 1, 1, 1}},
                    },
                .source_count = 2},
            {.opcode = USIL_OP_MAD,
                .destination = 0,
                .mask = 0x20,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {0, 0, 0, 0}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 1, 1}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {2, 2, 2, 2}},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_MAD,
                .destination = 1,
                .mask = 0xf0,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {0, 1, 0, 1}},
                        {.kind = COMPILER_GRAPH_BUFFER_A, .role = 0, .components = {0, 1, 0, 1}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 2, .components = {0, 3, 1, 3}},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_SAMPLE_C_LZ,
                .destination = 0,
                .mask = 0x40,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {0, 1, 0, 0}},
                        {.kind = COMPILER_GRAPH_TEXTURE, .role = 0, .components = {0, 0, 0, 0}},
                        {.kind = COMPILER_GRAPH_SAMPLER, .role = 0, .components = {0, 1, 2, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {3, 3, 3, 3}},
                    },
                .source_count = 4},
            {.opcode = USIL_OP_MAD,
                .destination = 0,
                .mask = 0x20,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {2, 2, 2, 2}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {2, 2, 2, 2}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 1, 1}},
                    },
                .source_count = 3},
            {.opcode = USIL_OP_SAMPLE_C_LZ,
                .destination = 0,
                .mask = 0x40,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 1, .components = {2, 3, 2, 2}},
                        {.kind = COMPILER_GRAPH_TEXTURE, .role = 0, .components = {0, 0, 0, 0}},
                        {.kind = COMPILER_GRAPH_SAMPLER, .role = 0, .components = {0, 1, 2, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {3, 3, 3, 3}},
                    },
                .source_count = 4},
            {.opcode = USIL_OP_MAD,
                .destination = 0,
                .mask = 0x20,
                .sources =
                    {
                        {.kind = COMPILER_GRAPH_TEMP, .role = 3, .components = {3, 3, 3, 3}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {2, 2, 2, 2}},
                        {.kind = COMPILER_GRAPH_TEMP, .role = 0, .components = {1, 1, 1, 1}},
                    },
                .source_count = 3},
};

#endif
