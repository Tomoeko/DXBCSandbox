// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_SCALAR_VALUE_H
#define HLSL_SCALAR_VALUE_H

#include "translation/hlsl_emitter_internal.h"

typedef struct {
    DXBCOperand operand;
    int component;
    int variable;
} HLSLScalarValue;

/* Private, borrowed scalar identity for fixed TEMP/INPUT operands. Callers must
 * provide current CFG/SSA analysis, valid instruction/operand/lane indices and
 * validate source modifiers separately. Success copies the operand without its
 * modifiers; failure leaves the destination unchanged. TEMP values carry SSA
 * identity and are checked against their physical definition and destination. */
bool hlsl_scalar_value(
    HLSLEmitterContext *ctx, int instruction, int operand, int lane, HLSLScalarValue *value);
bool hlsl_scalar_equal(const HLSLScalarValue *left, const HLSLScalarValue *right);
bool hlsl_scalar_register(HLSLEmitterContext *ctx, const DXBCOperand *operand);
/* Plain, fixed-address cbuffer operand with consistent decoded index metadata. */
bool hlsl_scalar_fixed_cbuffer(const DXBCOperand *operand);
int hlsl_scalar_variable(const HLSLEmitterContext *ctx, int instruction, int operand, int lane);
/* Parsed PS4/PS5, bounded current analysis and ordinary candidate emission.
 * Excludes callbacks and evidence modes whose inventories cannot own a lift. */
bool hlsl_scalar_graph_supported(HLSLEmitterContext *ctx);
/* Same bounded analysis contract, with an explicit PS or VS stage. */
bool hlsl_scalar_stage_graph_supported(HLSLEmitterContext *ctx, DXBCProgramType stage);
/* Resolve the other physical definition of a two-predecessor TEMP phi when
 * one incoming definition is known. Both edges and destinations are checked.
 * Requires current analysis; failure leaves other_definition unchanged. */
bool hlsl_scalar_join_definition(HLSLEmitterContext *ctx,
    int block,
    int reg,
    int lane,
    int known_definition,
    int *other_definition);

/* Modifier bits: 1 negates, 2 takes absolute value. Rejects unrelated metadata. */
bool hlsl_scalar_modifier(const DXBCOperand *operand, unsigned expected);

#endif
