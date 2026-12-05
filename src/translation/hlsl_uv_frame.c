// SPDX-License-Identifier: GPL-3.0-only

#include "translation/hlsl_uv_frame.h"
#include "translation/hlsl_scalar_value.h"
#include "translation/hlsl_uv_rotation.h"
#include "translation/hlsl_declaration_order.h"
#include "translation/usil_validation.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { UV_FRAME_REGISTER_LIMIT = 64, UV_FRAME_INSTRUCTION_LIMIT = 4096, UV_FRAME_FLOW_LIMIT = 64 };

typedef struct HLSLUVFramePlan {
    int branch;
    int sample;
    int main_definition;
    int layer;
    int layer_end;
    int coordinate;
    int direction;
    int offset;
    int original_input;
    int uv_input[3];
    int uv_component[3];
    int color_input;
    int deferred_input;
    int color_register;
    int color_order[4];
    size_t entry;
    size_t *offsets;
} HLSLUVFramePlan;

typedef struct {
    uint8_t incoming[UV_FRAME_REGISTER_LIMIT];
    uint8_t first[UV_FRAME_REGISTER_LIMIT];
    USILOpcode opcode;
    bool has_else;
} LaneFlow;

static bool plain_operand(const DXBCOperand *operand) {
    return hlsl_scalar_modifier(operand, 0) && !operand->rel_op0 && !operand->rel_op1 &&
           !operand->rel_op2;
}

static bool physical_sources(const USILProgram *program,
    const USILInstruction *instruction,
    uint8_t reads[UV_FRAME_REGISTER_LIMIT],
    uint8_t writes[UV_FRAME_REGISTER_LIMIT]) {
    memset(reads, 0, UV_FRAME_REGISTER_LIMIT);
    memset(writes, 0, UV_FRAME_REGISTER_LIMIT);
    for (int index = 0; index < instruction->operand_count; ++index) {
        const DXBCOperand *operand = instruction->operands + index;
        USILOperandUseInfo use;
        if (!usil_instruction_operand_use(program, instruction, index, &use)) {
            return false;
        }
        if (operand->type != OPERAND_TYPE_TEMP) {
            continue;
        }
        const int reg = operand->register_index;
        if (reg < 0 || reg >= program->temp_count || reg >= UV_FRAME_REGISTER_LIMIT ||
            operand->rel_op0 || operand->rel_op1 || operand->rel_op2) {
            return false;
        }
        if (use.use == USIL_OPERAND_USE_DESTINATION) {
            writes[reg] |= usil_operand_destination_lane_mask(operand);
        } else if (use.use == USIL_OPERAND_USE_SOURCE) {
            for (int lane = 0; lane < 4; ++lane) {
                if (use.source_lane_mask & (1u << lane)) {
                    const int component = usil_operand_source_component(operand, lane);
                    if (component < 0) {
                        return false;
                    }
                    reads[reg] |= (uint8_t)(1u << component);
                }
            }
        } else {
            return false;
        }
    }
    return true;
}

/* Intersection proves definitions inside a helper. Union conservatively keeps
 * potentially live caller values when checking that helper scratch is dead. */
static bool lane_flow(USILOpcode opcode,
    uint8_t lanes[UV_FRAME_REGISTER_LIMIT],
    LaneFlow stack[UV_FRAME_FLOW_LIMIT],
    int *depth,
    bool definitions) {
    if (opcode == USIL_OP_IF || opcode == USIL_OP_LOOP) {
        if (*depth == UV_FRAME_FLOW_LIMIT) {
            return false;
        }
        LaneFlow *scope = stack + (*depth)++;
        memset(scope, 0, sizeof(*scope));
        scope->opcode = opcode;
        memcpy(scope->incoming, lanes, UV_FRAME_REGISTER_LIMIT);
    } else if (opcode == USIL_OP_ELSE) {
        if (!*depth || stack[*depth - 1].opcode != USIL_OP_IF || stack[*depth - 1].has_else) {
            return false;
        }
        LaneFlow *scope = stack + *depth - 1;
        scope->has_else = true;
        memcpy(scope->first, lanes, UV_FRAME_REGISTER_LIMIT);
        memcpy(lanes, scope->incoming, UV_FRAME_REGISTER_LIMIT);
    } else if (opcode == USIL_OP_ENDIF || opcode == USIL_OP_ENDLOOP) {
        if (!*depth) {
            return false;
        }
        const LaneFlow *scope = stack + --*depth;
        if ((opcode == USIL_OP_ENDIF) != (scope->opcode == USIL_OP_IF)) {
            return false;
        }
        const uint8_t *other = scope->has_else ? scope->first : scope->incoming;
        for (int reg = 0; reg < UV_FRAME_REGISTER_LIMIT; ++reg) {
            lanes[reg] = definitions ? lanes[reg] & other[reg] : lanes[reg] | other[reg];
        }
    } else if (opcode == USIL_OP_SWITCH || opcode == USIL_OP_CASE || opcode == USIL_OP_DEFAULT ||
               opcode == USIL_OP_ENDSWITCH) {
        return false;
    }
    return true;
}

