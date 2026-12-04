// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_TENT_FILTER_H
#define HLSL_TENT_FILTER_H

#include "translation/hlsl_emitter_internal.h"

/* Optional four-fetch comparison-filter candidate. The context borrows decoded
 * operands and current CFG/SSA analysis; its plan owns the bounded allocation.
 * Failure to match preserves ordinary emission. No source certificate is granted. */
bool hlsl_tent_filter_matches(HLSLEmitterContext *ctx, int first);
bool hlsl_tent_filter_prepare(HLSLEmitterContext *ctx);
void hlsl_tent_filter_dispose(HLSLEmitterContext *ctx);
int hlsl_tent_filter_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
