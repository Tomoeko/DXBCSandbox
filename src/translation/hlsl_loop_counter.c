// SPDX-License-Identifier: GPL-3.0-only

#include "hlsl_loop_counter.h"
#include "hlsl_scalar_value.h"
#include "translation/usil_validation.h"

#include <stdio.h>
#include <stdlib.h>

enum { COUNTER_REGION_LIMIT = 64, COUNTER_PLAN_LIMIT = 16 };

typedef struct {
    int initial;
    int loop;
    int increment;
    int end;
    unsigned remaining_initial_mask;
    char name[96];
} LoopCounterEntry;

struct HLSLLoopCounterPlan {
    LoopCounterEntry entries[COUNTER_PLAN_LIMIT];
    unsigned count;
};

static bool node(const USILInstruction *instruction, USILOpcode opcode, int operands) {
    if (instruction->opcode != opcode || instruction->operand_count != operands ||
        instruction->saturate || instruction->precise_mask ||
        instruction->condition_test != DXBC_INSTRUCTION_TEST_NONE) {
        return false;
    }
    for (int operand = 0; operand < operands; ++operand) {
        if (!hlsl_scalar_modifier(instruction->operands + operand, 0)) {
            return false;
        }
    }
    return true;
}

static int destination_lane(HLSLEmitterContext *ctx, const DXBCOperand *value) {
    if (value->type != OPERAND_TYPE_TEMP || !hlsl_scalar_register(ctx, value)) {
        return -1;
    }
    for (int lane = 0; lane < 4; ++lane) {
        if (value->destination_mask == (16 << lane)) {
            return lane;
        }
    }
    return -1;
}

static bool source(HLSLEmitterContext *ctx, const DXBCOperand *value, int reg, int lane) {
    return value->type == OPERAND_TYPE_TEMP && hlsl_scalar_register(ctx, value) &&
           value->register_index == reg && is_replicate_swizzle(value) &&
           usil_operand_source_component(value, 0) == lane;
}

static bool immediate(const DXBCOperand *value, uint32_t word) {
    return value->type == OPERAND_TYPE_IMMEDIATE32 && value->imm_value_count == 1 &&
           value->immediate_word_count == 1 && value->immediate_words[0] == word &&
           value->imm_values[0] == word;
}

static bool zero_initial(const DXBCOperand *value) {
    if (value->type != OPERAND_TYPE_IMMEDIATE32 ||
        (value->imm_value_count != 1 && value->imm_value_count != 4) ||
        value->imm_value_count != value->immediate_word_count) {
        return false;
    }
    for (int lane = 0; lane < value->imm_value_count; ++lane) {
        if (value->imm_values[lane] || value->immediate_words[lane]) {
            return false;
        }
    }
    return true;
}

