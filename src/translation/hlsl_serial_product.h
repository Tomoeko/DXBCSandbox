// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_SERIAL_PRODUCT_H
#define HLSL_SERIAL_PRODUCT_H

#include "translation/hlsl_emitter_internal.h"

/* Source-only association fences for a four-MUL scalar fifth power. Require
 * current CFG/SSA/use-def analysis. No instructions are moved or claimed and
 * no precision or certification authority is inferred. */
bool hlsl_serial_product_fence(HLSLEmitterContext *ctx, int instruction);

#endif
