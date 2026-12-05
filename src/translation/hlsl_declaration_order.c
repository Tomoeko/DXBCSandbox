// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_declaration_order.h"
#include "hlsl_cross_product.h"
#include "hlsl_product_order.h"
#include "hlsl_scalar_value.h"

#include <stdlib.h>

enum { DECLARATION_ENTRY_LIMIT = 32 };

typedef struct {
    int ordinal;
    int reg;
} DeclarationEntry;

struct HLSLDeclarationOrderPlan {
    DeclarationEntry entries[DECLARATION_ENTRY_LIMIT];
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

static int mapping_index(const struct HLSLDeclarationOrderPlan *plan, int ordinal) {
    for (unsigned index = 0; index < plan->count; ++index) {
        if (plan->entries[index].ordinal == ordinal) {
            return (int)index;
        }
    }
    return -1;
}

static bool append_mapping(struct HLSLDeclarationOrderPlan *plan, int ordinal, int reg) {
    if (plan->count == DECLARATION_ENTRY_LIMIT || mapping_index(plan, ordinal) >= 0) {
        return false;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        if (plan->entries[index].reg == reg) {
            return false;
        }
    }
    plan->entries[plan->count++] = (DeclarationEntry){.ordinal = ordinal, .reg = reg};
    return true;
}

bool hlsl_declaration_order_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->declaration_order_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        !ctx->use_uint_temps) {
        return true;
    }
    struct HLSLDeclarationOrderPlan candidate = {0};
    struct HLSLDeclarationOrderPlan *plan = &candidate;
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        HLSLVectorFallbackOrder order;
        if (!hlsl_product_order_vector_fallbacks(ctx, index, &order)) {
            continue;
        }
        int first = order.registers[0];
        for (unsigned item = 0; item < order.count; ++item) {
            const int reg = order.registers[item];
            if (!ordinary_storage(ctx, reg)) {
                goto unsupported;
            }
            first = reg < first ? reg : first;
        }
        for (unsigned item = 0; item < order.count; ++item) {
            if (!append_mapping(plan, first + (int)item, order.registers[item])) {
                goto unsupported;
            }
        }
    }
    const unsigned packet_entries = plan->count;
    for (int index = 0; index < ctx->program->instruction_count - 1; ++index) {
        HLSLVectorExportPair pair;
        if (!hlsl_product_order_vector_exports(ctx, index, &pair)) {
            continue;
        }
        order_cross_exports(ctx, index, &pair);
        if (!ordinary_storage(ctx, pair.first) || !ordinary_storage(ctx, pair.second)) {
            continue;
        }
        const int first = mapping_index(plan, pair.first);
        const int second = mapping_index(plan, pair.second);
        if (first >= 0 && second >= 0 && (unsigned)first < packet_entries &&
            (unsigned)second < packet_entries) {
            continue;
        }
        if (!append_mapping(plan, pair.first, pair.second) ||
            !append_mapping(plan, pair.second, pair.first)) {
            goto unsupported;
        }
    }
    if (plan->count) {
        struct HLSLDeclarationOrderPlan *owned = malloc(sizeof(*owned));
        if (!owned) {
            return false;
        }
        *owned = candidate;
        ctx->declaration_order_plan = owned;
    }
    return true;

unsupported:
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
        const int index = mapping_index(plan, ordinal);
        if (index >= 0) {
            return plan->entries[index].reg;
        }
    }
    return ordinal;
}
