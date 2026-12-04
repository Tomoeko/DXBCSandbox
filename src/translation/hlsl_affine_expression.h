// SPDX-License-Identifier: GPL-3.0-only

#ifndef HLSL_AFFINE_EXPRESSION_H
#define HLSL_AFFINE_EXPRESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { HLSL_AFFINE_MAX_TERMS = 64, HLSL_AFFINE_MAX_FACTORS = 12 };

typedef struct {
    int64_t significand;
    int exponent;
} HLSLAffineDyadic;

typedef enum { HLSL_AFFINE_INPUT, HLSL_AFFINE_CBUFFER, HLSL_AFFINE_VARIABLE } HLSLAffineAtomKind;

typedef struct {
    HLSLAffineAtomKind kind;
    uint32_t index;
    uint32_t row;
    uint32_t component;
} HLSLAffineAtom;

typedef struct {
    HLSLAffineDyadic coefficient;
    HLSLAffineAtom factors[HLSL_AFFINE_MAX_FACTORS];
    size_t factor_count;
} HLSLAffineTerm;

/* Initialize with {0}. Each expression owns its terms. Operations accept
 * borrowed operands and leave the destination unchanged on failure; destination
 * may alias an operand. This bounded exact algebra proposes compiler inverses,
 * never certifies floating-point equivalence or compiled-byte equality. */
typedef struct {
    HLSLAffineTerm *terms;
    size_t count;
} HLSLAffineExpression;

bool hlsl_affine_dyadic_from_bits(uint32_t bits, HLSLAffineDyadic *value);
bool hlsl_affine_dyadic_to_bits(HLSLAffineDyadic value, uint32_t *bits);
bool hlsl_affine_dyadic_equal(HLSLAffineDyadic left, HLSLAffineDyadic right);
bool hlsl_affine_dyadic_add(
    HLSLAffineDyadic left, HLSLAffineDyadic right, HLSLAffineDyadic *result);
bool hlsl_affine_atom_equal(HLSLAffineAtom left, HLSLAffineAtom right);
bool hlsl_affine_expression_equal(
    const HLSLAffineExpression *left, const HLSLAffineExpression *right);
bool hlsl_affine_expression_atom(HLSLAffineAtom atom, HLSLAffineExpression *result);
bool hlsl_affine_expression_constant(HLSLAffineDyadic value, HLSLAffineExpression *result);
bool hlsl_affine_expression_copy(const HLSLAffineExpression *source, HLSLAffineExpression *result);
bool hlsl_affine_expression_add(const HLSLAffineExpression *left,
    const HLSLAffineExpression *right,
    HLSLAffineExpression *result);
bool hlsl_affine_expression_scale(
    const HLSLAffineExpression *source, HLSLAffineDyadic scale, HLSLAffineExpression *result);
bool hlsl_affine_expression_multiply(const HLSLAffineExpression *left,
    const HLSLAffineExpression *right,
    HLSLAffineExpression *result);
void hlsl_affine_expression_dispose(HLSLAffineExpression *expression);

#endif