static bool helper_closed(const USILProgram *program,
    int first,
    int end,
    const HLSLUVFramePlan *plan,
    bool sampled_loop,
    uint8_t changed[UV_FRAME_REGISTER_LIMIT]) {
    uint8_t defined[UV_FRAME_REGISTER_LIMIT] = {0};
    defined[plan->coordinate] = 12u;
    defined[sampled_loop ? plan->direction : plan->offset] |= sampled_loop ? 7u : 3u;
    LaneFlow stack[UV_FRAME_FLOW_LIMIT];
    int depth = 0;
    for (int index = first; index < end; ++index) {
        const USILInstruction *instruction = program->instructions + index;
        uint8_t reads[UV_FRAME_REGISTER_LIMIT];
        uint8_t writes[UV_FRAME_REGISTER_LIMIT];
        USILEffectFlags effects;
        if (instruction->precise_mask || instruction->opcode == USIL_OP_RET ||
            !usil_instruction_effects(program, instruction, &effects) ||
            (effects & ~(USIL_EFFECT_CONTROL | USIL_EFFECT_RESOURCE_READ)) ||
            !physical_sources(program, instruction, reads, writes)) {
            return false;
        }
        for (int reg = 0; reg < program->temp_count; ++reg) {
            if (reads[reg] & ~defined[reg]) {
                return false;
            }
            defined[reg] |= writes[reg];
            changed[reg] |= writes[reg];
        }
        for (int item = 0; item < instruction->operand_count; ++item) {
            const DXBCOperand *operand = instruction->operands + item;
            USILOperandUseInfo use;
            if (operand->min_precision ||
                !usil_instruction_operand_use(program, instruction, item, &use)) {
                return false;
            }
            if (operand->type == OPERAND_TYPE_INPUT) {
                if (operand->register_index != plan->original_input ||
                    use.use != USIL_OPERAND_USE_SOURCE || !plain_operand(operand)) {
                    return false;
                }
                for (int lane = 0; lane < 4; ++lane) {
                    if ((use.source_lane_mask & (1u << lane)) &&
                        usil_operand_source_component(operand, lane) > 1) {
                        return false;
                    }
                }
            }
        }
        if (!lane_flow(instruction->opcode, defined, stack, &depth, true)) {
            return false;
        }
    }
    return depth == 0;
}

static bool scratch_dead_after(
    const USILProgram *program, int first, uint8_t pending[UV_FRAME_REGISTER_LIMIT]) {
    LaneFlow stack[UV_FRAME_FLOW_LIMIT];
    int depth = 0;
    for (int index = first; index < program->instruction_count; ++index) {
        const USILInstruction *instruction = program->instructions + index;
        uint8_t reads[UV_FRAME_REGISTER_LIMIT];
        uint8_t writes[UV_FRAME_REGISTER_LIMIT];
        if (!physical_sources(program, instruction, reads, writes)) {
            return false;
        }
        for (int reg = 0; reg < program->temp_count; ++reg) {
            if (pending[reg] & reads[reg]) {
                return false;
            }
            pending[reg] &= (uint8_t)~writes[reg];
        }
        if (!lane_flow(instruction->opcode, pending, stack, &depth, false)) {
            return false;
        }
    }
    return true;
}

static bool nonzero_branch(const USILInstruction *instruction) {
    return instruction->opcode == USIL_OP_IF && instruction->operand_count == 1 &&
           instruction->condition_test == DXBC_INSTRUCTION_TEST_NONZERO &&
           !instruction->precise_mask && !instruction->saturate &&
           instruction->operands[0].type == OPERAND_TYPE_CONSTANT_BUFFER &&
           plain_operand(instruction->operands);
}

static bool source_pair_at(const DXBCOperand *operand,
    DXBCOperandType type,
    int reg,
    int logical_lane,
    int first,
    int second) {
    return operand->type == type && operand->register_index == reg && plain_operand(operand) &&
           usil_operand_source_component(operand, logical_lane) == first &&
           usil_operand_source_component(operand, logical_lane + 1) == second;
}

static bool source_pair(
    const DXBCOperand *operand, DXBCOperandType type, int reg, int first, int second) {
    return source_pair_at(operand, type, reg, 0, first, second);
}

static bool coordinate_write(const USILInstruction *instruction, int reg, uint8_t mask) {
    return instruction->operand_count > 0 && instruction->operands[0].type == OPERAND_TYPE_TEMP &&
           instruction->operands[0].register_index == reg &&
           usil_operand_destination_lane_mask(instruction->operands) == mask &&
           plain_operand(instruction->operands);
}

