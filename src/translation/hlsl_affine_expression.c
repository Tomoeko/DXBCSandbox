// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_affine_expression.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static HLSLAffineDyadic normalize(HLSLAffineDyadic value) {
    if (!value.significand) {
        return (HLSLAffineDyadic){0};
    }
    while (value.significand % 2 == 0) {
        value.significand /= 2;
        ++value.exponent;
    }
    return value;
}

bool hlsl_affine_dyadic_from_bits(uint32_t bits, HLSLAffineDyadic *value) {
    const uint32_t exponent = (bits >> 23) & 255u;
    if (!value || exponent == 255u || bits == UINT32_C(0x80000000)) {
        return false;
    }
    HLSLAffineDyadic candidate = {(int64_t)(bits & 0x7fffffu), -149};
    if (exponent) {
        candidate.significand |= 0x800000;
        candidate.exponent = (int)exponent - 150;
    }
    if (bits >> 31) {
        candidate.significand = -candidate.significand;
    }
    *value = normalize(candidate);
    return true;
}

bool hlsl_affine_dyadic_to_bits(HLSLAffineDyadic value, uint32_t *bits) {
    if (!bits || value.significand == INT64_MIN || value.exponent < -16384 ||
        value.exponent > 16384) {
        return false;
    }
    value = normalize(value);
    uint64_t magnitude = (uint64_t)(value.significand < 0 ? -value.significand : value.significand);
    uint32_t candidate = value.significand < 0 ? UINT32_C(0x80000000) : 0;
    if (magnitude) {
        int width = 0;
        for (uint64_t remaining = magnitude; remaining; remaining >>= 1) {
            ++width;
        }
        const int exponent = value.exponent + width - 1;
        if (exponent > 127 || width > 24 || value.exponent < -149) {
            return false;
        }
        if (exponent < -126) {
            magnitude <<= (unsigned)(value.exponent + 149);
            candidate |= (uint32_t)magnitude;
        } else {
            magnitude <<= (unsigned)(24 - width);
            candidate |= (uint32_t)(exponent + 127) << 23;
            candidate |= (uint32_t)magnitude & 0x7fffffu;
        }
    }
    *bits = candidate;
    return true;
}

bool hlsl_affine_dyadic_equal(HLSLAffineDyadic left, HLSLAffineDyadic right) {
    left = normalize(left);
    right = normalize(right);
    return left.significand == right.significand && left.exponent == right.exponent;
}

static bool shift_significand(int64_t value, unsigned shift, int64_t *result) {
    if (!value) {
        *result = 0;
        return true;
    }
    if (value == INT64_MIN || shift > 62) {
        return false;
    }
    const uint64_t magnitude = (uint64_t)(value < 0 ? -value : value);
    if (magnitude > (uint64_t)INT64_MAX >> shift) {
        return false;
    }
    *result = value < 0 ? -(int64_t)(magnitude << shift) : (int64_t)(magnitude << shift);
    return true;
}

bool hlsl_affine_dyadic_add(
    HLSLAffineDyadic left, HLSLAffineDyadic right, HLSLAffineDyadic *result) {
    if (left.exponent < -16384 || left.exponent > 16384 || right.exponent < -16384 ||
        right.exponent > 16384) {
        return false;
    }
    const int exponent = left.exponent < right.exponent ? left.exponent : right.exponent;
    int64_t a;
    int64_t b;
    if (!result || !shift_significand(left.significand, (unsigned)(left.exponent - exponent), &a) ||
        !shift_significand(right.significand, (unsigned)(right.exponent - exponent), &b) ||
        (b > 0 && a > INT64_MAX - b) || (b < 0 && a < -INT64_MAX - b)) {
        return false;
    }
    *result = normalize((HLSLAffineDyadic){a + b, exponent});
    return true;
}

