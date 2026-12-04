// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_LENGTH_PAIR_H
#define HLSL_LENGTH_PAIR_H

#include "translation/hlsl_emitter_internal.h"

/* Private candidate inverse for two constant-buffer self-dots followed by a
 * packed square root. Requires current CFG/SSA and closed intermediate lanes.
 * This grants no certificate. prepare owns its plan; disposal is repeatable. */
bool hlsl_length_pair_matches(HLSLEmitterContext *ctx, int first);
bool hlsl_length_pair_prepare(HLSLEmitterContext *ctx);
void hlsl_length_pair_dispose(HLSLEmitterContext *ctx);
/* 1: emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_length_pair_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