static bool sampled_packet(HLSLEmitterContext *ctx, int sample, HLSLUVFramePlan *plan) {
    static const USILOpcode operations[] = {USIL_OP_IF,
        USIL_OP_IF,
        USIL_OP_ADD,
        USIL_OP_MUL,
        USIL_OP_MOV,
        USIL_OP_MAD,
        USIL_OP_MUL,
        USIL_OP_MUL,
        USIL_OP_DIV,
        USIL_OP_MUL,
        USIL_OP_MOV,
        USIL_OP_MOV,
        USIL_OP_MOV,
        USIL_OP_MOV,
        USIL_OP_LOOP,
        USIL_OP_ITOF,
        USIL_OP_GE,
        USIL_OP_BREAKC,
        USIL_OP_ADD,
        USIL_OP_SAMPLE_L,
        USIL_OP_GE,
        USIL_OP_IF,
        USIL_OP_MOV,
        USIL_OP_MOV,
        USIL_OP_MOV,
        USIL_OP_BREAK,
        USIL_OP_ENDIF,
        USIL_OP_IADD,
        USIL_OP_MOV,
        USIL_OP_MOV,
        USIL_OP_MOV,
        USIL_OP_ENDLOOP,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_DIV,
        USIL_OP_MAD,
        USIL_OP_ADD,
        USIL_OP_ADD,
        USIL_OP_MOV,
        USIL_OP_ELSE,
        USIL_OP_MOV,
        USIL_OP_ENDIF,
        USIL_OP_ELSE,
        USIL_OP_IF,
        USIL_OP_SAMPLE_L,
        USIL_OP_ADD,
        USIL_OP_MUL,
        USIL_OP_MAD,
        USIL_OP_MAD,
        USIL_OP_ELSE,
        USIL_OP_MOV,
        USIL_OP_ENDIF,
        USIL_OP_ENDIF};
    const USILProgram *program = ctx->program;
    DXBCOperand coordinate;
    const int count = (int)(sizeof(operations) / sizeof(operations[0]));
    if (sample < count || !hlsl_uv_join_packet(ctx, sample, &coordinate)) {
        return false;
    }
    const int first = sample - count;
    for (int index = 0; index < count; ++index) {
        const USILInstruction *instruction = program->instructions + first + index;
        if (instruction->opcode != operations[index] || instruction->precise_mask ||
            !usil_instruction_shape_valid(program, instruction)) {
            return false;
        }
    }
    const USILInstruction *packet = program->instructions + first;
    const DXBCOperand *unit = packet[4].operands;
    const DXBCOperand *seed = packet[5].operands;
    const DXBCOperand *original = packet[39].operands + 2;
    if (!nonzero_branch(packet) || !nonzero_branch(packet + 1) || !nonzero_branch(packet + 45) ||
        unit->type != OPERAND_TYPE_TEMP || unit->register_index != coordinate.register_index ||
        usil_operand_destination_lane_mask(unit) != 2u ||
        packet[4].operands[1].type != OPERAND_TYPE_IMMEDIATE32 ||
        packet[4].operands[1].imm_values[0] != UINT32_C(0x3f800000) ||
        seed[2].type != OPERAND_TYPE_TEMP || !plain_operand(seed + 2) ||
        seed[2].register_index < 0 || seed[2].register_index >= program->temp_count ||
        !source_pair(seed + 3, OPERAND_TYPE_TEMP, coordinate.register_index, 2, 3) ||
        usil_operand_source_component(seed + 3, 2) != 1 || original->type != OPERAND_TYPE_INPUT ||
        !plain_operand(original) || original->register_index < 0 ||
        original->register_index >= HLSL_SM5_IO_REGISTER_COUNT ||
        !source_pair(original, OPERAND_TYPE_INPUT, original->register_index, 0, 1)) {
        return false;
    }
    for (int lane = 0; lane < 3; ++lane) {
        if (usil_operand_source_component(seed + 2, lane) != lane) {
            return false;
        }
    }
    const DXBCOperand *offset = packet[50].operands + 2;
    if (offset->type != OPERAND_TYPE_TEMP || offset->register_index < 0 ||
        offset->register_index >= program->temp_count ||
        !source_pair(offset, OPERAND_TYPE_TEMP, offset->register_index, 1, 0) ||
        !source_pair_at(
            packet[49].operands + 2, OPERAND_TYPE_TEMP, offset->register_index, 2, 1, 0) ||
        coordinate.register_index == seed[2].register_index ||
        coordinate.register_index == offset->register_index) {
        return false;
    }
    const int low_writes[] = {39, 42, 50, 52};
    const int high_writes[] = {40, 49};
    for (size_t index = 0; index < sizeof(low_writes) / sizeof(low_writes[0]); ++index) {
        if (!coordinate_write(packet + low_writes[index], coordinate.register_index, 3u)) {
            return false;
        }
    }
    for (size_t index = 0; index < sizeof(high_writes) / sizeof(high_writes[0]); ++index) {
        if (!coordinate_write(packet + high_writes[index], coordinate.register_index, 12u)) {
            return false;
        }
    }
    if (!source_pair(packet[42].operands + 1, OPERAND_TYPE_INPUT, original->register_index, 0, 1) ||
        !source_pair(packet[52].operands + 1, OPERAND_TYPE_INPUT, original->register_index, 0, 1) ||
        !source_pair(packet[50].operands + 3, OPERAND_TYPE_INPUT, original->register_index, 0, 1)) {
        return false;
    }
    plan->branch = first;
    plan->sample = sample;
    plan->coordinate = coordinate.register_index;
    plan->direction = seed[2].register_index;
    plan->offset = offset->register_index;
    plan->original_input = original->register_index;
    uint8_t changed[UV_FRAME_REGISTER_LIMIT] = {0};
    if (!helper_closed(program, first + 2, first + 41, plan, true, changed) ||
        !helper_closed(program, first + 46, first + 51, plan, false, changed)) {
        return false;
    }
    changed[plan->coordinate] = 0;
    return scratch_dead_after(program, sample, changed);
}

static bool input_read_before(const USILProgram *program, int reg, int end) {
    for (int index = 0; index < end; ++index) {
        const USILInstruction *instruction = program->instructions + index;
        for (int item = 0; item < instruction->operand_count; ++item) {
            if (instruction->operands[item].type == OPERAND_TYPE_INPUT &&
                instruction->operands[item].register_index == reg) {
                return true;
            }
        }
    }
    return false;
}

static bool input_fields(const USILProgram *program, HLSLUVFramePlan *plan) {
    plan->color_input = -1;
    plan->deferred_input = -1;
    for (int index = 0; index < plan->branch; ++index) {
        const USILInstruction *instruction = program->instructions + index;
        if (instruction->opcode != USIL_OP_SQRT || instruction->operand_count != 2 ||
            instruction->operands[1].type != OPERAND_TYPE_INPUT ||
            usil_operand_destination_lane_mask(instruction->operands) != 7u) {
            continue;
        }
        const DXBCOperand *source = instruction->operands + 1;
        if (!plain_operand(source) || usil_operand_source_component(source, 0) != 0 ||
            usil_operand_source_component(source, 1) != 1 ||
            usil_operand_source_component(source, 2) != 2 ||
            (plan->color_input >= 0 && plan->color_input != source->register_index)) {
            return false;
        }
        plan->color_input = source->register_index;
    }
    for (int index = 0; index < program->input_count; ++index) {
        const DXBCSignatureElement *input = program->inputs + index;
        if (input->mask != 7u || input->component_type != 3u ||
            input_read_before(program, (int)input->register_id, plan->branch)) {
            continue;
        }
        if (plan->deferred_input >= 0 && plan->deferred_input != (int)input->register_id) {
            return false;
        }
        plan->deferred_input = (int)input->register_id;
    }
    return plan->color_input >= 0 && plan->deferred_input >= 0;
}

