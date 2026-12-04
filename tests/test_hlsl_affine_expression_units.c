// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_affine_expression.h"

#include <limits.h>
#include <stdio.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #condition); return 1; \
} } while (0)

static int verify_dyadic_boundaries(void) {
    const uint32_t words[] = {0,
        1,
        0x80000001u,
        0x007fffffu,
        0x00800000u,
        0x3f800000u,
        0x3eaaaaabu,
        0xff7fffffu,
        0x7f7fffffu};
    for (size_t index = 0; index < sizeof(words) / sizeof(*words); ++index) {
        HLSLAffineDyadic value;
        uint32_t bits;
        CHECK(hlsl_affine_dyadic_from_bits(words[index], &value));
        CHECK(hlsl_affine_dyadic_to_bits(value, &bits) && bits == words[index]);
    }
    HLSLAffineDyadic value = {7, 0};
    CHECK(!hlsl_affine_dyadic_from_bits(0x7f800000u, &value) && value.significand == 7);
    CHECK(!hlsl_affine_dyadic_from_bits(0x7fc00000u, &value));
    CHECK(!hlsl_affine_dyadic_from_bits(0x80000000u, &value));
    CHECK(!hlsl_affine_dyadic_add(
        (HLSLAffineDyadic){INT64_MAX, 0}, (HLSLAffineDyadic){1, 0}, &value));
    CHECK(!hlsl_affine_dyadic_add((HLSLAffineDyadic){1, 100}, (HLSLAffineDyadic){1, 0}, &value));
    uint32_t bits = 19;
    CHECK(!hlsl_affine_dyadic_to_bits((HLSLAffineDyadic){0x1000001, -24}, &bits) && bits == 19);
    CHECK(!hlsl_affine_dyadic_to_bits((HLSLAffineDyadic){1, -150}, &bits));
    CHECK(!hlsl_affine_dyadic_to_bits((HLSLAffineDyadic){1, 128}, &bits));
    CHECK(!hlsl_affine_dyadic_to_bits((HLSLAffineDyadic){INT64_MIN, 0}, &bits));
    return 0;
}

static int verify_expression_contracts(void) {
    HLSLAffineExpression a = {0};
    HLSLAffineExpression b = {0};
    HLSLAffineExpression sum = {0};
    HLSLAffineExpression product = {0};
    HLSLAffineExpression expected = {0};
    const HLSLAffineAtom x = {HLSL_AFFINE_INPUT, 0, 3, 1};
    const HLSLAffineAtom y = {HLSL_AFFINE_CBUFFER, 2, 7, 0};
    CHECK(hlsl_affine_expression_atom(x, &a));
    CHECK(hlsl_affine_expression_atom(y, &b));
    CHECK(hlsl_affine_expression_add(&a, &b, &sum));
    CHECK(hlsl_affine_expression_multiply(&sum, &a, &product));
    CHECK(hlsl_affine_expression_multiply(&a, &a, &expected));
    CHECK(hlsl_affine_expression_multiply(&a, &b, &b));
    CHECK(hlsl_affine_expression_add(&expected, &b, &expected));
    CHECK(hlsl_affine_expression_equal(&product, &expected));
    CHECK(hlsl_affine_expression_scale(&product, (HLSLAffineDyadic){-1, 0}, &expected));
    CHECK(hlsl_affine_expression_add(&product, &expected, &expected) && expected.count == 0);
    CHECK(hlsl_affine_expression_copy(&a, &product));
    for (int factor = 1; factor < HLSL_AFFINE_MAX_FACTORS; ++factor) {
        CHECK(hlsl_affine_expression_multiply(&product, &a, &product));
    }
    CHECK(hlsl_affine_expression_copy(&product, &expected));
    CHECK(!hlsl_affine_expression_multiply(&product, &a, &product));
    CHECK(hlsl_affine_expression_equal(&product, &expected));
    hlsl_affine_expression_dispose(&sum);
    for (uint32_t term = 0; term < HLSL_AFFINE_MAX_TERMS; ++term) {
        CHECK(hlsl_affine_expression_atom((HLSLAffineAtom){HLSL_AFFINE_VARIABLE, term, 0, 0}, &a));
        CHECK(hlsl_affine_expression_add(&sum, &a, &sum));
    }
    CHECK(hlsl_affine_expression_copy(&sum, &expected));
    CHECK(hlsl_affine_expression_atom((HLSLAffineAtom){HLSL_AFFINE_VARIABLE, 99, 0, 0}, &a));
    CHECK(!hlsl_affine_expression_add(&sum, &a, &sum));
    CHECK(hlsl_affine_expression_equal(&sum, &expected));
    CHECK(!hlsl_affine_expression_multiply(&sum, &sum, &sum));
    CHECK(hlsl_affine_expression_equal(&sum, &expected));
    hlsl_affine_expression_dispose(&expected);
    hlsl_affine_expression_dispose(&product);
    hlsl_affine_expression_dispose(&sum);
    hlsl_affine_expression_dispose(&b);
    hlsl_affine_expression_dispose(&a);
    hlsl_affine_expression_dispose(&a);
    return 0;
}

int main(void) {
    CHECK(verify_dyadic_boundaries() == 0);
    CHECK(verify_expression_contracts() == 0);
    return 0;
}
