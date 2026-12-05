// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_COLOR_POWER_H
#define HLSL_COLOR_POWER_H

#include "translation/hlsl_emitter_internal.h"

/* Optional sampled RGB LOG(abs)/MUL/EXP source candidate. Requires current
 * parsed PS4/PS5, CFG/SSA/use-def and closed intermediate values. The context
 * borrows the program; prepare owns its plan and disposal is repeatable.
 * Preparation and emission require initialized naming and storage state.
 * Unsupported patterns retain ordinary emission. No certificate is granted. */
bool hlsl_color_power_matches(HLSLEmitterContext *ctx, int first);
bool hlsl_color_power_prepare(HLSLEmitterContext *ctx);
void hlsl_color_power_dispose(HLSLEmitterContext *ctx);
/* 1: emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_color_power_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
