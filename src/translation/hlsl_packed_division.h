// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_PACKED_DIVISION_H
#define HLSL_PACKED_DIVISION_H

#include "translation/hlsl_emitter_internal.h"

/* Pure private compiler-source choice over current CFG/SSA analysis. Two
 * related numerators divide by one scalar: a value and its double, or two
 * values divided by their sum. Scalar emission retains simultaneous writeback.
 * This does not grant byte or semantic certification. */
bool hlsl_packed_division_matches(HLSLEmitterContext *ctx, int instruction);
/* Preserve scalar construction of interval bounds sharing the endpoint
 * register before reciprocal scaling. Requires the seven-node SSA relation. */
bool hlsl_packed_division_interval_matches(HLSLEmitterContext *ctx, int instruction);

#endif