static bool layer_packet(HLSLEmitterContext *ctx, HLSLUVFramePlan *plan) {
    const USILProgram *program = ctx->program;
    const int limit = plan->sample + 256 < program->instruction_count ? plan->sample + 256
                                                                      : program->instruction_count;
    for (int index = plan->sample + 3; index + 5 < limit; ++index) {
        const USILInstruction *layer = program->instructions + index;
        if (!nonzero_branch(layer) || layer[1].opcode != USIL_OP_IEQ ||
            layer[1].operand_count != 3 ||
            usil_operand_destination_lane_mask(layer[1].operands) != 15u ||
            layer[1].operands[2].type != OPERAND_TYPE_IMMEDIATE32) {
            continue;
        }
        bool modes = true;
        for (int lane = 0; lane < 4; ++lane) {
            modes &= layer[1].operands[2].imm_values[lane] == (uint32_t)lane + 1u;
        }
        if (!modes || layer[2].opcode != USIL_OP_MOVC || layer[3].opcode != USIL_OP_MOVC ||
            layer[4].opcode != USIL_OP_MOVC || layer[5].opcode != USIL_OP_MOVC ||
            !source_pair_at(layer[2].operands + 3, OPERAND_TYPE_TEMP, plan->coordinate, 2, 0, 1)) {
            continue;
        }
        for (int field = 0; field < 3; ++field) {
            const DXBCOperand *source = layer[2 + field].operands + 2;
            const int first = usil_operand_source_component(source, 2);
            if (source->type != OPERAND_TYPE_INPUT || !plain_operand(source) ||
                (first != 0 && first != 2) ||
                usil_operand_source_component(source, 3) != first + 1) {
                return false;
            }
            plan->uv_input[field] = source->register_index;
            plan->uv_component[field] = first;
        }
        const USILInstruction *color = layer - 2;
        if (color->opcode != USIL_OP_MUL || color->operand_count != 3 || color->precise_mask ||
            color->saturate || color->operands[0].type != OPERAND_TYPE_TEMP ||
            usil_operand_destination_lane_mask(color->operands) != 15u ||
            color->operands[1].type != OPERAND_TYPE_TEMP || !plain_operand(color->operands + 1) ||
            color->operands[2].type != OPERAND_TYPE_CONSTANT_BUFFER ||
            !plain_operand(color->operands + 2)) {
            return false;
        }
        unsigned seen = 0;
        for (int lane = 0; lane < 4; ++lane) {
            const int component = usil_operand_source_component(color->operands + 1, lane);
            if (component < 0 || (seen & (1u << component)) ||
                usil_operand_source_component(color->operands + 2, lane) != component) {
                return false;
            }
            seen |= 1u << component;
            plan->color_order[lane] = component;
        }
        plan->color_register = color->operands[0].register_index;
        plan->layer = index;
        plan->layer_end = ctx->cfg.instruction_flow[index].end;
        if (plan->color_register < 0 || plan->color_register >= program->temp_count ||
            plan->color_register == plan->coordinate || plan->layer_end <= index ||
            plan->layer_end - index > 512 || plan->layer_end >= program->instruction_count) {
            return false;
        }
        for (int node = index; node <= plan->layer_end; ++node) {
            const USILInstruction *instruction = program->instructions + node;
            USILEffectFlags effects;
            if (!usil_instruction_shape_valid(program, instruction) ||
                !usil_instruction_effects(program, instruction, &effects) ||
                (effects & ~(USIL_EFFECT_CONTROL | USIL_EFFECT_RESOURCE_READ |
                               USIL_EFFECT_QUAD_CONTEXT)) ||
                instruction->opcode == USIL_OP_RET || instruction->precise_mask) {
                return false;
            }
            for (int item = 0; item < instruction->operand_count; ++item) {
                USILOperandUseInfo use;
                if (instruction->operands[item].min_precision ||
                    !usil_instruction_operand_use(program, instruction, item, &use) ||
                    instruction->operands[item].type == OPERAND_TYPE_OUTPUT) {
                    return false;
                }
                if (use.use == USIL_OPERAND_USE_DESTINATION &&
                    instruction->operands[item].type == OPERAND_TYPE_TEMP &&
                    instruction->operands[item].register_index == plan->coordinate) {
                    return false;
                }
                if (instruction->operands[item].rel_op0 || instruction->operands[item].rel_op1 ||
                    instruction->operands[item].rel_op2) {
                    return false;
                }
            }
        }
        return true;
    }
    return false;
}

static bool frame_matches(HLSLEmitterContext *ctx, HLSLUVFramePlan *plan) {
    if (!hlsl_scalar_graph_supported(ctx) || !ctx->use_uint_temps || !ctx->has_int_temp ||
        !ctx->has_ftoi_temp || !ctx->has_write_redirect || !ctx->has_deferred_float ||
        ctx->program->temp_count < 1 || ctx->program->temp_count > UV_FRAME_REGISTER_LIMIT ||
        ctx->program->instruction_count > UV_FRAME_INSTRUCTION_LIMIT ||
        ctx->program->indexable_temp_count || ctx->expression_source_map) {
        return false;
    }
    const USILProgram *program = ctx->program;
    for (int reg = 0; reg < program->temp_count; ++reg) {
        if (is_register_decomposed(ctx, reg)) {
            return false;
        }
        for (int lane = 0; lane < 4; ++lane) {
            if (ctx->has_int_temp[reg][lane] || ctx->has_ftoi_temp[reg][lane] ||
                ctx->has_write_redirect[reg][lane] || ctx->has_deferred_float[reg][lane]) {
                return false;
            }
        }
    }
    bool found = false;
    for (int index = 55; index < program->instruction_count; ++index) {
        HLSLUVFramePlan candidate = {0};
        if (!sampled_packet(ctx, index, &candidate)) {
            continue;
        }
        if (found || !input_fields(program, &candidate) || !layer_packet(ctx, &candidate)) {
            return false;
        }
        *plan = candidate;
        found = true;
    }
    if (!found) {
        return false;
    }
    plan->main_definition = -1;
    for (int index = 0; index < plan->branch; ++index) {
        const USILInstruction *instruction = program->instructions + index;
        for (int item = 0; item < instruction->operand_count; ++item) {
            USILOperandUseInfo use;
            if (!usil_instruction_operand_use(program, instruction, item, &use)) {
                return false;
            }
            const DXBCOperand *operand = instruction->operands + item;
            if (use.use == USIL_OPERAND_USE_DESTINATION && operand->type == OPERAND_TYPE_TEMP &&
                operand->register_index == plan->coordinate &&
                (usil_operand_destination_lane_mask(operand) & 12u)) {
                if (usil_operand_destination_lane_mask(operand) != 12u) {
                    return false;
                }
                plan->main_definition = index;
            }
        }
    }
    if (plan->main_definition < 0 || !hlsl_cfg_dominates(&ctx->cfg,
                                         ctx->cfg.instruction_block[plan->main_definition],
                                         ctx->cfg.instruction_block[plan->branch])) {
        return false;
    }
    uint8_t main_reads[UV_FRAME_REGISTER_LIMIT];
    uint8_t main_writes[UV_FRAME_REGISTER_LIMIT];
    if (!physical_sources(
            program, program->instructions + plan->main_definition, main_reads, main_writes) ||
        (main_reads[plan->coordinate] & 12u)) {
        return false;
    }
    for (int index = plan->main_definition; index < program->instruction_count; ++index) {
        if (index >= plan->branch && index < plan->sample) {
            continue;
        }
        const USILInstruction *instruction = program->instructions + index;
        for (int item = 0; item < instruction->operand_count; ++item) {
            const DXBCOperand *operand = instruction->operands + item;
            if (operand->type != OPERAND_TYPE_TEMP || operand->register_index != plan->coordinate) {
                continue;
            }
            USILOperandUseInfo use;
            if (!usil_instruction_operand_use(program, instruction, item, &use) ||
                (ctx->inst_reg_is_scrambled &&
                    hlsl_register_is_scrambled(ctx, index, plan->coordinate)) ||
                (use.use == USIL_OPERAND_USE_DESTINATION &&
                    usil_operand_destination_lane_mask(operand) != 12u)) {
                return false;
            }
        }
    }
    return true;
}