static bool multiply_dyadic(
    HLSLAffineDyadic left, HLSLAffineDyadic right, HLSLAffineDyadic *result) {
    if (left.significand == INT64_MIN || right.significand == INT64_MIN || left.exponent < -8192 ||
        left.exponent > 8192 || right.exponent < -8192 || right.exponent > 8192) {
        return false;
    }
    const uint64_t a = (uint64_t)(left.significand < 0 ? -left.significand : left.significand);
    const uint64_t b = (uint64_t)(right.significand < 0 ? -right.significand : right.significand);
    if (b && a > (uint64_t)INT64_MAX / b) {
        return false;
    }
    *result = normalize(
        (HLSLAffineDyadic){left.significand * right.significand, left.exponent + right.exponent});
    return true;
}

static int compare_atom(HLSLAffineAtom left, HLSLAffineAtom right) {
    if (left.kind != right.kind) {
        return left.kind < right.kind ? -1 : 1;
    }
    if (left.index != right.index) {
        return left.index < right.index ? -1 : 1;
    }
    if (left.row != right.row) {
        return left.row < right.row ? -1 : 1;
    }
    if (left.component != right.component) {
        return left.component < right.component ? -1 : 1;
    }
    return 0;
}

bool hlsl_affine_atom_equal(HLSLAffineAtom left, HLSLAffineAtom right) {
    return compare_atom(left, right) == 0;
}

static int compare_term(const HLSLAffineTerm *left, const HLSLAffineTerm *right) {
    const size_t count =
        left->factor_count < right->factor_count ? left->factor_count : right->factor_count;
    for (size_t index = 0; index < count; ++index) {
        const int comparison = compare_atom(left->factors[index], right->factors[index]);
        if (comparison) {
            return comparison;
        }
    }
    if (left->factor_count == right->factor_count) {
        return 0;
    }
    return left->factor_count < right->factor_count ? -1 : 1;
}

void hlsl_affine_expression_dispose(HLSLAffineExpression *expression) {
    if (expression) {
        free(expression->terms);
        *expression = (HLSLAffineExpression){0};
    }
}

static void publish(HLSLAffineExpression *candidate, HLSLAffineExpression *result) {
    hlsl_affine_expression_dispose(result);
    *result = *candidate;
    *candidate = (HLSLAffineExpression){0};
}

static bool insert_term(HLSLAffineExpression *expression, HLSLAffineTerm term) {
    if (!term.coefficient.significand) {
        return true;
    }
    size_t position = 0;
    while (position < expression->count && compare_term(&expression->terms[position], &term) < 0) {
        ++position;
    }
    if (position < expression->count && compare_term(&expression->terms[position], &term) == 0) {
        HLSLAffineDyadic sum;
        if (!hlsl_affine_dyadic_add(
                expression->terms[position].coefficient, term.coefficient, &sum)) {
            return false;
        }
        expression->terms[position].coefficient = sum;
        if (!sum.significand) {
            memmove(expression->terms + position,
                expression->terms + position + 1,
                (--expression->count - position) * sizeof(*expression->terms));
        }
        return true;
    }
    if (expression->count == HLSL_AFFINE_MAX_TERMS) {
        return false;
    }
    HLSLAffineTerm *terms = realloc(expression->terms, (expression->count + 1) * sizeof(*terms));
    if (!terms) {
        return false;
    }
    expression->terms = terms;
    memmove(
        terms + position + 1, terms + position, (expression->count - position) * sizeof(*terms));
    terms[position] = term;
    ++expression->count;
    return true;
}

bool hlsl_affine_expression_constant(HLSLAffineDyadic value, HLSLAffineExpression *result) {
    HLSLAffineExpression candidate = {0};
    HLSLAffineTerm term = {.coefficient = normalize(value)};
    if (!result || !insert_term(&candidate, term)) {
        return false;
    }
    publish(&candidate, result);
    return true;
}

