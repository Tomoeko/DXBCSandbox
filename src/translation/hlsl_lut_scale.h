// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_LUT_SCALE_H
#define HLSL_LUT_SCALE_H

#include "translation/hlsl_emitter_internal.h"

/* Private candidate inverse for a power-of-two atlas scale feeding a packed
 * saturation and floor. Requires current CFG/SSA. On success writes the exact
 * reciprocal bits; failure leaves them unchanged. No certificate is granted. */
bool hlsl_lut_scale_reciprocal(HLSLEmitterContext *ctx, int instruction, uint32_t *bits);

#endif
