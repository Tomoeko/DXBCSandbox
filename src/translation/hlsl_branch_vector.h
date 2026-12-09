// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_BRANCH_VECTOR_H
#define HLSL_BRANCH_VECTOR_H

#include "translation/hlsl_emitter_internal.h"

/* Optional PS compiler inverse for a two-lane/scalar branch result. The
 * original true-arm writes remain. False-arm literals travel through one
 * vector phi and are restored to the original destinations at the join.
 * Preparation owns its plan; disposal accepts NULL and repeated calls. */
bool hlsl_branch_vector_matches(HLSLEmitterContext *ctx, int instruction);
bool hlsl_branch_vector_prepare(HLSLEmitterContext *ctx);
void hlsl_branch_vector_dispose(HLSLEmitterContext *ctx);
/* 1: emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_branch_vector_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
