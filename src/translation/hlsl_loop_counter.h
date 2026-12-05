// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_LOOP_COUNTER_H
#define HLSL_LOOP_COUNTER_H

#include "translation/hlsl_emitter_internal.h"

/* Optional unsigned counter for a sampled loop whose only counter consumers
 * are its prefix ITOF and one IADD. Requires current parsed PS4/PS5 analysis.
 * The physical lane must be dead on every loop exit. Other lanes in a joint
 * zero initializer retain their original writes. Preparation requires
 * initialized naming/storage, owns its plan and reserves the complete region.
 * Unsupported or conflicting regions retain ordinary emission. No certificate
 * is granted. Disposal accepts NULL and is repeatable. */
bool hlsl_loop_counter_matches(HLSLEmitterContext *ctx, int loop);
bool hlsl_loop_counter_prepare(HLSLEmitterContext *ctx);
void hlsl_loop_counter_dispose(HLSLEmitterContext *ctx);
/* 1: emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_loop_counter_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
