// SPDX-License-Identifier: GPL-3.0-only

#ifndef HLSL_GEOMETRY_AFFINE_H
#define HLSL_GEOMETRY_AFFINE_H

#include "translation/hlsl_emitter_internal.h"

enum { HLSL_AFFINE_MAX_PAIRS = 64, HLSL_AFFINE_MAX_ATTRIBUTES = 32 };

typedef struct {
    int first_append;
    int second_append;
    uint32_t weights[3];
} HLSLAffinePair;

typedef struct {
    int output_field;
    int input_field;
    uint8_t components[4];
    uint8_t width;
    bool vertex_zero;
} HLSLAffineAttribute;

typedef enum {
    HLSL_AFFINE_INDEX_NONE = 0,
    HLSL_AFFINE_INDEX_INPUT,
    HLSL_AFFINE_INDEX_CBUFFER
} HLSLAffineIndexKind;

typedef struct {
    HLSLAffineIndexKind kind;
    int input_field;
    uint32_t buffer;
    uint32_t row;
    uint8_t component;
} HLSLAffineIndex;

typedef struct {
    uint32_t buffer;
    uint32_t rows[4];
    HLSLAffineIndex index;
    int matrix_variable; /* -1 selects inferred raw matrix storage. */
} HLSLAffineProjection;

typedef struct HLSLGeometryAffinePlan {
    HLSLAffinePair pairs[HLSL_AFFINE_MAX_PAIRS];
    size_t pair_count;
    HLSLAffineAttribute attributes[HLSL_AFFINE_MAX_ATTRIBUTES];
    size_t attribute_count;
    int position_input;
    int position_output;
    int clip_output;
    int side_output;
    HLSLAffineProjection projection;
    uint32_t biases[2];
    int producers[3];
    int prefix_end;
    uint8_t *owned_lanes;
    bool *owned_effects;
} HLSLGeometryAffinePlan;

/* The cheap candidate test does not admit source emission. Prepare requires
 * the existing CFG/SSA analysis and publishes an owned, closed plan only on
 * success. Unsupported candidates fail before any output is appended. This
 * mixed-level compiler inverse is not a high-level semantic certificate. */
bool hlsl_geometry_affine_candidate(const USILProgram *program);
bool hlsl_geometry_affine_prepare(HLSLEmitterContext *ctx);
void hlsl_geometry_affine_dispose(HLSLEmitterContext *ctx);
bool hlsl_geometry_affine_helpers(
    HLSLEmitterContext *ctx, const char *input_type, const char *output_type);
/* Available only after prepare has bound every read of this cbuffer to
 * the same proven matrix-array selector. The format helper emits a whole row;
 * the caller retains the original component swizzle. */
bool hlsl_geometry_affine_owns_cbuffer(const HLSLEmitterContext *ctx, int reg);
bool hlsl_geometry_affine_cbuffer_declaration(
    HLSLEmitterContext *ctx, const HLSLCBufferLayout *layout);
bool hlsl_geometry_affine_cbuffer_row(
    HLSLEmitterContext *ctx, const DXBCOperand *operand, StringBuilder *output);
/* 1 = handled, 0 = ordinary instruction, -1 = emission failure. */
int hlsl_geometry_affine_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
