// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_branch_vector.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>

enum { BRANCH_VECTOR_LIMIT = 16, BRANCH_VECTOR_DISTANCE = 32 };

typedef struct {
    int first;
    int alternate;
    int end;
    char name[96];
} BranchVectorEntry;

struct HLSLBranchVectorPlan {
    BranchVectorEntry entries[BRANCH_VECTOR_LIMIT];
    unsigned count;
};

static bool literal_write(HLSLEmitterContext *ctx, int index, unsigned width, uint32_t bits) {
    const USILInstruction *code = ctx->program->instructions + index;
    const DXBCOperand *destination = &code->operands[0];
    const DXBCOperand *value = &code->operands[1];
    if (code->opcode != USIL_OP_MOV || code->operand_count != 2 || code->saturate ||
        code->precise_mask || code->condition_test != DXBC_INSTRUCTION_TEST_NONE ||
        !usil_instruction_shape_valid(ctx->program, code) ||
        !hlsl_scalar_modifier(destination, 0) || !hlsl_scalar_register(ctx, destination) ||
        destination->type != OPERAND_TYPE_TEMP || (destination->destination_mask & ~240) ||
        (unsigned)get_mask_component_count(destination->destination_mask) != width ||
        is_mask_non_contiguous(destination->destination_mask) || !hlsl_scalar_modifier(value, 0) ||
        value->type != OPERAND_TYPE_IMMEDIATE32 || value->register_index_dim ||
        (value->imm_value_count != 1 && value->imm_value_count != 4) ||
        value->immediate_word_count != value->imm_value_count) {
        return false;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (!(destination->destination_mask & (16 << lane))) {
            continue;
        }
        const int component = usil_operand_source_component(value, lane);
        const int word = value->imm_value_count == 1 ? 0 : component;
        if (component < 0 || word < 0 || word > 3 || value->imm_values[word] != bits ||
            value->immediate_words[word] != bits ||
            (ctx->has_deferred_float &&
                ctx->has_deferred_float[destination->register_index][lane]) ||
            (ctx->has_write_redirect &&
                ctx->has_write_redirect[destination->register_index][lane])) {
            return false;
        }
    }
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int first, BranchVectorEntry *entry) {
    if (!hlsl_scalar_graph_supported(ctx) || ctx->emit_mode != HLSL_EMIT_MODE_RECOMPILE ||
        first < 0 || first >= ctx->program->instruction_count ||
        ctx->program->instructions[first].opcode != USIL_OP_IF) {
        return false;
    }
    HLSLIfRegion region;
    if (!hlsl_cfg_if_region(ctx, first, &region) || region.else_instruction < first + 2 ||
        region.end_instruction != region.else_instruction + 3 ||
        region.end_instruction - first >= BRANCH_VECTOR_DISTANCE ||
        !literal_write(ctx, region.else_instruction + 1, 2, 0) ||
        !literal_write(ctx, region.else_instruction + 2, 1, UINT32_C(0x3f800000))) {
        return false;
    }
    const USILInstruction *square_root = ctx->program->instructions + region.else_instruction - 1;
    const DXBCOperand *scalar =
        &ctx->program->instructions[region.else_instruction + 2].operands[0];
    if (square_root->opcode != USIL_OP_SQRT || square_root->operand_count != 2 ||
        square_root->precise_mask || square_root->saturate ||
        square_root->operands[0].type != OPERAND_TYPE_TEMP ||
        square_root->operands[0].register_index != scalar->register_index ||
        square_root->operands[0].destination_mask != scalar->destination_mask) {
        return false;
    }
    for (int index = first; index <= region.end_instruction; ++index) {
        if (ctx->skip_instruction[index] ||
            (ctx->compiler_model.claim_owner && ctx->compiler_model.claim_owner[index] >= 0) ||
            !usil_instruction_shape_valid(ctx->program, ctx->program->instructions + index)) {
            return false;
        }
        if (index > first && index < region.else_instruction &&
            ctx->cfg.instruction_flow[index].parent != first) {
            return false;
        }
    }
    const DXBCOperand *pair = &ctx->program->instructions[region.else_instruction + 1].operands[0];
    if (pair->register_index == scalar->register_index &&
        (pair->destination_mask & scalar->destination_mask)) {
        return false;
    }
    for (int item = 1; item <= 2; ++item) {
        const DXBCOperand *destination =
            &ctx->program->instructions[region.else_instruction + item].operands[0];
        for (int lane = 0; lane < 4; ++lane) {
            if (!(destination->destination_mask & (16 << lane))) {
                continue;
            }
            int definition = -1;
            for (int index = first + 1; index < region.else_instruction; ++index) {
                const USILInstruction *code = ctx->program->instructions + index;
                if (code->operand_count && code->operands[0].type == OPERAND_TYPE_TEMP &&
                    code->operands[0].register_index == destination->register_index &&
                    (code->operands[0].destination_mask & (16 << lane))) {
                    definition = index;
                }
            }
            int other = -1;
            if (definition < 0 ||
                !hlsl_scalar_join_definition(ctx,
                    region.join_block,
                    destination->register_index,
                    lane,
                    definition,
                    &other) ||
                other != region.else_instruction + item) {
                return false;
            }
        }
    }
    *entry = (BranchVectorEntry){
        .first = first, .alternate = region.else_instruction, .end = region.end_instruction};
    return true;
}

