// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_UNIFORM_PRODUCT_H
#define HLSL_UNIFORM_PRODUCT_H

#include "translation/hlsl_emitter_internal.h"

/* Optional VS4/VS5 source inverse. Preserve the scalar physical write and all
 * uses; a named uniform product prevents the selected compiler from folding
 * its literal into a later varying multiply. SM4 precision preserves scheduling;
 * SM5 retains static const without changing released precision flags. No certificate is granted.
 * prepare owns its bounded plan; dispose accepts NULL and repeated calls. */
bool hlsl_uniform_product_prepare(HLSLEmitterContext *ctx);
void hlsl_uniform_product_dispose(HLSLEmitterContext *ctx);
bool hlsl_uniform_product_owns_cbuffer(const HLSLEmitterContext *ctx, int reg);
/* 1: emitted, 0: ordinary instruction, -1: emission failed. */
int hlsl_uniform_product_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
