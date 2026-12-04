// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_SCALAR_LIFETIME_H
#define HLSL_SCALAR_LIFETIME_H

#include "translation/hlsl_emitter_internal.h"

/* Source-only fences retain sampled products across derivative intervals and
 * keep independent complements out of earlier packed band adds. Requires
 * current CFG/SSA. On success copies the preserved scalar TEMP
 * destination into preserved; failure leaves it unchanged. No instructions are
 * moved, claimed, or certified. */
bool hlsl_scalar_lifetime_fence(HLSLEmitterContext *ctx, int instruction, DXBCOperand *preserved);

#endif
