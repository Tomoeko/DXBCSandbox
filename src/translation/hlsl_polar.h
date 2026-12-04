// SPDX-License-Identifier: GPL-3.0-only
#ifndef HLSL_POLAR_H
#define HLSL_POLAR_H

#include "translation/hlsl_emitter_internal.h"

/* Optional bounded scalar atan2 inverse. Retained radius operations keep their
 * physical writes. Inputs/outputs are borrowed; the plan owns its allocation.
 * Unsupported graphs keep the ordinary emitter. No certificate is granted. */
/* Recognition does not mutate the context or grant an exactness claim. */
bool hlsl_polar_matches(HLSLEmitterContext *ctx, int first);

bool hlsl_polar_prepare(HLSLEmitterContext *ctx);
void hlsl_polar_dispose(HLSLEmitterContext *ctx);
int hlsl_polar_instruction(HLSLEmitterContext *ctx, int instruction);

#endif
