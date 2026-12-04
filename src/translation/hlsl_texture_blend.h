// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_TEXTURE_BLEND_H
#define HLSL_TEXTURE_BLEND_H

#include "translation/hlsl_emitter_internal.h"

/* Optional bounded base/filter/additive texture blend candidate. Decoded IR
 * and current CFG/SSA are borrowed; the context owns the allocated plan.
 * Unsupported cases retain ordinary emission. No certificate is granted. */
bool hlsl_texture_blend_matches(HLSLEmitterContext *ctx, int last);
bool hlsl_texture_blend_prepare(HLSLEmitterContext *ctx);
void hlsl_texture_blend_dispose(HLSLEmitterContext *ctx);
int hlsl_texture_blend_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
