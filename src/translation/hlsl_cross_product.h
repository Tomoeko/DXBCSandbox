// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_CROSS_PRODUCT_H
#define HLSL_CROSS_PRODUCT_H

#include "translation/hlsl_emitter_internal.h"

/* Optional two-instruction cross candidate with CFG/SSA lane ownership.
 * The context borrows decoded operands; the plan owns its allocation.
 * Unsupported cases retain ordinary emission. No certificate is granted. */
bool hlsl_cross_product_matches(HLSLEmitterContext *ctx, int first);
bool hlsl_cross_product_prepare(HLSLEmitterContext *ctx);
void hlsl_cross_product_dispose(HLSLEmitterContext *ctx);
int hlsl_cross_product_instruction(HLSLEmitterContext *ctx, int instruction);
/* Recover a three-lane cross/zero tuple at an ENDIF merge from the prepared
 * cross plan and current CFG/SSA. The zero may precede up to 15 independent
 * instructions in the same ELSE block. Failure leaves destination unchanged. */
bool hlsl_cross_product_join(HLSLEmitterContext *ctx, int instruction, DXBCOperand *destination);

#endif
