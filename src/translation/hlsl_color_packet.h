// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_COLOR_PACKET_H
#define HLSL_COLOR_PACKET_H

#include "translation/hlsl_emitter_internal.h"

/* Rotate a fixed TEMP tuple's storage X/Y/Z/W to W/X/Y/Z. Copies the operand
 * and borrows its nested metadata; no IR is changed. The write mask still
 * selects logical lanes. Failure leaves both outputs unchanged. */
bool hlsl_color_packet_permute(const DXBCOperand *operand, int *write_mask, DXBCOperand *output);

/* Optional raw-pixel compiler source layout. A complete initial write must
 * dominate every subsequent access. Requires initialized storage and current
 * CFG/SSA, two unit-pair selections and a prepared cross/zero join. The final
 * RGBA output must use the same temporary. No certificate is granted. */
bool hlsl_color_packet_prepare(HLSLEmitterContext *ctx);
/* A root RGBA product in X/W/Y/Z input order shares the retained response
 * packet. Emit it in logical buffer-field order with inverse destination lanes. */
bool hlsl_color_packet_orders_product(HLSLEmitterContext *ctx, int instruction);
void hlsl_color_packet_dispose(HLSLEmitterContext *ctx);
void hlsl_color_packet_begin(HLSLEmitterContext *ctx);
void hlsl_color_packet_end(HLSLEmitterContext *ctx);
/* 1: copied/remapped, 0: ordinary operand, -1: invalid active operand. */
int hlsl_color_packet_operand(
    HLSLEmitterContext *ctx, const DXBCOperand *operand, int *write_mask, DXBCOperand *output);

#endif
