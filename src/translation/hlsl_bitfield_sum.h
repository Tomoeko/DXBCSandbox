// SPDX-License-Identifier: GPL-3.0-only

#ifndef HLSL_BITFIELD_SUM_H
#define HLSL_BITFIELD_SUM_H

#include "translation/hlsl_emitter_internal.h"

typedef struct {
    int first;
    DXBCOperand flags[2];
    DXBCOperand destination;
} HLSLBitfieldSumCandidate;

/* Parsed CFG/SSA recognizer; failure leaves candidate unchanged. */
bool hlsl_bitfield_sum_match(
    HLSLEmitterContext *ctx, int first, HLSLBitfieldSumCandidate *candidate);

/* Optional parsed SM4 vertex compiler-source candidate. No certificate is
 * granted. The private plan borrows operands and owns its own allocation. */
bool hlsl_bitfield_sum_prepare(HLSLEmitterContext *ctx);
void hlsl_bitfield_sum_dispose(HLSLEmitterContext *ctx);
/* 1: owned/emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_bitfield_sum_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
