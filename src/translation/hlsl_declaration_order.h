// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_DECLARATION_ORDER_H
#define HLSL_DECLARATION_ORDER_H

#include "translation/hlsl_emitter_internal.h"

/* Optional order for disjoint raw vector exports. Only independent, ordinary
 * zero-initialized TEMP declarations move. Names, instructions and values do
 * not change. The context owns the plan; disposal is repeatable. */
bool hlsl_declaration_order_prepare(HLSLEmitterContext *ctx);
void hlsl_declaration_order_dispose(HLSLEmitterContext *ctx);
int hlsl_declaration_order_register(const HLSLEmitterContext *ctx, int ordinal);

#endif
