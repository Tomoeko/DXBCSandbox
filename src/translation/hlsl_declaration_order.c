// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_declaration_order.h"
#include "hlsl_cross_product.h"
#include "hlsl_product_order.h"
#include "hlsl_scalar_value.h"

#include <stdlib.h>

enum { DECLARATION_PAIR_LIMIT = 16 };

struct HLSLDeclarationOrderPlan {
    HLSLVectorExportPair pairs[DECLARATION_PAIR_LIMIT];
    unsigned count;
};

static bool ordinary_storage(HLSLEmitterContext *ctx, int reg) {
    if (reg < 0 || reg >= ctx->temp_state_count || !ctx->has_int_temp || !ctx->has_ftoi_temp ||
        !ctx->has_deferred_float || !ctx->has_write_redirect || is_register_decomposed(ctx, reg) ||
        !ctx->reg_max_gen || reg >= ctx->generation_register_count ||
        hlsl_register_max_generation(ctx, reg) > 0) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
            ctx->has_deferred_float[reg][lane] || ctx->has_write_redirect[reg][lane]) {
            return false;
        }
    }
    return true;
}

static void order_cross_exports(HLSLEmitterContext *ctx, int index, HLSLVectorExportPair *pair) {
    const int branch = ctx->cfg.instruction_flow[index].parent;
    HLSLIfRegion region;
    DXBCOperand scalar;
    DXBCOperand cross;
    if (pair->first == pair->second + 1 &&
        ctx->program->instructions[index + 1].operands[0].register_index == pair->second &&
        hlsl_cfg_if_region(ctx, branch, &region) &&
        hlsl_product_order_branch_scale(ctx, region.end_instruction, &scalar) &&
        hlsl_cross_product_join(ctx, region.end_instruction, &cross) &&
        pair->second == cross.register_index + 1 && ordinary_storage(ctx, cross.register_index)) {
        /* The retained scalar separates the cross/zero merge from both vector
         * exports. Keep their independent declaration priority in that order. */
        pair->second = cross.register_index;
    }
}

bool hlsl_declaration_order_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->declaration_order_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->use_uint_temps) {
        return true;
    }
    struct HLSLDeclarationOrderPlan *plan = NULL;
    for (int index = 0; index < ctx->program->instruction_count - 1; ++index) {
        HLSLVectorExportPair pair;
        if (!hlsl_product_order_vector_exports(ctx, index, &pair)) {
            continue;
        }
        order_cross_exports(ctx, index, &pair);
        if (!ordinary_storage(ctx, pair.first) || !ordinary_storage(ctx, pair.second)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        if (plan->count == DECLARATION_PAIR_LIMIT) {
            free(plan);
            return true;
        }
        for (unsigned previous = 0; previous < plan->count; ++previous) {
            const HLSLVectorExportPair *other = plan->pairs + previous;
            if (pair.first == other->first || pair.first == other->second ||
                pair.second == other->first || pair.second == other->second) {
                free(plan);
                return true;
            }
        }
        plan->pairs[plan->count++] = pair;
    }
    ctx->declaration_order_plan = plan;
    return true;
}

void hlsl_declaration_order_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->declaration_order_plan);
        ctx->declaration_order_plan = NULL;
    }
}

int hlsl_declaration_order_register(const HLSLEmitterContext *ctx, int ordinal) {
    const struct HLSLDeclarationOrderPlan *plan = ctx ? ctx->declaration_order_plan : NULL;
    if (plan) {
        for (unsigned index = 0; index < plan->count; ++index) {
            const HLSLVectorExportPair *pair = plan->pairs + index;
            if (ordinal == pair->first) {
                return pair->second;
            }
            if (ordinal == pair->second) {
                return pair->first;
            }
        }
    }
    return ordinal;
}
