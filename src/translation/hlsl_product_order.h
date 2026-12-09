// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_PRODUCT_ORDER_H
#define HLSL_PRODUCT_ORDER_H

#include "translation/hlsl_emitter_internal.h"

/* Private source choices for products used by an alpha test, color blend,
 * or attenuation clamp. Require current CFG/SSA/use-def analysis; do not move
 * or remove instructions and grant no certificate. Searches are bounded. */
bool hlsl_product_order_preserves_shared(HLSLEmitterContext *ctx, int instruction);
/* Choose the decoded MAD multiplicand order for an earlier shared product in
 * the same block. Success writes reverse; failure leaves it unchanged. */
bool hlsl_product_order_shared_mad_sources(HLSLEmitterContext *ctx, int instruction, bool *reverse);
/* Apply the existing MUL source inverses in emission order. True identifies an
 * owned source choice so a competing shared-expression lift can defer to it. */
bool hlsl_product_order_multiply_sources(HLSLEmitterContext *ctx, int instruction, bool *reverse);
/* Put the selected value before a literal unit weight in a two-lane raw
 * conditional packet. Requires initialized TEMP storage. Both source tuples
 * and the destination reverse together. */
bool hlsl_product_order_reverses_unit_pair(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_threshold_pair(HLSLEmitterContext *ctx, int instruction);
/* Align a cyclic TEMP tuple and three scalar loads from adjacent cbuffer rows
 * before selection. Requires initialized raw TEMP storage; retains the loads. */
bool hlsl_product_order_rotates_buffer_select(HLSLEmitterContext *ctx, int instruction);
typedef struct {
    int first;
    int second;
} HLSLVectorExportPair;
/* Paired optional vector exports whose ELSE copies use the same base tuple.
 * Requires initialized raw storage and current CFG/SSA. On success, order is
 * the decoded export order; failure leaves the result unchanged. */
bool hlsl_product_order_vector_exports(
    HLSLEmitterContext *ctx, int instruction, HLSLVectorExportPair *order);
enum { HLSL_VECTOR_FALLBACK_LIMIT = 8 };
typedef struct {
    int registers[HLSL_VECTOR_FALLBACK_LIMIT];
    unsigned count;
} HLSLVectorFallbackOrder;
/* A closed cross/zero merge exports optional vectors to one base tuple.
 * The bounded contiguous register set follows its decoded ELSE write order. */
bool hlsl_product_order_vector_fallbacks(
    HLSLEmitterContext *ctx, int instruction, HLSLVectorFallbackOrder *order);
bool hlsl_product_order_explicit_blend(HLSLEmitterContext *ctx, int instruction);
/* Reverse source order for the retained product or minimum of a clamped pair
 * of blends. Both complete SSA-linked blends must lie within the search bound. */
bool hlsl_product_order_reverses_clamp(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_half_clamp(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_curve_clamp(HLSLEmitterContext *ctx, int instruction);
/* Paired scalar responses share a weight, base and final factor. The second
 * product transfers the first response into a different packed register. */
bool hlsl_product_order_reverses_paired_response(HLSLEmitterContext *ctx, int instruction);
/* Preserve a retained direction product also used in a bounded-normalized sum. */
bool hlsl_product_order_preserves_normal_sum(HLSLEmitterContext *ctx, int instruction);
/* A scalar dot clamp and a retained RGB product feeding two terminal blends. */
bool hlsl_product_order_reverses_dot_clamp(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_final_blend(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_response_clamp(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_color_carrier(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_packed_sample(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_merged_minimum(HLSLEmitterContext *ctx, int instruction);
/* Complete add/screen/multiply mode selection, including its weighted join.
 * Reverse the retained sum or product only when every tuple is SSA-linked. */
bool hlsl_product_order_reverses_mode_blend(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_chroma_minimum(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_vertex_minimum(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_directional_response(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_packed_color_response(HLSLEmitterContext *ctx, int instruction);
/* A retained sampled scale and clamped absolute remainder accompany a
 * cross/zero branch merge. Copies the independent scalar only on success. */
bool hlsl_product_order_branch_scale(
    HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);
/* Keep a relative-indexed XYZ difference distinct from its normalized copy. */
bool hlsl_product_order_relative_normal(
    HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);
/* Preserve a live fallback field's merge priority. Copies its destination
 * only after validating the closed ELSE packet and both incoming SSA edges. */
bool hlsl_product_order_fallback_field(
    HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);
/* Four shared scalar coefficients feed two complete squared-length ratios.
 * Retain their first scalar and choose the paired products' source order. */
bool hlsl_product_order_elliptic_coefficient(
    HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);
bool hlsl_product_order_reverses_elliptic(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_fences_retained_scale(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_buffer_blend_product(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_fences_half_blend(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_packed_blend_product(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_fences_normal_blend(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_light_product(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_fences_difference_blend(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_fences_blend_scale(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_difference_product(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_reverses_selected_normal_sum(HLSLEmitterContext *ctx, int instruction);
/* Copy a retained TEMP value as a destination operand on success. Failure
 * leaves the output unchanged. No instructions are moved or certified. */
bool hlsl_product_order_normal_weight(
    HLSLEmitterContext *ctx, int instruction, DXBCOperand *weight);

bool hlsl_product_order_light_intensity(
    HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);

bool hlsl_product_order_shadow_value(HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);
bool hlsl_product_order_fog_coordinate(
    HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);
bool hlsl_product_order_preserves_color_output(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_fences_vector_normal(HLSLEmitterContext *ctx, int instruction);
bool hlsl_product_order_product_input(HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);
bool hlsl_product_order_reverses_light_scale(HLSLEmitterContext *ctx, int instruction);
/* A shared shadow clamp and the complete RGB/polynomial weight packet feeding
 * a packed four-lane product. Copies a TEMP destination only on success. */
bool hlsl_product_order_lighting_weight(
    HLSLEmitterContext *ctx, int instruction, DXBCOperand *value);

#endif
