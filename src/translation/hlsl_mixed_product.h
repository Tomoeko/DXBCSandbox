// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_MIXED_PRODUCT_H
#define HLSL_MIXED_PRODUCT_H

#include "translation/hlsl_emitter_internal.h"

/* Full-width products join one logarithm and three copies of an independent
 * exponential. A scalar constructor preserves that source grouping. Requires
 * current CFG/SSA; does not move instructions or grant a certificate. */
bool hlsl_mixed_product_matches(HLSLEmitterContext *ctx, int instruction);

#endif
