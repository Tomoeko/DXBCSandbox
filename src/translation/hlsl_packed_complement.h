// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_PACKED_COMPLEMENT_H
#define HLSL_PACKED_COMPLEMENT_H

#include "translation/hlsl_emitter_internal.h"

/* Borrow current CFG/SSA analysis. Recognize two independent unit complements
 * in one temporary register. Scalar construction preserves simultaneous reads,
 * including permuted source lanes; do not move or claim instructions. */
bool hlsl_packed_complement_matches(HLSLEmitterContext *ctx, int instruction);

#endif
