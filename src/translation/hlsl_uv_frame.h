// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_UV_FRAME_H
#define HLSL_UV_FRAME_H

#include "translation/hlsl_emitter_internal.h"

/* Optional source-level frame for paired sampled-coordinate helpers. The
 * current parsed CFG and exact lane accesses must close both helper bodies.
 * This is an emission plan, never a compilation or equality certificate. */
bool hlsl_uv_frame_prepare(HLSLEmitterContext *ctx);
void hlsl_uv_frame_dispose(HLSLEmitterContext *ctx);
void hlsl_uv_frame_entry(HLSLEmitterContext *ctx);
void hlsl_uv_frame_instruction(HLSLEmitterContext *ctx, int instruction);
void hlsl_uv_frame_finish(HLSLEmitterContext *ctx);
bool hlsl_uv_frame_rewrite(HLSLEmitterContext *ctx);

#endif
