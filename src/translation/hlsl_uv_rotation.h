// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_UV_ROTATION_H
#define HLSL_UV_ROTATION_H

#include "translation/hlsl_emitter_internal.h"

/* Optional six-instruction rotation inverse over current CFG/SSA analysis.
 * Owns both trig outputs and all scratch lanes; unrelated uses reject the lift.
 * This grants no certificate. prepare owns its plan; disposal is repeatable. */
bool hlsl_uv_rotation_matches(HLSLEmitterContext *ctx, int first);
/* Bounded scale/offset packet and paired inverse, with current SSA provenance. */
bool hlsl_uv_coordinate_matches(HLSLEmitterContext *ctx, int instruction);
/* Preserve a two-lane coordinate join after a branch containing a sampled loop.
 * Requires current parsed PS/CFG/SSA and unified uint storage. Success copies
 * a TEMP destination; failure leaves it unchanged. No certificate is granted. */
bool hlsl_uv_join_coordinate(HLSLEmitterContext *ctx, int instruction, DXBCOperand *coordinate);
/* An upper coordinate pair and an independently joined lower pair share one
 * raw temporary. Preserve the full packet after the ordinary pair fence. */
bool hlsl_uv_join_packet(HLSLEmitterContext *ctx, int instruction, DXBCOperand *packet);
bool hlsl_uv_rotation_prepare(HLSLEmitterContext *ctx);
void hlsl_uv_rotation_dispose(HLSLEmitterContext *ctx);
/* 1: emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_uv_rotation_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