bool hlsl_uv_frame_prepare(HLSLEmitterContext *ctx) {
    HLSLUVFramePlan candidate = {0};
    if (!ctx || ctx->uv_frame || !frame_matches(ctx, &candidate)) {
        return true;
    }
    HLSLUVFramePlan *plan = calloc(1, sizeof(*plan));
    if (!plan) {
        return false;
    }
    *plan = candidate;
    const size_t count = (size_t)ctx->program->instruction_count + 1u;
    plan->offsets = malloc(count * sizeof(*plan->offsets));
    if (!plan->offsets) {
        free(plan);
        return false;
    }
    for (size_t index = 0; index < count; ++index) {
        plan->offsets[index] = SIZE_MAX;
    }
    plan->entry = SIZE_MAX;
    ctx->uv_frame = plan;
    return true;
}

void hlsl_uv_frame_dispose(HLSLEmitterContext *ctx) {
    if (ctx && ctx->uv_frame) {
        free(ctx->uv_frame->offsets);
        free(ctx->uv_frame);
        ctx->uv_frame = NULL;
    }
}

void hlsl_uv_frame_entry(HLSLEmitterContext *ctx) {
    if (ctx && ctx->uv_frame) {
        ctx->uv_frame->entry = ctx->sb->len;
    }
}

void hlsl_uv_frame_instruction(HLSLEmitterContext *ctx, int instruction) {
    if (ctx && ctx->uv_frame && instruction >= 0 && instruction < ctx->program->instruction_count) {
        ctx->uv_frame->offsets[instruction] = ctx->sb->len;
    }
}

void hlsl_uv_frame_finish(HLSLEmitterContext *ctx) {
    if (ctx && ctx->uv_frame) {
        ctx->uv_frame->offsets[ctx->program->instruction_count] = ctx->sb->len;
    }
}

typedef struct {
    char state[64];
    char data[64];
    char walk[64];
    char offset[64];
    char layer[64];
    char main_uv[64];
    char original_uv[64];
    char direction[64];
    char shift[64];
} FrameNames;

typedef struct {
    const char *source;
    size_t length;
    const HLSLUVFramePlan *plan;
    const FrameNames *names;
    unsigned char inputs[HLSL_SM5_IO_REGISTER_COUNT];
} FrameSource;

static bool identifier_start(unsigned char value) {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || value == '_';
}

static bool identifier_character(unsigned char value) {
    return identifier_start(value) || (value >= '0' && value <= '9');
}

static size_t identifier_end(const char *source, size_t first, size_t end) {
    size_t index = first;
    while (index < end && identifier_character((unsigned char)source[index])) {
        ++index;
    }
    return index;
}

/* Operate only on the emitter's own statement text. Comments and quoted
 * metadata are copied opaquely; neither can manufacture a register token. */
static size_t opaque_end(const char *source, size_t first, size_t end) {
    if (first + 1u < end && source[first] == '/' && source[first + 1u] == '/') {
        size_t index = first + 2u;
        while (index < end && source[index] != '\n') {
            ++index;
        }
        return index;
    }
    if (first + 1u < end && source[first] == '/' && source[first + 1u] == '*') {
        for (size_t index = first + 2u; index + 1u < end; ++index) {
            if (source[index] == '*' && source[index + 1u] == '/') {
                return index + 2u;
            }
        }
        return SIZE_MAX;
    }
    if (source[first] == '"' || source[first] == '\'') {
        const char quote = source[first];
        for (size_t index = first + 1u; index < end; ++index) {
            if (source[index] == '\\') {
                ++index;
            } else if (source[index] == quote) {
                return index + 1u;
            }
        }
        return SIZE_MAX;
    }
    return first;
}

static bool token_equal(const char *source, size_t first, size_t end, const char *text) {
    const size_t size = strlen(text);
    return end - first == size && memcmp(source + first, text, size) == 0;
}

static int register_token(const char *source, size_t first, size_t end, char prefix) {
    if (first + 1u >= end || source[first] != prefix) {
        return -1;
    }
    unsigned reg = 0;
    for (size_t index = first + 1u; index < end; ++index) {
        if (source[index] < '0' || source[index] > '9' || reg > 4096u) {
            return -1;
        }
        reg = reg * 10u + (unsigned)(source[index] - '0');
    }
    return reg <= 4096u ? (int)reg : -1;
}

