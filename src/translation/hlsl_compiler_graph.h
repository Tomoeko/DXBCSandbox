// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_COMPILER_GRAPH_H
#define HLSL_COMPILER_GRAPH_H

#include <stdbool.h>
#include <stdint.h>

/* Static compiler normal forms describe inputs, never replacement bytecode.
 * Buffer A/B identify the independently rebased row families of a recognizer. */
typedef enum {
    COMPILER_GRAPH_TEMP,
    COMPILER_GRAPH_BUFFER_A,
    COMPILER_GRAPH_BUFFER_B,
    COMPILER_GRAPH_LITERAL,
    COMPILER_GRAPH_TEXTURE,
    COMPILER_GRAPH_SAMPLER,
} CompilerGraphSourceKind;

typedef struct {
    CompilerGraphSourceKind kind;
    int role;
    int components[4];
    bool negate;
    uint32_t words[4];
    int word_count;
} CompilerGraphSource;

#endif