static bool matches(HLSLEmitterContext *ctx, int loop, LoopCounterEntry *entry) {
    const USILProgram *program = ctx->program;
    if (!ctx->use_uint_temps || !ctx->cfg.instruction_flow || loop < 1 ||
        loop >= program->instruction_count - 2 ||
        !node(program->instructions + loop, USIL_OP_LOOP, 0)) {
        return false;
    }
    const int end = ctx->cfg.instruction_flow[loop].end;
    const int initial = loop - 1;
    if (end <= loop + 2 || end >= program->instruction_count ||
        end - initial >= COUNTER_REGION_LIMIT ||
        !node(program->instructions + end, USIL_OP_ENDLOOP, 0)) {
        return false;
    }
    const USILInstruction *initialize = program->instructions + initial;
    const USILInstruction *convert = program->instructions + loop + 1;
    const int lane = is_replicate_swizzle(convert->operands + 1)
                         ? usil_operand_source_component(convert->operands + 1, 0)
                         : -1;
    const int converted_lane = destination_lane(ctx, convert->operands);
    if (lane < 0 || lane > 3 || converted_lane < 0 || !node(initialize, USIL_OP_MOV, 2) ||
        initialize->operands[0].type != OPERAND_TYPE_TEMP ||
        !hlsl_scalar_register(ctx, initialize->operands) ||
        (initialize->operands[0].destination_mask & ~240) ||
        !(initialize->operands[0].destination_mask & (16 << lane)) ||
        !zero_initial(initialize->operands + 1) || !node(convert, USIL_OP_ITOF, 2)) {
        return false;
    }
    const int reg = initialize->operands[0].register_index;
    const unsigned mask = 1u << (unsigned)lane;
    if (!source(ctx, convert->operands + 1, reg, lane) ||
        (convert->operands[0].register_index == reg && converted_lane == lane)) {
        return false;
    }
    int increment = -1;
    bool sampled = false;
    for (int index = initial; index <= end; ++index) {
        const USILInstruction *instruction = program->instructions + index;
        if (ctx->skip_instruction[index] ||
            (ctx->inst_reg_is_scrambled && hlsl_register_is_scrambled(ctx, index, reg)) ||
            ctx->cfg.instruction_block[index] < 0 ||
            (index != loop && instruction->opcode == USIL_OP_LOOP) ||
            instruction->opcode == USIL_OP_CONTINUE || instruction->opcode == USIL_OP_CONTINUEC ||
            instruction->opcode == USIL_OP_SWITCH || instruction->opcode == USIL_OP_RET) {
            return false;
        }
        unsigned reads = 0;
        unsigned writes = 0;
        if (!hlsl_compiler_temp_access_masks(program, instruction, reg, &reads, &writes)) {
            return false;
        }
        if (index == initial) {
            if ((reads & mask) ||
                writes != (unsigned)initialize->operands[0].destination_mask >> 4u) {
                return false;
            }
        } else if (index == loop + 1) {
            if (reads != mask || (writes & mask)) {
                return false;
            }
        } else if ((reads | writes) & mask) {
            if (increment >= 0 || !node(instruction, USIL_OP_IADD, 3) || reads != mask ||
                writes != mask || destination_lane(ctx, instruction->operands) != lane ||
                !source(ctx, instruction->operands + 1, reg, lane) ||
                !immediate(instruction->operands + 2, 1)) {
                return false;
            }
            increment = index;
        }
        sampled |= instruction->opcode == USIL_OP_SAMPLE_L;
    }
    if (!sampled || increment < 0 ||
        !hlsl_compiler_temp_lanes_dead_in_cfg(ctx, end + 1, reg, mask)) {
        return false;
    }
    *entry = (LoopCounterEntry){.initial = initial,
        .loop = loop,
        .increment = increment,
        .end = end,
        .remaining_initial_mask = initialize->operands[0].destination_mask & ~(16u << lane)};
    return true;
}

bool hlsl_loop_counter_matches(HLSLEmitterContext *ctx, int loop) {
    LoopCounterEntry entry = {0};
    return hlsl_scalar_graph_supported(ctx) && matches(ctx, loop, &entry);
}

static bool storage_supported(HLSLEmitterContext *ctx, const LoopCounterEntry *entry) {
    if (!ctx->has_int_temp || !ctx->has_ftoi_temp || !ctx->has_deferred_float ||
        !ctx->has_write_redirect) {
        return false;
    }
    const DXBCOperand *destination = ctx->program->instructions[entry->loop + 1].operands;
    const DXBCOperand *initial = ctx->program->instructions[entry->initial].operands;
    if (entry->remaining_initial_mask &&
        hlsl_operand_backing_storage(ctx, initial, initial->destination_mask, true) !=
            HLSL_BACKING_STORAGE_UINT) {
        return false;
    }
    return hlsl_operand_backing_storage(ctx, destination, destination->destination_mask, true) ==
           HLSL_BACKING_STORAGE_UINT;
}

