// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_SCALAR_LIFETIME_H
#define HLSL_SCALAR_LIFETIME_H

#include "translation/hlsl_emitter_internal.h"

/* A source-only fence keeps an independent scalar complement out of an earlier
 * packed band add. Requires current CFG/SSA. On success copies its scalar TEMP
 * destination into preserved; failure leaves it unchanged. No instructions are
 * moved, claimed, or certified. */
bool hlsl_scalar_lifetime_fence(HLSLEmitterContext *ctx, int instruction, DXBCOperand *preserved);

#endif
