// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_DOT_PAIR_H
#define HLSL_DOT_PAIR_H

#include "translation/hlsl_emitter_internal.h"

/* Private candidate inverse for paired constant-buffer vector lengths,
 * paired lengths with an independent affine input, independently clamped
 * dot products with a shared input vector, or joint
 * zero-vector checks. Matching requires current CFG/SSA, stable inputs, and
 * closed intermediate lanes; prepare additionally requires emitter storage.
 * This grants no certificate. prepare owns its plan; disposal is repeatable. */
bool hlsl_dot_pair_matches(HLSLEmitterContext *ctx, int first);
bool hlsl_dot_pair_prepare(HLSLEmitterContext *ctx);
void hlsl_dot_pair_dispose(HLSLEmitterContext *ctx);
/* 1: emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_dot_pair_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