static bool choose_names(const char *source, size_t length, FrameNames *names) {
    static const char *parts[] = {
        "state", "data", "walk", "offset", "layer", "main", "original", "direction", "shift"};
    char *outputs[] = {names->state,
        names->data,
        names->walk,
        names->offset,
        names->layer,
        names->main_uv,
        names->original_uv,
        names->direction,
        names->shift};
    for (unsigned attempt = 0; attempt < 1024u; ++attempt) {
        for (size_t index = 0; index < sizeof(parts) / sizeof(parts[0]); ++index) {
            const int size =
                snprintf(outputs[index], 64, "dxbc_recovered_uv_%s_%u", parts[index], attempt);
            if (size < 0 || size >= 64) {
                return false;
            }
        }
        bool collision = false;
        for (size_t position = 0; position < length;) {
            const size_t opaque = opaque_end(source, position, length);
            if (opaque == SIZE_MAX) {
                return false;
            }
            if (opaque > position) {
                position = opaque;
            } else if (identifier_start((unsigned char)source[position])) {
                const size_t end = identifier_end(source, position, length);
                for (size_t index = 0; index < sizeof(parts) / sizeof(parts[0]); ++index) {
                    collision |= token_equal(source, position, end, outputs[index]);
                }
                position = end;
            } else {
                ++position;
            }
        }
        if (!collision) {
            return true;
        }
    }
    return false;
}

static bool input_declarations(FrameSource *view, size_t first, size_t end) {
    const char *source = view->source;
    for (size_t position = first; position < end;) {
        const size_t opaque = opaque_end(source, position, end);
        if (opaque == SIZE_MAX) {
            return false;
        }
        if (opaque > position) {
            position = opaque;
            continue;
        }
        if (!identifier_start((unsigned char)source[position])) {
            ++position;
            continue;
        }
        const size_t token_end = identifier_end(source, position, end);
        const unsigned char type = token_equal(source, position, token_end, "float4")  ? 1u
                                   : token_equal(source, position, token_end, "uint4") ? 2u
                                   : token_equal(source, position, token_end, "int4")  ? 3u
                                                                                       : 0u;
        size_t variable = token_end;
        while (variable < end && (source[variable] == ' ' || source[variable] == '\t')) {
            ++variable;
        }
        if (type && variable < end && identifier_start((unsigned char)source[variable])) {
            const size_t variable_end = identifier_end(source, variable, end);
            const int reg = register_token(source, variable, variable_end, 'v');
            if (reg >= 0) {
                if (reg >= HLSL_SM5_IO_REGISTER_COUNT || view->inputs[reg]) {
                    return false;
                }
                view->inputs[reg] = type;
            }
        }
        position = token_end;
    }
    const HLSLUVFramePlan *plan = view->plan;
    const int required[] = {plan->original_input,
        plan->color_input,
        plan->deferred_input,
        plan->uv_input[0],
        plan->uv_input[1],
        plan->uv_input[2]};
    for (size_t index = 0; index < sizeof(required) / sizeof(required[0]); ++index) {
        if (required[index] < 0 || required[index] >= HLSL_SM5_IO_REGISTER_COUNT ||
            view->inputs[required[index]] != 1u) {
            return false;
        }
    }
    return true;
}

static size_t horizontal_end(const char *source, size_t first, size_t end) {
    while (first < end && (source[first] == ' ' || source[first] == '\t' || source[first] == '\r' ||
                              source[first] == '\n')) {
        ++first;
    }
    return first;
}

static bool swizzle_at(const char *source, size_t first, size_t end, char mask[5], size_t *after) {
    mask[0] = '\0';
    *after = first;
    if (first == end || source[first] != '.') {
        return true;
    }
    size_t index = first + 1u;
    size_t count = 0;
    while (index < end && identifier_character((unsigned char)source[index])) {
        if (count == 4u || !strchr("xyzw", source[index])) {
            return false;
        }
        mask[count++] = source[index++];
    }
    mask[count] = '\0';
    *after = index;
    return count > 0u;
}

static bool append_input_alias(
    const FrameSource *view, StringBuilder *output, int reg, const char *mask) {
    const HLSLUVFramePlan *plan = view->plan;
    const char *field = NULL;
    if (!strcmp(mask, "xyz")) {
        if (reg == plan->color_input) {
            field = "light";
        } else if (reg == plan->deferred_input) {
            field = "indirect";
        }
    }
    for (int index = 0; !field && index < 3; ++index) {
        if (reg == plan->uv_input[index] &&
            !strcmp(mask, plan->uv_component[index] == 0 ? "xy" : "zw")) {
            static const char *fields[] = {"uv1", "uv2", "uv3"};
            field = fields[index];
        }
    }
    if (!field) {
        return false;
    }
    sb_appendf(output, "%s.%s", view->names->data, field);
    return true;
}

static bool append_coordinate_read(
    const FrameSource *view, StringBuilder *output, const char *mask, bool lower) {
    const size_t width = strlen(mask);
    bool low = true;
    bool high = true;
    for (size_t lane = 0; lane < width; ++lane) {
        low &= mask[lane] == 'x' || mask[lane] == 'y';
        high &= mask[lane] == 'z' || mask[lane] == 'w';
    }
    if (low && !lower) {
        return false;
    }
    if (low || high) {
        sb_appendf(output, "asuint(%s.%s.", view->names->data, high ? "main" : "original");
        for (size_t lane = 0; lane < width; ++lane) {
            sb_append_char(output, high ? (mask[lane] == 'z' ? 'x' : 'y') : mask[lane]);
        }
        sb_append_char(output, ')');
        return true;
    }
    sb_appendf(output, "uint%zu(", width);
    for (size_t lane = 0; lane < width; ++lane) {
        if (lane) {
            sb_append(output, ", ");
        }
        const bool upper = mask[lane] == 'z' || mask[lane] == 'w';
        if (!upper && !lower) {
            sb_appendf(output, "r%d.%c", view->plan->coordinate, mask[lane]);
            continue;
        }
        sb_appendf(output,
            "asuint(%s.%s.%c)",
            view->names->data,
            upper ? "main" : "original",
            upper ? (mask[lane] == 'z' ? 'x' : 'y') : mask[lane]);
    }
    sb_append_char(output, ')');
    return true;
}

