// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_CUBIC_COLOR_H
#define HLSL_CUBIC_COLOR_H

#include "translation/hlsl_emitter_internal.h"

/* Optional bounded affine/cube/affine source candidate. The context borrows
 * decoded IR and current analysis; the plan owns its allocation. Unsupported
 * graphs retain ordinary emission. No semantic or byte certificate is granted. */
bool hlsl_cubic_color_matches(HLSLEmitterContext *ctx, int last);
bool hlsl_cubic_color_prepare(HLSLEmitterContext *ctx);
void hlsl_cubic_color_dispose(HLSLEmitterContext *ctx);
int hlsl_cubic_color_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