bool hlsl_branch_vector_matches(HLSLEmitterContext *ctx, int instruction) {
    BranchVectorEntry entry;
    return matches(ctx, instruction, &entry);
}

bool hlsl_branch_vector_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->branch_vector_plan) {
        return false;
    }
    struct HLSLBranchVectorPlan *plan = NULL;
    for (int index = 0; index < ctx->program->instruction_count; ++index) {
        BranchVectorEntry entry;
        if ((plan && plan->count == BRANCH_VECTOR_LIMIT) || !matches(ctx, index, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        char name[80];
        const int length = snprintf(name, sizeof(name), "dxbc_branch_vector_%d", index);
        if (length < 0 || (size_t)length >= sizeof(name) ||
            !hlsl_allocate_interface_name(ctx, name, entry.name)) {
            free(plan);
            return false;
        }
        if (hlsl_compiler_reserve_region(ctx, entry.first, entry.end)) {
            plan->entries[plan->count++] = entry;
        }
    }
    if (plan && !plan->count) {
        free(plan);
        plan = NULL;
    }
    ctx->branch_vector_plan = plan;
    return true;
}

void hlsl_branch_vector_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->branch_vector_plan);
        ctx->branch_vector_plan = NULL;
    }
}

static bool emit_entry(HLSLEmitterContext *ctx, const BranchVectorEntry *entry, int index) {
    char sources[2][256];
    char destinations[2][256];
    const char *casts[2];
    for (int item = 0; item < 2; ++item) {
        const DXBCOperand *destination =
            &ctx->program->instructions[entry->alternate + item + 1].operands[0];
        DXBCOperand source = *destination;
        source.swizzle_mode = 1;
        for (unsigned lane = 0; lane < 4; ++lane) {
            source.swizzle[lane] = (uint8_t)lane;
        }
        const int mask = destination->destination_mask;
        format_operand_hlsl(
            ctx, &source, false, false, mask, false, sources[item], sizeof(sources[item]));
        format_native_dest_operand_hlsl(
            ctx, destination, mask, false, destinations[item], sizeof(destinations[item]));
        const HLSLBackingStorage storage =
            hlsl_operand_backing_storage(ctx, destination, mask, true);
        if (storage == HLSL_BACKING_STORAGE_INVALID || storage == HLSL_BACKING_STORAGE_MIXED) {
            return false;
        }
        casts[item] = storage == HLSL_BACKING_STORAGE_UINT   ? "asuint("
                      : storage == HLSL_BACKING_STORAGE_SINT ? "asint("
                                                             : "";
    }
    if (index == entry->first) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "float3 %s;\n", entry->name);
        hlsl_emit_instruction(ctx, ctx->program->instructions + index);
    } else if (index == entry->alternate) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = float3(%s, %s);\n", entry->name, sources[0], sources[1]);
        hlsl_emit_instruction(ctx, ctx->program->instructions + index);
    } else if (index == entry->alternate + 1) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = float3(0.0f, 0.0f, 1.0f);\n", entry->name);
    } else if (index == entry->end) {
        hlsl_emit_instruction(ctx, ctx->program->instructions + index);
        for (int item = 0; item < 2; ++item) {
            sb_append_spaces(ctx->sb, ctx->indent);
            sb_appendf(ctx->sb,
                "%s = %s%s.%s%s;\n",
                destinations[item],
                casts[item],
                entry->name,
                item ? "z" : "xy",
                casts[item][0] ? ")" : "");
        }
    }
    return sb_ok(ctx->sb);
}

int hlsl_branch_vector_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLBranchVectorPlan *plan = ctx->branch_vector_plan;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const BranchVectorEntry *entry = plan->entries + index;
        if (instruction == entry->first ||
            (instruction >= entry->alternate && instruction <= entry->end)) {
            return emit_entry(ctx, entry, instruction) ? 1 : -1;
        }
    }
    return 0;
}