static size_t expression_end(const char *source, size_t first, size_t end) {
    unsigned parentheses = 0;
    unsigned brackets = 0;
    for (size_t position = first; position < end; ++position) {
        const size_t opaque = opaque_end(source, position, end);
        if (opaque == SIZE_MAX) {
            return SIZE_MAX;
        }
        if (opaque > position) {
            position = opaque - 1u;
        } else if (source[position] == '(') {
            ++parentheses;
        } else if (source[position] == '[') {
            ++brackets;
        } else if (source[position] == ')') {
            if (!parentheses) {
                return SIZE_MAX;
            }
            --parentheses;
        } else if (source[position] == ']') {
            if (!brackets) {
                return SIZE_MAX;
            }
            --brackets;
        } else if (source[position] == ';' && !parentheses && !brackets) {
            return position;
        } else if (source[position] == '{' || source[position] == '}') {
            return SIZE_MAX;
        }
    }
    return SIZE_MAX;
}

static bool append_mapped(const FrameSource *view,
    StringBuilder *output,
    size_t first,
    size_t end,
    bool upper,
    bool lower,
    bool assignments) {
    const char *source = view->source;
    for (size_t position = first; position < end;) {
        const size_t opaque = opaque_end(source, position, end);
        if (opaque == SIZE_MAX) {
            return false;
        }
        if (opaque > position) {
            sb_append_len(output, source + position, opaque - position);
            position = opaque;
            continue;
        }
        if (!identifier_start((unsigned char)source[position])) {
            sb_append_char(output, source[position++]);
            continue;
        }
        const size_t token_end = identifier_end(source, position, end);
        char mask[5];
        size_t after = token_end;
        if (!swizzle_at(source, token_end, end, mask, &after)) {
            sb_append_len(output, source + position, token_end - position);
            position = token_end;
            continue;
        }
        const int input = register_token(source, position, token_end, 'v');
        const int temp = register_token(source, position, token_end, 'r');
        if (position > first && source[position - 1u] == '.') {
            sb_append_len(output, source + position, after - position);
            position = after;
            continue;
        }
        if (input >= 0 && append_input_alias(view, output, input, mask)) {
            position = after;
            continue;
        }
        if (upper && temp == view->plan->coordinate) {
            const size_t equal = horizontal_end(source, after, end);
            if (equal < end && source[equal] == '=' &&
                (equal + 1u == end || source[equal + 1u] != '=')) {
                if (!assignments || strcmp(mask, "zw")) {
                    return false;
                }
                const size_t semicolon = expression_end(source, equal + 1u, end);
                if (semicolon == SIZE_MAX) {
                    return false;
                }
                sb_appendf(output, "%s.main = asfloat(", view->names->data);
                if (!append_mapped(view, output, equal + 1u, semicolon, upper, lower, false)) {
                    return false;
                }
                sb_append(output, ");");
                position = semicolon + 1u;
                continue;
            }
            if (!mask[0]) {
                memcpy(mask, "xyzw", 5);
            }
            if (append_coordinate_read(view, output, mask, lower)) {
                position = after;
                continue;
            }
        }
        sb_append_len(output, source + position, after - position);
        position = after;
    }
    return sb_ok(output);
}

static void append_locals(const HLSLEmitterContext *ctx, StringBuilder *output) {
    for (int ordinal = 0; ordinal < ctx->program->temp_count; ++ordinal) {
        const int reg = hlsl_declaration_order_register(ctx, ordinal);
        sb_appendf(output, "        uint4 r%d = (uint4)0;\n", reg);
    }
}

static void append_parameters(const HLSLEmitterContext *ctx,
    const FrameSource *view,
    StringBuilder *output,
    bool declaration) {
    for (int ordinal = 0; ordinal < ctx->program->temp_count; ++ordinal) {
        const int reg = hlsl_declaration_order_register(ctx, ordinal);
        if (reg != view->plan->coordinate && reg != view->plan->color_register) {
            sb_appendf(output, ", %sr%d", declaration ? "inout uint4 " : "", reg);
        }
    }
    for (int reg = 0; reg < HLSL_SM5_IO_REGISTER_COUNT; ++reg) {
        if (view->inputs[reg]) {
            const char *type = view->inputs[reg] == 1u   ? "float4 "
                               : view->inputs[reg] == 2u ? "uint4 "
                                                         : "int4 ";
            sb_appendf(output, ", %sv%d", declaration ? type : "", reg);
        }
    }
}

static void color_swizzle(const HLSLUVFramePlan *plan, char raw[5], char inverse[5]) {
    for (int lane = 0; lane < 4; ++lane) {
        raw[lane] = "xyzw"[plan->color_order[lane]];
        inverse[plan->color_order[lane]] = "xyzw"[lane];
    }
    raw[4] = '\0';
    inverse[4] = '\0';
}