bool hlsl_loop_counter_prepare(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->program || ctx->loop_counter_plan) {
        return false;
    }
    if (!hlsl_scalar_graph_supported(ctx)) {
        return true;
    }
    struct HLSLLoopCounterPlan *plan = NULL;
    for (int loop = 1; loop < ctx->program->instruction_count - 2; ++loop) {
        if (plan && plan->count == COUNTER_PLAN_LIMIT) {
            break;
        }
        LoopCounterEntry entry = {0};
        if (!matches(ctx, loop, &entry) || !storage_supported(ctx, &entry)) {
            continue;
        }
        if (!plan) {
            plan = calloc(1, sizeof(*plan));
            if (!plan) {
                return false;
            }
        }
        char candidate[80];
        const int length = snprintf(candidate, sizeof(candidate), "dxbc_loop_counter_%d", loop);
        if (length < 0 || (size_t)length >= sizeof(candidate) ||
            !hlsl_allocate_interface_name(ctx, candidate, entry.name)) {
            free(plan);
            return false;
        }
        plan->entries[plan->count++] = entry;
        loop = entry.end;
    }
    if (!plan) {
        return true;
    }
    unsigned claimed = 0;
    for (unsigned index = 0; index < plan->count; ++index) {
        const LoopCounterEntry entry = plan->entries[index];
        if (hlsl_compiler_reserve_region(ctx, entry.initial, entry.end)) {
            plan->entries[claimed++] = entry;
        }
    }
    if (!claimed) {
        free(plan);
        return true;
    }
    plan->count = claimed;
    ctx->loop_counter_plan = plan;
    return true;
}

void hlsl_loop_counter_dispose(HLSLEmitterContext *ctx) {
    if (ctx) {
        free(ctx->loop_counter_plan);
        ctx->loop_counter_plan = NULL;
    }
}

static bool emit_conversion(HLSLEmitterContext *ctx, const LoopCounterEntry *entry) {
    const DXBCOperand *destination = ctx->program->instructions[entry->loop + 1].operands;
    StringBuilder name;
    sb_init(&name);
    const bool formatted = format_native_dest_operand_hlsl_sb(
        ctx, destination, destination->destination_mask, false, &name);
    if (formatted) {
        sb_append_spaces(ctx->sb, ctx->indent);
        sb_appendf(ctx->sb, "%s = asuint((float)asint(%s));\n", name.buf, entry->name);
    }
    sb_free(&name);
    return formatted && sb_ok(ctx->sb);
}

static bool emit_remaining_initial(HLSLEmitterContext *ctx, const LoopCounterEntry *entry) {
    if (!entry->remaining_initial_mask) {
        return true;
    }
    const DXBCOperand *destination = ctx->program->instructions[entry->initial].operands;
    StringBuilder name;
    sb_init(&name);
    const bool formatted = format_native_dest_operand_hlsl_sb(
        ctx, destination, (int)entry->remaining_initial_mask, false, &name);
    if (formatted) {
        const int width = get_mask_component_count((int)entry->remaining_initial_mask);
        sb_append_spaces(ctx->sb, ctx->indent);
        if (width == 1) {
            sb_appendf(ctx->sb, "%s = 0u;\n", name.buf);
        } else {
            sb_appendf(ctx->sb, "%s = (uint%d)0;\n", name.buf, width);
        }
    }
    sb_free(&name);
    return formatted && sb_ok(ctx->sb);
}

int hlsl_loop_counter_instruction(HLSLEmitterContext *ctx, int instruction) {
    const struct HLSLLoopCounterPlan *plan = ctx ? ctx->loop_counter_plan : NULL;
    if (!plan) {
        return 0;
    }
    for (unsigned index = 0; index < plan->count; ++index) {
        const LoopCounterEntry *entry = plan->entries + index;
        if (instruction != entry->initial && instruction != entry->loop + 1 &&
            instruction != entry->increment) {
            continue;
        }
        if (!sb_ok(ctx->sb)) {
            return -1;
        }
        if (instruction == entry->loop + 1) {
            return emit_conversion(ctx, entry) ? 1 : -1;
        }
        if (instruction == entry->initial && !emit_remaining_initial(ctx, entry)) {
            return -1;
        }
        sb_append_spaces(ctx->sb, ctx->indent);
        if (instruction == entry->initial) {
            sb_appendf(ctx->sb, "uint %s = 0u;\n", entry->name);
        } else {
            sb_appendf(ctx->sb, "%s += 1u;\n", entry->name);
        }
        return sb_ok(ctx->sb) ? 1 : -1;
    }
    return 0;
}
