// SPDX-License-Identifier: GPL-3.0-only

#ifndef HLSL_NORMAL_SCALE_H
#define HLSL_NORMAL_SCALE_H

#include "translation/hlsl_emitter_internal.h"

/* Optional private compiler-source inverse. Existing physical writes remain;
 * a named product supplies the later fused sum. This grants no certificate.
 * prepare owns its plan; dispose accepts NULL and repeated calls. */
/* Pure bounded recognizer over an already parsed CFG/SSA context. */
bool hlsl_normal_scale_matches(HLSLEmitterContext *ctx, int first);
/* Preserve a sampled red/alpha product followed by a two-axis decode. */
bool hlsl_normal_unpack_reverses_product(HLSLEmitterContext *ctx, int instruction);
bool hlsl_normal_scale_prepare(HLSLEmitterContext *ctx);
void hlsl_normal_scale_dispose(HLSLEmitterContext *ctx);
/* 1: emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_normal_scale_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