bool hlsl_affine_expression_atom(HLSLAffineAtom atom, HLSLAffineExpression *result) {
    HLSLAffineExpression candidate = {0};
    HLSLAffineTerm term = {.coefficient = {1, 0}, .factors = {atom}, .factor_count = 1};
    if (!result || !insert_term(&candidate, term)) {
        return false;
    }
    publish(&candidate, result);
    return true;
}

bool hlsl_affine_expression_copy(const HLSLAffineExpression *source, HLSLAffineExpression *result) {
    if (!source || !result) {
        return false;
    }
    HLSLAffineExpression candidate = {0};
    if (source->count) {
        candidate.terms = malloc(source->count * sizeof(*candidate.terms));
        if (!candidate.terms) {
            return false;
        }
        memcpy(candidate.terms, source->terms, source->count * sizeof(*candidate.terms));
        candidate.count = source->count;
    }
    publish(&candidate, result);
    return true;
}

bool hlsl_affine_expression_equal(
    const HLSLAffineExpression *left, const HLSLAffineExpression *right) {
    if (left->count != right->count) {
        return false;
    }
    for (size_t index = 0; index < left->count; ++index) {
        if (compare_term(&left->terms[index], &right->terms[index]) ||
            !hlsl_affine_dyadic_equal(
                left->terms[index].coefficient, right->terms[index].coefficient)) {
            return false;
        }
    }
    return true;
}

bool hlsl_affine_expression_add(const HLSLAffineExpression *left,
    const HLSLAffineExpression *right,
    HLSLAffineExpression *result) {
    HLSLAffineExpression candidate = {0};
    if (!left || !right || !result || !hlsl_affine_expression_copy(left, &candidate)) {
        return false;
    }
    for (size_t index = 0; index < right->count; ++index) {
        if (!insert_term(&candidate, right->terms[index])) {
            hlsl_affine_expression_dispose(&candidate);
            return false;
        }
    }
    publish(&candidate, result);
    return true;
}

bool hlsl_affine_expression_scale(
    const HLSLAffineExpression *source, HLSLAffineDyadic scale, HLSLAffineExpression *result) {
    HLSLAffineExpression candidate = {0};
    if (!source || !result) {
        return false;
    }
    for (size_t index = 0; index < source->count; ++index) {
        HLSLAffineTerm term = source->terms[index];
        if (!multiply_dyadic(term.coefficient, scale, &term.coefficient) ||
            !insert_term(&candidate, term)) {
            hlsl_affine_expression_dispose(&candidate);
            return false;
        }
    }
    publish(&candidate, result);
    return true;
}

bool hlsl_affine_expression_multiply(const HLSLAffineExpression *left,
    const HLSLAffineExpression *right,
    HLSLAffineExpression *result) {
    HLSLAffineExpression candidate = {0};
    if (!left || !right || !result || (right->count && left->count > 256 / right->count)) {
        return false;
    }
    for (size_t a = 0; a < left->count; ++a) {
        for (size_t b = 0; b < right->count; ++b) {
            HLSLAffineTerm term = {
                .factor_count = left->terms[a].factor_count + right->terms[b].factor_count};
            if (term.factor_count > HLSL_AFFINE_MAX_FACTORS ||
                !multiply_dyadic(
                    left->terms[a].coefficient, right->terms[b].coefficient, &term.coefficient)) {
                goto fail;
            }
            size_t x = 0;
            size_t y = 0;
            for (size_t k = 0; k < term.factor_count; ++k) {
                if (y == right->terms[b].factor_count ||
                    (x < left->terms[a].factor_count &&
                        compare_atom(left->terms[a].factors[x], right->terms[b].factors[y]) <= 0)) {
                    term.factors[k] = left->terms[a].factors[x++];
                } else {
                    term.factors[k] = right->terms[b].factors[y++];
                }
            }
            if (!insert_term(&candidate, term)) {
                goto fail;
            }
        }
    }
    publish(&candidate, result);
    return true;
fail:
    hlsl_affine_expression_dispose(&candidate);
    return false;
}