static bool append_helpers(
    const HLSLEmitterContext *ctx, const FrameSource *view, StringBuilder *output) {
    const HLSLUVFramePlan *plan = view->plan;
    const FrameNames *names = view->names;
    sb_appendf(output,
        "struct %s {\n    float4 color;\n    float3 light;\n    float3 indirect;\n"
        "    float2 original;\n    float2 uv1;\n    float2 uv2;\n    float2 uv3;\n"
        "    float2 main;\n};\n\n",
        names->state);
    for (int sampled = 1; sampled >= 0; --sampled) {
        const int first = plan->branch + (sampled ? 1 : 45);
        const int body = first + 1;
        const int end = plan->branch + (sampled ? 41 : 51);
        sb_appendf(output,
            "void %s(inout float2 %s, inout float2 %s, uint%d %s) {\n",
            sampled ? names->walk : names->offset,
            names->main_uv,
            names->original_uv,
            sampled ? 3 : 2,
            sampled ? names->direction : names->shift);
        sb_append_len(output,
            view->source + plan->offsets[first],
            plan->offsets[body] - plan->offsets[first]);
        append_locals(ctx, output);
        sb_appendf(output,
            "        r%d = uint4(asuint(%s), asuint(%s));\n"
            "        float4 v%d = float4(%s, 0.0f, 0.0f);\n",
            plan->coordinate,
            names->original_uv,
            names->main_uv,
            plan->original_input,
            names->original_uv);
        if (sampled) {
            sb_appendf(output, "        r%d.xyz = %s;\n", plan->direction, names->direction);
        } else {
            sb_appendf(output, "        r%d.xy = %s.yx;\n", plan->offset, names->shift);
        }
        sb_append_len(
            output, view->source + plan->offsets[body], plan->offsets[end] - plan->offsets[body]);
        sb_appendf(output,
            "\n        %s = asfloat(r%d.xy);\n"
            "        %s = asfloat(r%d.zw);\n    }\n}\n\n",
            names->original_uv,
            plan->coordinate,
            names->main_uv,
            plan->coordinate);
    }
    char raw[5];
    char inverse[5];
    color_swizzle(plan, raw, inverse);
    sb_appendf(output, "void %s(inout %s %s", names->layer, names->state, names->data);
    append_parameters(ctx, view, output, true);
    sb_appendf(output,
        ") {\n    uint4 r%d = asuint(%s.color.%s);\n"
        "    float u_xlat_temp_x = 0.0f;\n    float u_xlat_temp_y = 0.0f;\n"
        "    float u_xlat_temp_z = 0.0f;\n    float u_xlat_temp_w = 0.0f;\n",
        plan->color_register,
        names->data,
        raw);
    if (!append_mapped(view,
            output,
            plan->offsets[plan->layer],
            plan->offsets[plan->layer_end + 1],
            true,
            true,
            true)) {
        return false;
    }
    sb_appendf(output,
        "    %s.color = asfloat(r%d.%s);\n}\n\n",
        names->data,
        plan->color_register,
        inverse);
    return sb_ok(output);
}

static bool append_initialization(const FrameSource *view, StringBuilder *output) {
    const HLSLUVFramePlan *plan = view->plan;
    const FrameNames *names = view->names;
    sb_appendf(output,
        "    %s %s = (%s)0;\n    %s.light = v%d.xyz;\n"
        "    %s.indirect = v%d.xyz;\n    %s.original = v%d.xy;\n",
        names->state,
        names->data,
        names->state,
        names->data,
        plan->color_input,
        names->data,
        plan->deferred_input,
        names->data,
        plan->original_input);
    for (int index = 0; index < 3; ++index) {
        sb_appendf(output,
            "    %s.uv%d = v%d.%s;\n",
            names->data,
            index + 1,
            plan->uv_input[index],
            plan->uv_component[index] == 0 ? "xy" : "zw");
    }
    return sb_ok(output);
}

static bool append_entry(
    const HLSLEmitterContext *ctx, const FrameSource *view, StringBuilder *output) {
    const HLSLUVFramePlan *plan = view->plan;
    const FrameNames *names = view->names;
    sb_append_len(output, view->source + plan->entry, plan->offsets[0] - plan->entry);
    if (!append_initialization(view, output) ||
        !append_mapped(view,
            output,
            plan->offsets[0],
            plan->offsets[plan->main_definition],
            false,
            false,
            true) ||
        !append_mapped(view,
            output,
            plan->offsets[plan->main_definition],
            plan->offsets[plan->branch],
            true,
            false,
            true)) {
        return false;
    }
    sb_append_len(output,
        view->source + plan->offsets[plan->branch],
        plan->offsets[plan->branch + 1] - plan->offsets[plan->branch]);
    sb_appendf(output,
        "        %s(%s.main, %s.original, r%d.xyz);\n"
        "    } else {\n        %s(%s.main, %s.original, r%d.yx);\n    }\n",
        names->walk,
        names->data,
        names->data,
        plan->direction,
        names->offset,
        names->data,
        names->data,
        plan->offset);
    if (!append_mapped(view,
            output,
            plan->offsets[plan->sample],
            plan->offsets[plan->layer],
            true,
            true,
            true)) {
        return false;
    }
    char raw[5];
    char inverse[5];
    color_swizzle(plan, raw, inverse);
    sb_appendf(output,
        "    %s.color = asfloat(r%d.%s);\n    %s(%s",
        names->data,
        plan->color_register,
        inverse,
        names->layer,
        names->data);
    append_parameters(ctx, view, output, false);
    sb_appendf(
        output, ");\n    r%d = asuint(%s.color.%s);\n", plan->color_register, names->data, raw);
    return append_mapped(
        view, output, plan->offsets[plan->layer_end + 1], view->length, true, true, true);
}

bool hlsl_uv_frame_rewrite(HLSLEmitterContext *ctx) {
    if (!ctx || !ctx->uv_frame) {
        return true;
    }
    const HLSLUVFramePlan *plan = ctx->uv_frame;
    if (!sb_ok(ctx->sb) || plan->entry == SIZE_MAX || plan->entry > plan->offsets[0]) {
        return false;
    }
    size_t previous = plan->entry;
    for (int index = 0; index <= ctx->program->instruction_count; ++index) {
        if (plan->offsets[index] < previous || plan->offsets[index] > ctx->sb->len) {
            return false;
        }
        previous = plan->offsets[index];
    }
    FrameNames names;
    FrameSource view = {
        .source = ctx->sb->buf, .length = ctx->sb->len, .plan = plan, .names = &names};
    if (!choose_names(view.source, view.length, &names) ||
        !input_declarations(&view, plan->entry, plan->offsets[0])) {
        return true;
    }
    StringBuilder candidate;
    sb_init(&candidate);
    sb_append_len(&candidate, view.source, plan->entry);
    const bool represented =
        append_helpers(ctx, &view, &candidate) && append_entry(ctx, &view, &candidate);
    if (!represented || !sb_ok(&candidate)) {
        const bool allocated = sb_ok(&candidate);
        sb_free(&candidate);
        return allocated;
    }
    StringBuilder previous_source = *ctx->sb;
    *ctx->sb = candidate;
    sb_free(&previous_source);
    hlsl_source_quality_emission(ctx,
        HLSL_SOURCE_ARTIFACT_LANE_TRANSPORT | HLSL_SOURCE_ARTIFACT_INSTRUCTION_ASSIGNMENT,
        false,
        plan->branch);
    return sb_ok(ctx->sb);
}
