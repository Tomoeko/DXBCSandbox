// SPDX-License-Identifier: GPL-3.0-only
#ifndef TEST_HLSL_ANALYSIS_FIXTURE_H
#define TEST_HLSL_ANALYSIS_FIXTURE_H

#include "dxbc/dxbc_document.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_emitter_internal.h"

typedef struct {
    DXBCDocument document;
    DXBCContainer semantic;
    DXBCStageContract contract;
    USILProgram program;
} HLSLAnalysisFixture;

/* Initialize fixture to {0}. Success owns the parsed fixture; failure leaves
 * it unchanged. Dispose after all borrowed analysis contexts are destroyed. */
bool test_hlsl_analysis_fixture_load(const char *path, HLSLAnalysisFixture *fixture);
void test_hlsl_analysis_fixture_dispose(HLSLAnalysisFixture *fixture);

/* Borrow a parsed program and own CFG/SSA/use-def state and a skip map.
 * Callers must dispose any optional emitter plans before destroying analysis. */
HLSLEmitterContext *test_hlsl_analysis_create(USILProgram *program);
void test_hlsl_analysis_destroy(HLSLEmitterContext *ctx);

#endif
