// SPDX-License-Identifier: GPL-3.0-only

#ifndef HLSL_THRESHOLD_MASK_H
#define HLSL_THRESHOLD_MASK_H

#include "translation/hlsl_emitter_internal.h"

enum { HLSL_THRESHOLD_COUNT = 8, HLSL_THRESHOLD_REGION_LIMIT = 64 };

typedef struct {
    int first_instruction;
    int last_instruction;
    DXBCOperand index;
    DXBCOperand cutoffs[HLSL_THRESHOLD_COUNT];
    DXBCOperand levels[HLSL_THRESHOLD_COUNT];
    DXBCOperand destination;
} HLSLThresholdMaskCandidate;

/* Match an already parsed scalar mask through the existing CFG/SSA graph.
 * The candidate borrows only operand metadata; failure leaves it unchanged.
 * A match is a compiler source candidate, never an exactness certificate. */
bool hlsl_threshold_mask_match(
    const HLSLEmitterContext *ctx, int instruction, HLSLThresholdMaskCandidate *candidate);

/* Optional private compiler-source plan. Unsupported graphs keep the existing
 * emitter. Owned storage is released by dispose, including partial failures. */
bool hlsl_threshold_mask_prepare(HLSLEmitterContext *ctx);
void hlsl_threshold_mask_dispose(HLSLEmitterContext *ctx);
bool hlsl_threshold_mask_helpers(HLSLEmitterContext *ctx);
/* 1: emitted/owned, 0: ordinary instruction, -1: emission failed. */
int hlsl_threshold_mask_instruction(HLSLEmitterContext *ctx, int instruction);
bool hlsl_threshold_mask_owns_cbuffer(const HLSLEmitterContext *ctx, int buffer);

#endif
