// SPDX-License-Identifier: GPL-3.0-only

#include "common/file_io.h"
#include "common/sha256.h"
#include "compiler/unity_compiler_client.h"
#include "compiler/unity_reflection_certificate.h"
#include "dxbc/dxbc_compare.h"
#include "dxbc/dxbc_stage_contract.h"
#include "translation/hlsl_emitter.h"
#include "translation/hlsl_emitter_internal.h"
#include "translation/hlsl_source_quality.h"
#include "translation/hlsl_source_quality_internal.h"
#include "translation/hlsl_stage_coverage_internal.h"
#include "translation/hlsl_source_identifier.h"
#include "translation/usil_validation.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PROBE_SOURCE_LIMIT = 1024 * 1024, PROBE_DIRECTORY_LIMIT = 4096,
       PROBE_COMPILE_SLOTS = 7, PROBE_DOMAIN_INSTRUCTION_LIMIT = 64,
       PROBE_DOMAIN_DECLARATION_LIMIT = 32, PROBE_DOMAIN_SIGNATURE_LIMIT = 16,
       PROBE_DOMAIN_OPERAND_LIMIT = 128, PROBE_DOMAIN_OPERAND_DEPTH_LIMIT = 4,
       PROBE_LINKED_STAGE_COUNT = 2, PROBE_LINKED_COMPILE_SLOTS = 12,
       PROBE_LINKED_FACTOR_LIMIT = 6, PROBE_LINKED_CONTROL_POINT_LIMIT = 32,
       PROBE_NATIVE_CB_RECORD_LIMIT = 32, PROBE_NATIVE_CB_FIELD_LIMIT = 4,
       PROBE_NATIVE_CB_NAME_LIMIT = 96, PROBE_NATIVE_CB_RECORD_BYTES = 512 };

typedef struct {
    size_t begin, end;
    uint32_t original_bits;
    bool valid;
} OwnedLiteralMutation;

typedef struct {
    int instruction, operand;
    uint8_t component_mask;
    uint32_t raw_instruction, original_bits;
    USILOpcode opcode;
    uint8_t demanded_lanes, destination_lanes;
    unsigned shader_model_major;
    bool valid;
} ProbeDecodedLiteral;

typedef struct {
    HLSLPositionOutputPlan plan;
    unsigned observations, assembly_observations;
    bool child_observed[HLSL_DOMAIN_OUTPUT_PIECE_COUNT];
    bool mad;
    unsigned mad_binary_observations, mad_operand_observations;
    uint64_t mad_leaf_ids[3];
    bool mad_leaf_projection[3], mad_leaf_observed[3];
} ProbePositionOutput;

/* Observation IDs are projected from current decoded input membership and
 * actual native field offsets. Operand selectors remain decoded/plan facts;
 * the public callback does not expose their indices or child pointers. */
static bool position_mad_leaf_facts(const USILProgram *program,
    const SerializedProgramParameters *parameters, ProbePositionOutput *position) {
    if (!position || !position->plan.assembly.present) return false;
    const HLSLDomainOutputPiece *piece = &position->plan.assembly.pieces[0];
    if (piece->opcode != USIL_OP_MAD) return piece->opcode == USIL_OP_MOV;
    if (!program || !program->instructions || piece->instruction_index < 0 ||
        piece->instruction_index >= program->instruction_count ||
        !parameters || parameters->is_binary || parameters->cb_count != 1 ||
        !parameters->constant_buffers || parameters->res_count != 1 || !parameters->resources ||
        program->cbuffer_count != 1 || !program->cbuffers ||
        program->cbuffers[0].size < 1 || program->cbuffers[0].size > 4096)
        return false;
    const USILInstruction *instruction = &program->instructions[piece->instruction_index];
    if (instruction->opcode != USIL_OP_MAD || instruction->operand_count != 4 ||
        instruction->source_instruction_index != piece->source_instruction_index || piece->mask != 3)
        return false;
    HLSLNaturalInputProjection input;
    if (!hlsl_natural_input_projection(program, &instruction->operands[1], piece->mask, &input) ||
        input.result_components != 2 || input.selected_components[0] || input.selected_components[1] != 1)
        return false;
    const SerializedConstantBuffer *buffer = &parameters->constant_buffers[0];
    const SerializedResourceParam *binding = &parameters->resources[0];
    if (binding->bind_type != SERIALIZED_RESOURCE_CONSTANT_BUFFER || !buffer->variables ||
        buffer->var_count < 1 || buffer->var_count > PROBE_NATIVE_CB_FIELD_LIMIT) return false;
    position->mad_leaf_ids[0] = input.logical_value_id;
    position->mad_leaf_projection[0] = input.natural_components != 2;
    for (int operand = 2; operand < 4; ++operand) {
        const DXBCOperand *source = &instruction->operands[operand];
        USILOperandUseInfo use;
        if (source->type != OPERAND_TYPE_CONSTANT_BUFFER || source->register_index < 0 ||
            (uint32_t)source->register_index != binding->bind_index || source->rel_offset0 < 0 ||
            source->rel_offset0 >= program->cbuffers[0].size ||
            !usil_instruction_operand_use(program, instruction, operand, &use) ||
            use.use != USIL_OPERAND_USE_SOURCE || use.source_lane_mask != piece->mask) return false;
        const uint32_t offset = (uint32_t)source->rel_offset0 * 16u;
        const SerializedVariable *field = NULL;
        for (int index = 0; index < buffer->var_count; ++index) {
            const SerializedVariable *candidate = &buffer->variables[index];
            if (candidate->layout[0] != offset) continue;
            if (field) return false;
            field = candidate;
        }
        if (!field || field->layout[1] || field->layout[2] || field->layout[3] != 4 ||
            field->layout[4] || field->layout[5] || offset + 16u > buffer->size) return false;
        /* This is the established material-operand logical identity: binding
         * plus exact byte offset, independent of the copied field spelling. */
        position->mad_leaf_ids[operand - 1] = ((uint64_t)(binding->bind_index + 1u) << 32) | offset;
        position->mad_leaf_projection[operand - 1] = true;
    }
    if (position->mad_leaf_ids[1] != position->mad_leaf_ids[2] ||
        position->mad_leaf_ids[0] == position->mad_leaf_ids[1]) return false;
    position->mad = true;
    return true;
}

/* The plan comes from the actual decoded target. This observer records only
 * typed source facts; it neither recognizes printed field names nor supplies
 * replacement source or instruction owners. */
static bool position_output_observer(void *context,
                                    const HLSLSourceQualityObservation *observation) {
    ProbePositionOutput *position = context;
    if (!position || !observation ||
        position->observations >= (unsigned)PROBE_DOMAIN_OPERAND_LIMIT) return false;
    ++position->observations;
    if (observation->kind != HLSL_SOURCE_OBSERVATION_EXPRESSION) return true;
    const HLSLSourceQualityFacts *facts = &observation->facts;
    if (facts->logical_value_id == HLSL_POSITION_OUTPUT_LOGICAL_ID) {
        if (observation->ast_kind != AST_EXPR_CALL || !facts->known ||
            facts->value_kind != HLSL_SOURCE_VALUE_LOGICAL || facts->components != 4u ||
            facts->instruction_index != -1 || facts->source_instruction_index != UINT32_MAX ||
            facts->lanes || facts->artifacts) return false;
        ++position->assembly_observations;
    }
    const HLSLDomainOutputPiece *mad = &position->plan.assembly.pieces[0];
    if (position->mad && facts->instruction_index == mad->instruction_index &&
        facts->source_instruction_index == mad->source_instruction_index && facts->lanes == mad->mask) {
        if (!facts->known || facts->value_kind != HLSL_SOURCE_VALUE_LOGICAL ||
            facts->components != 2 || facts->artifacts || facts->real_bitcast) return false;
        if (observation->ast_kind == AST_EXPR_BINARY) {
            if (!facts->logical_operation || facts->logical_value_id != (uint64_t)mad->instruction_index ||
                ++position->mad_binary_observations > 2u) return false;
        } else if (observation->ast_kind == AST_EXPR_EMITTER_OPERAND) {
            unsigned leaf = 0;
            while (leaf < 3u && (position->mad_leaf_observed[leaf] ||
                facts->logical_value_id != position->mad_leaf_ids[leaf] ||
                facts->semantic_projection != position->mad_leaf_projection[leaf])) ++leaf;
            if (leaf == 3u || facts->logical_operation || ++position->mad_operand_observations > 3u)
                return false;
            position->mad_leaf_observed[leaf] = true;
        } else return false;
    }
    for (unsigned piece = 0; piece < (unsigned)HLSL_DOMAIN_OUTPUT_PIECE_COUNT; ++piece) {
        const HLSLDomainOutputPiece *owner = &position->plan.assembly.pieces[piece];
        if (facts->instruction_index == owner->instruction_index &&
            facts->source_instruction_index == owner->source_instruction_index &&
            facts->lanes == owner->mask && facts->known &&
            facts->value_kind == HLSL_SOURCE_VALUE_LOGICAL && facts->components == 2u &&
            !facts->artifacts) position->child_observed[piece] = true;
    }
    return true;
}

static bool position_output_map_owned(const ProbePositionOutput *position,
    const HLSLExpressionSourceMap *map, size_t source_length) {
    if (!position || !position->plan.assembly.present || !map || !map->complete ||
        position->assembly_observations != 1u || !position->child_observed[0] ||
        !position->child_observed[1]) return false;
    if (position->mad && (position->mad_binary_observations != 2u ||
        position->mad_operand_observations != 3u || !position->mad_leaf_observed[0] ||
        !position->mad_leaf_observed[1] || !position->mad_leaf_observed[2])) return false;
    const HLSLExpressionOrigin *children[HLSL_DOMAIN_OUTPUT_PIECE_COUNT] = {0};
    for (unsigned piece = 0; piece < (unsigned)HLSL_DOMAIN_OUTPUT_PIECE_COUNT; ++piece) {
        const HLSLDomainOutputPiece *owner = &position->plan.assembly.pieces[piece];
        if (owner->instruction_index < 0 || (size_t)owner->instruction_index >= map->count)
            return false;
        const HLSLExpressionOrigin *origin = &map->origins[owner->instruction_index];
        if (origin->kind != HLSL_EXPRESSION_ORIGIN_EXPRESSION ||
            origin->instruction_index != owner->instruction_index ||
            origin->source_instruction_index != owner->source_instruction_index ||
            origin->destination_lanes != owner->mask ||
            origin->source_begin >= origin->source_end || origin->source_end > source_length ||
            !hlsl_expression_origin_ranges_valid(origin, source_length)) return false;
        children[piece] = origin;
    }
    return children[0]->source_end <= children[1]->source_begin ||
        children[1]->source_end <= children[0]->source_begin;
}

/* A small by-value link summary of actual admitted targets. No source spelling
 * or compiler reflection is used to manufacture an interface. This fixture
 * route requires inline names and retains role-specific RW masks. */
typedef struct {
    DXBCProgramType stage;
    DXBCTessellatorDomain domain;
    uint32_t input_control_points, output_control_points;
    uint8_t coordinate_count, outer_count, inner_count;
    bool inner_first;
    DXBCSignatureElement input, output, patch_constants[PROBE_LINKED_FACTOR_LIMIT];
    bool valid;
} ProbeLinkedInterface;

static bool linked_inline_signature(const DXBCSignatureElement *signature) {
    return signature && !signature->semantic_name_extended &&
        memchr(signature->semantic_name, 0, sizeof(signature->semantic_name));
}

static bool linked_interface_freeze(const USILProgram *program,
                                    ProbeLinkedInterface *interface) {
    HLSLDomainShape shape;
    bool inner_first;
    if (!program || !interface || interface->valid ||
        (program->program_type != DXBC_PROGRAM_TYPE_HULL &&
         program->program_type != DXBC_PROGRAM_TYPE_DOMAIN) ||
        !program->has_stage_contract || !program->has_parsed_signature_authority ||
        !program->tessellation.valid ||
        !hlsl_domain_shape(program->tessellation.domain, &shape) ||
        (unsigned)shape.outer_count + (unsigned)shape.inner_count > (unsigned)PROBE_LINKED_FACTOR_LIMIT ||
        !program->tessellation.input_control_point_count ||
        program->tessellation.input_control_point_count > (unsigned)PROBE_LINKED_CONTROL_POINT_LIMIT ||
        program->tessellation.output_control_point_count !=
            (program->program_type == DXBC_PROGRAM_TYPE_HULL
                ? program->tessellation.input_control_point_count : 0u) ||
        program->input_count != 1 || program->output_count != 1 ||
        program->input_alloc < 1 || program->output_alloc < 1 ||
        program->patch_constant_count != (int)shape.outer_count + (int)shape.inner_count ||
        program->patch_constant_alloc < program->patch_constant_count ||
        !program->inputs || !program->outputs || !program->patch_constants ||
        !usil_signature_authority_is_valid(program) ||
        !hlsl_domain_factor_order(program, &inner_first) ||
        !linked_inline_signature(program->inputs) ||
        !linked_inline_signature(program->outputs)) return false;
    ProbeLinkedInterface captured = {
        .stage = program->program_type, .domain = program->tessellation.domain,
        .input_control_points = program->tessellation.input_control_point_count,
        .output_control_points = program->tessellation.output_control_point_count,
        .coordinate_count = shape.coordinate_count,
        .outer_count = shape.outer_count, .inner_count = shape.inner_count,
        .inner_first = inner_first,
        .input = program->inputs[0], .output = program->outputs[0]};
    const unsigned factor_count = (unsigned)shape.outer_count + (unsigned)shape.inner_count;
    unsigned seen = 0;
    for (unsigned index = 0; index < factor_count; ++index) {
        const DXBCSignatureElement *signature = &program->patch_constants[index];
        if (!linked_inline_signature(signature) || signature->register_id >= factor_count ||
            (seen & (1u << signature->register_id))) return false;
        seen |= 1u << signature->register_id;
        captured.patch_constants[signature->register_id] = *signature;
    }
    if (seen != (1u << factor_count) - 1u) return false;
    captured.valid = true;
    *interface = captured;
    return true;
}

static bool linked_signature_equal(const DXBCSignatureElement *left,
                                   const DXBCSignatureElement *right,
                                   uint8_t left_rw, uint8_t right_rw) {
    return linked_inline_signature(left) && linked_inline_signature(right) &&
        !strcmp(left->semantic_name, right->semantic_name) &&
        left->semantic_index == right->semantic_index &&
        left->system_value == right->system_value &&
        left->component_type == right->component_type &&
        left->register_id == right->register_id && left->mask == right->mask &&
        left->rw_mask == left_rw && right->rw_mask == right_rw &&
        left->stream_index == right->stream_index &&
        left->min_precision == right->min_precision &&
        left->interpolation_mode == right->interpolation_mode;
}

static bool linked_interfaces_match(const ProbeLinkedInterface *hull,
                                    const ProbeLinkedInterface *domain) {
    HLSLDomainShape shape;
    if (!hull || !domain || !hull->valid || !domain->valid ||
        hull->stage != DXBC_PROGRAM_TYPE_HULL || domain->stage != DXBC_PROGRAM_TYPE_DOMAIN ||
        !hlsl_domain_shape(hull->domain, &shape) || hull->domain != domain->domain ||
        hull->coordinate_count != shape.coordinate_count || domain->coordinate_count != shape.coordinate_count ||
        hull->outer_count != shape.outer_count || domain->outer_count != shape.outer_count ||
        hull->inner_count != shape.inner_count || domain->inner_count != shape.inner_count ||
        hull->inner_first != domain->inner_first || (!shape.inner_count && hull->inner_first) ||
        !hull->input_control_points || hull->input_control_points > (unsigned)PROBE_LINKED_CONTROL_POINT_LIMIT ||
        hull->output_control_points != hull->input_control_points ||
        domain->input_control_points != hull->output_control_points || domain->output_control_points ||
        hull->input.mask != 7 || hull->input.component_type != 3 || hull->input.system_value ||
        hull->input.register_id || hull->input.semantic_index ||
        strcmp(hull->input.semantic_name, "POINTVALUE") ||
        !linked_signature_equal(&hull->input, &hull->output, 7, 8) ||
        !linked_signature_equal(&hull->output, &domain->input, 8, 7) ||
        domain->output.mask != 15 || domain->output.component_type != 3 ||
        domain->output.system_value != 1 || domain->output.register_id ||
        domain->output.semantic_index || domain->output.rw_mask) return false;
    const unsigned factor_count = (unsigned)shape.outer_count + (unsigned)shape.inner_count;
    if (factor_count > (unsigned)PROBE_LINKED_FACTOR_LIMIT) return false;
    for (unsigned index = 0; index < factor_count; ++index) {
        const DXBCSignatureElement *factor = &hull->patch_constants[index];
        const bool inner = hull->inner_first ? index < shape.inner_count : index >= shape.outer_count;
        const unsigned first = inner ? (hull->inner_first ? 0u : (unsigned)shape.outer_count)
            : (hull->inner_first ? (unsigned)shape.inner_count : 0u);
        const unsigned semantic = index - first;
        const uint32_t system = inner ? shape.inner_system_values[semantic]
            : shape.outer_system_values[semantic];
        if (factor->component_type != 3 || factor->mask != 1 ||
            factor->system_value != system || factor->semantic_index != semantic ||
            !linked_signature_equal(factor, &domain->patch_constants[index], 14, 0)) return false;
    }
    return true;
}

/* Manual selected-native isolated stage comparison. Other stages are
 * authored compilation stubs. No Editor, import, linked or runtime certificate. */
static const char *const default_shader_name =
    "Fixture/HighLevel/HullFloat3Implicit";

/* Explicit API calibration, never a player metadata capture. The supplied
 * fixture layout is checked against native callbacks, rather than treating
 * those callbacks as serialized current/common declaration authority. */
static bool scalar_fixture_reflection(const UnityCompilerBinaryResponse *response) {
    if (!response || !response->reflection_records || !response->reflection_record_count)
        return false;
    const int32_t expected_values[][6] = {{16, 1}, {0, 0, 0, 1, 1, 0}, {0}};
    const UnityCompilerReflectionKind kinds[] = {
        UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER, UNITY_COMPILER_REFLECTION_CONSTANT,
        UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER_BINDING};
    const char *const names[] = {"FactorInputs", "_Factor", "FactorInputs"};
    const size_t counts[] = {2, 6, 1};
    unsigned seen = 0;
    for (size_t index = 0; index < response->reflection_record_count; ++index) {
        const UnityCompilerReflectionRecord *record = &response->reflection_records[index];
        if (record->kind == UNITY_COMPILER_REFLECTION_INPUT ||
            record->kind == UNITY_COMPILER_REFLECTION_STATS) continue;
        unsigned expected = 0;
        while (expected < 3 && record->kind != kinds[expected]) ++expected;
        if (expected == 3 || (seen & (1u << expected)) || !record->name ||
            strcmp(record->name, names[expected]) || record->value_count != counts[expected] ||
            memcmp(record->values, expected_values[expected], counts[expected] * sizeof(int32_t)))
            return false;
        seen |= 1u << expected;
    }
    return seen == 7;
}

/* A controlled native callback projection, not a player-blob capture or an
 * authored property/default-value lookup. Complete FLOAT4/FLOAT4x4 tuples and
 * the measured adjacent FLOAT1 pair use owned existing text-layout input. */
static bool native_parameter_string_bounded(const char *text, size_t limit) {
    if (!text) return false;
    size_t size = 0;
    while (size < limit && text[size]) ++size;
    return size > 0 && size < limit;
}

static bool native_reflection_record_canonical(const UnityCompilerReflectionRecord *record) {
    if (!record ||
        !native_parameter_string_bounded(record->record, (size_t)PROBE_NATIVE_CB_RECORD_BYTES) ||
        (record->name && !native_parameter_string_bounded(record->name,
            (size_t)PROBE_NATIVE_CB_NAME_LIMIT))) return false;
    UnityCompilerReflectionRecord canonical = {0};
    const bool equal = unity_compiler_reflection_record_parse(record->record, &canonical) &&
        record->kind == canonical.kind && record->value_count == canonical.value_count &&
        !memcmp(record->values, canonical.values, sizeof(record->values)) &&
        ((record->name && canonical.name && !strcmp(record->name, canonical.name)) ||
         (!record->name && !canonical.name));
    unity_compiler_reflection_record_free(&canonical);
    return equal;
}

/* Observe every canonical native tuple before bounded projection rejects an
 * unsupported shape. This grants no parameter authority. */
static bool inspect_native_cb_records(const UnityCompilerBinaryResponse *response,
    const char *role) {
    if (!response || !role ||
        response->reflection_record_count > (size_t)PROBE_NATIVE_CB_RECORD_LIMIT ||
        (response->reflection_record_count && !response->reflection_records)) return false;
    bool has_parameters = false;
    for (size_t index = 0; index < response->reflection_record_count; ++index) {
        const UnityCompilerReflectionKind kind = response->reflection_records[index].kind;
        has_parameters |= kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER ||
            kind == UNITY_COMPILER_REFLECTION_CONSTANT ||
            kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER_BINDING;
    }
    if (!has_parameters) return true; /* No-CB output remains unchanged. */
    for (size_t index = 0; index < response->reflection_record_count; ++index) {
        const UnityCompilerReflectionRecord *record = &response->reflection_records[index];
        if (!native_reflection_record_canonical(record)) return false;
        if (record->kind != UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER &&
            record->kind != UNITY_COMPILER_REFLECTION_CONSTANT &&
            record->kind != UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER_BINDING) continue;
        printf("native_cb_inspection_record role=%s index=%zu kind=%u name=%s count=%zu", role,
            index, (unsigned)record->kind, record->name, record->value_count);
        for (size_t value = 0; value < record->value_count; ++value)
            printf(" value%zu=%" PRId32, value, record->values[value]);
        putchar('\n');
    }
    printf("native_cb_inspection role=%s canonical_records=%zu "
           "parameter_projection=not-granted\n", role, response->reflection_record_count);
    return true;
}

static bool native_named_parameters(const UnityCompilerBinaryResponse *response,
    SerializedProgramParameters *parameters, const char *role) {
    if (!response || !parameters || parameters->cb_count || parameters->res_count ||
        parameters->constant_buffers || parameters->resources ||
        parameters->owned_strings.count || parameters->owned_strings.strings ||
        response->reflection_record_count > (size_t)PROBE_NATIVE_CB_RECORD_LIMIT ||
        (response->reflection_record_count && !response->reflection_records)) return false;
    bool has_parameters = false;
    for (size_t index = 0; index < response->reflection_record_count; ++index) {
        const UnityCompilerReflectionKind kind = response->reflection_records[index].kind;
        has_parameters |= kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER ||
            kind == UNITY_COMPILER_REFLECTION_CONSTANT ||
            kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER_BINDING;
    }
    if (!has_parameters) return true; /* Existing no-CB routes retain NULL. */
    SerializedVariable fields[PROBE_NATIVE_CB_FIELD_LIMIT] = {0};
    SerializedConstantBuffer buffer = {.role = SERIALIZED_CBUFFER_NAMED,
        .variables = fields};
    SerializedResourceParam binding = {.bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER,
        .array_size = 1};
    bool have_buffer = false, have_binding = false, constant_scope = false;
    bool scalar_pair = false;
    uint32_t next_offset = 0;
    int32_t variable_count = -1;
    for (size_t index = 0; index < response->reflection_record_count; ++index) {
        const UnityCompilerReflectionRecord *record = &response->reflection_records[index];
        if (!native_reflection_record_canonical(record)) return false;
        if (record->kind == UNITY_COMPILER_REFLECTION_STATS) continue;
        if (record->kind == UNITY_COMPILER_REFLECTION_INPUT) {
            constant_scope = false;
            continue;
        }
        if (!record->name) return false;
        if (role && (record->kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER ||
            record->kind == UNITY_COMPILER_REFLECTION_CONSTANT ||
            record->kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER_BINDING)) {
            printf("native_cb_record role=%s index=%zu kind=%u name=%s count=%zu", role,
                   index, (unsigned)record->kind, record->name, record->value_count);
            for (size_t value = 0; value < record->value_count; ++value)
                printf(" value%zu=%" PRId32, value, record->values[value]);
            putchar('\n');
        }
        if (record->kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER) {
            if (have_buffer || have_binding || record->value_count != 2u ||
                record->values[0] < 16 || record->values[0] > PROBE_NATIVE_CB_FIELD_LIMIT * 64 ||
                (record->values[0] & 15) || record->values[1] < 1 ||
                record->values[1] > PROBE_NATIVE_CB_FIELD_LIMIT ||
                record->values[0] < record->values[1] * 4 ||
                record->values[0] > record->values[1] * 64 ||
                (!hlsl_source_identifier_valid(record->name) && strcmp(record->name, "$Globals")))
                return false;
            buffer.name = record->name;
            buffer.size = (uint32_t)record->values[0];
            variable_count = record->values[1];
            have_buffer = true;
            constant_scope = true;
        } else if (record->kind == UNITY_COMPILER_REFLECTION_CONSTANT) {
            const bool matrix = record->values[2] == 1 && record->values[3] == 4;
            const bool scalar = !record->values[2] && record->values[3] == 1 &&
                record->values[4] == 1;
            const uint32_t extent = matrix ? 64u : scalar ? 4u : 16u;
            if (!have_buffer || !constant_scope || have_binding || record->value_count != 6u ||
                buffer.var_count >= variable_count ||
                record->values[0] < 0 || (uint32_t)record->values[0] != next_offset ||
                record->values[1] || (!matrix && (record->values[2] || record->values[3] != 1)) ||
                (!scalar && record->values[4] != 4) || record->values[5] ||
                next_offset > buffer.size || extent > buffer.size - next_offset ||
                !hlsl_source_identifier_valid(record->name) || !strcmp(record->name, buffer.name))
                return false;
            for (int field = 0; field < buffer.var_count; ++field)
                if (!strcmp(fields[field].name, record->name)) return false;
            fields[buffer.var_count] = (SerializedVariable){.name = record->name,
                .layout = {(uint32_t)record->values[0], 0, 0, scalar ? 1u : 4u, matrix ? 1u : 0u, 0}};
            scalar_pair |= scalar;
            next_offset += extent;
            ++buffer.var_count;
        } else if (record->kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER_BINDING) {
            if (!have_buffer || have_binding || buffer.var_count != variable_count ||
                record->value_count != 1u || record->values[0] < 0 ||
                record->values[0] >= HLSL_SM5_CBUFFER_REGISTER_COUNT ||
                strcmp(record->name, buffer.name)) return false;
            binding.name = record->name;
            binding.bind_index = (uint32_t)record->values[0];
            have_binding = true;
            constant_scope = false;
        } else return false;
    }
    if (!have_buffer || !have_binding || buffer.var_count != variable_count) return false;
    if (scalar_pair) {
        /* Only actual observed one-row scalar pairs, optionally preceded by
         * one complete FLOAT4 row. The remaining eight bytes are CB rounding. */
        const int first = buffer.var_count == 2 && buffer.size == 16u ? 0 :
            buffer.var_count == 3 && buffer.size == 32u ? 1 : -1;
        if (first < 0 || !hlsl_source_identifier_valid(buffer.name) ||
            next_offset != buffer.size - 8u ||
            (first && (fields[0].layout[0] || fields[0].layout[3] != 4u || fields[0].layout[4])))
            return false;
        for (int index = 0; index < 2; ++index) {
            const SerializedVariable *field = &fields[first + index];
            if (field->layout[0] != (uint32_t)first * 16u + (uint32_t)index * 4u ||
                field->layout[3] != 1u || field->layout[4]) return false;
        }
    } else if (next_offset != buffer.size) return false;
    const SerializedProgramParameters projected = {.constant_buffers = &buffer,
        .cb_count = 1, .resources = &binding, .res_count = 1};
    for (int field = 0; field < buffer.var_count; ++field) {
        const bool matrix = fields[field].layout[4] != 0;
        const uint32_t columns = fields[field].layout[3];
        DecodedVariableLayout layout;
        if (!parameter_layout_decode(&projected, &fields[field], &layout) ||
            layout.byte_offset != fields[field].layout[0] || layout.scalar_type || layout.array_size ||
            layout.is_matrix != matrix || layout.rows != (matrix ? 4u : 1u) || layout.columns != columns ||
            parameter_layout_byte_size(&layout) != (matrix ? 64u : columns * 4u)) return false;
    }
    if (!serialized_program_parameters_copy(parameters, &projected)) return false;
    if (role) {
        printf("native_cb_projection role=%s records=%zu fields=%d "
               "authority=actual-native-callbacks player_metadata=not-supplied "
               "authored_defaults=not-used\n", role, response->reflection_record_count, buffer.var_count);
    }
    return true;
}

/* OnConstantBuffer includes unused source declarations, but OnConstant lists
 * used fields only. Keep their counts distinct; certify the projected CB scope
 * with the shared verifier, whose COMPATIBLE result explicitly discards count.
 * Input callbacks are outside this projection and remain independently decoded. */
static bool native_global_parameters(const UnityCompilerBinaryResponse *response,
    SerializedProgramParameters *parameters, const SerializedProgramParameters *expected, const char *role) {
    if (!response || !parameters || response->reflection_record_count > PROBE_NATIVE_CB_RECORD_LIMIT ||
        (response->reflection_record_count && !response->reflection_records)) return false;
    UnityCompilerReflectionRecord records[5]; size_t count = 0;
    SerializedVariable fields[3] = {0};
    SerializedConstantBuffer buffer = {.role = SERIALIZED_CBUFFER_NAMED, .variables = fields};
    SerializedResourceParam binding = {.bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER, .array_size = 1, .extra = {1}};
    bool have_shell = false, have_binding = false;
    int declared_variables = -1;
    for (size_t index = 0; index < response->reflection_record_count; ++index) {
        const UnityCompilerReflectionRecord *record = &response->reflection_records[index];
        if (!native_reflection_record_canonical(record)) return false;
        if (record->kind == UNITY_COMPILER_REFLECTION_INPUT || record->kind == UNITY_COMPILER_REFLECTION_STATS) continue;
        if (count == 5 || !record->name) return false;
        records[count++] = *record;
        if (record->kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER) {
            if (have_shell || have_binding || record->value_count != 2 || record->values[0] < 16 ||
                record->values[0] > 65536 || (record->values[0] & 15) || record->values[1] < 1 ||
                record->values[1] > 4096 ||
                (!hlsl_source_identifier_valid(record->name) && strcmp(record->name, "$Globals"))) return false;
            buffer.name = record->name; buffer.size = (uint32_t)record->values[0];
            declared_variables = record->values[1]; have_shell = true;
        } else if (record->kind == UNITY_COMPILER_REFLECTION_CONSTANT) {
            if (!have_shell || have_binding || buffer.var_count == 3 || record->value_count != 6 ||
                record->values[0] < 0 || (record->values[0] & 3) || record->values[1] || record->values[2] ||
                record->values[3] != 1 || (record->values[4] != 1 && record->values[4] != 4) || record->values[5] ||
                (record->values[4] == 4 && (record->values[0] & 15)) ||
                !hlsl_source_identifier_valid(record->name) || (uint32_t)record->values[0] > buffer.size ||
                (uint32_t)record->values[4] * 4u > buffer.size - (uint32_t)record->values[0]) return false;
            fields[buffer.var_count++] = (SerializedVariable){.name = record->name,
                .layout = {(uint32_t)record->values[0], 0, 0, (uint32_t)record->values[4], 0, 0}};
        } else if (record->kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER_BINDING) {
            if (!have_shell || have_binding || !buffer.var_count || record->value_count != 1 ||
                record->values[0] != 0 || strcmp(record->name, buffer.name)) return false;
            binding.name = record->name; have_binding = true;
        } else return false;
    }
    if (!have_shell || !have_binding || count != (size_t)buffer.var_count + 2u) return false;
    const SerializedProgramParameters projected = {.constant_buffers = &buffer, .cb_count = 1,
        .resources = &binding, .res_count = 1};
    const PlayerSubProgramMetadata empty_player = {0};
    UnityReflectionCertificateReport report;
    const UnityReflectionCertificateStatus status = unity_reflection_certify_d3d11_bindings(
        &empty_player, expected ? expected : &projected, NULL, records, count, &report);
    printf("native_scalar_projection role=%s scope=CB-only status=%s declared_variables=%d used_fields=%d "
           "variable_count_authority=unavailable input_binding_certificate=not-run\n", role,
        unity_reflection_certificate_status_name(status), declared_variables, buffer.var_count);
    return status == UNITY_REFLECTION_CERTIFICATE_COMPATIBLE &&
        serialized_program_parameters_copy(parameters, &projected);
}

static bool native_sampled_parameters(const UnityCompilerBinaryResponse *response,
    SerializedProgramParameters *parameters,
    const char *role) {
    if (!response || !parameters || response->reflection_record_count > 32 ||
        (response->reflection_record_count && !response->reflection_records)) {
        return false;
    }
    SerializedResourceParam texture = {0};
    UnityCompilerReflectionRecord cb_records[5];
    size_t cb_count = 0;
    bool found = false;
    for (size_t index = 0; index < response->reflection_record_count; ++index) {
        const UnityCompilerReflectionRecord *record = &response->reflection_records[index];
        if (!native_reflection_record_canonical(record)) {
            return false;
        }
        if (record->kind == UNITY_COMPILER_REFLECTION_INPUT ||
            record->kind == UNITY_COMPILER_REFLECTION_STATS) {
            continue;
        }
        if (record->kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER ||
            record->kind == UNITY_COMPILER_REFLECTION_CONSTANT ||
            record->kind == UNITY_COMPILER_REFLECTION_CONSTANT_BUFFER_BINDING) {
            if (cb_count == sizeof(cb_records) / sizeof(*cb_records)) {
                return false;
            }
            cb_records[cb_count++] = *record;
            continue;
        }
        if (record->kind != UNITY_COMPILER_REFLECTION_TEXTURE_BINDING || found ||
            record->value_count != 4 || !hlsl_source_identifier_valid(record->name) ||
            record->values[0] < 0 || record->values[0] >= HLSL_SM5_RESOURCE_REGISTER_COUNT ||
            record->values[1] < 0 || record->values[1] >= HLSL_SM5_SAMPLER_REGISTER_COUNT ||
            record->values[2] ||
            (record->values[3] != 2 && record->values[3] != 4 && record->values[3] != 5)) {
            return false;
        }
        texture = (SerializedResourceParam){.name = record->name,
            .bind_type = SERIALIZED_RESOURCE_TEXTURE,
            .bind_index = (uint32_t)record->values[0],
            .sampler_index = (uint32_t)record->values[1],
            .dimension = (uint32_t)record->values[3],
            .extra = {(uint32_t)record->values[1], 0}};
        printf(
            "native_texture_record role=%s name=%s texture=%u sampler=%u dimension=%u multisampled=0\n",
            role,
            texture.name,
            texture.bind_index,
            texture.sampler_index,
            texture.dimension);
        found = true;
    }
    if (!found) {
        return false;
    }
    if (!cb_count) {
        const SerializedProgramParameters projected = {.resources = &texture, .res_count = 1};
        return serialized_program_parameters_copy(parameters, &projected);
    }
    /* Keep the existing CB-only certificate's COMPATIBLE scope, including its
     * unavailable dormant-variable count and excluded input-binding claims. */
    UnityCompilerBinaryResponse cb_view = *response;
    cb_view.reflection_records = cb_records;
    cb_view.reflection_record_count = cb_count;
    SerializedProgramParameters cb_parameters;
    serialized_program_parameters_init(&cb_parameters);
    bool copied = false;
    if (!native_global_parameters(&cb_view, &cb_parameters, NULL, role)) {
        goto cleanup;
    }
    SerializedResourceParam resources[2] = {cb_parameters.resources[0], texture};
    const SerializedProgramParameters projected = {.cb_count = cb_parameters.cb_count,
        .constant_buffers = cb_parameters.constant_buffers,
        .resources = resources,
        .res_count = 2};
    copied = serialized_program_parameters_copy(parameters, &projected);

cleanup:
    serialized_program_parameters_free(&cb_parameters);
    return copied;
}

static bool native_sampled_parameters_equal(const UnityCompilerBinaryResponse *response,
    const SerializedProgramParameters *original, const char *role) {
    SerializedProgramParameters current;
    serialized_program_parameters_init(&current);
    const bool equal = native_sampled_parameters(response, &current, role) &&
        serialized_program_parameters_equal(original, &current);
    serialized_program_parameters_free(&current);
    printf("native_texture_projection_equal role=%s original_tuples_equal=%d\n", role, equal);
    return equal;
}

static bool native_cb_parameters_equal(const UnityCompilerBinaryResponse *response,
    const SerializedProgramParameters *original, bool scalar_globals, const char *role) {
    SerializedProgramParameters current;
    serialized_program_parameters_init(&current);
    /* Raw callback field order is not runtime binding authority. The shared
     * certificate compares the candidate records directly against the original
     * named/typed fields; only its documented CB variable count is discarded. */
    const bool equal = scalar_globals
        ? native_global_parameters(response, &current, original, role)
        : native_named_parameters(response, &current, role) && serialized_program_parameters_equal(original, &current);
    serialized_program_parameters_free(&current);
    printf("native_cb_projection_equal role=%s original_tuples_equal=%d\n", role, equal);
    return equal;
}

static bool native_named_program_matches(const USILProgram *program,
    const SerializedProgramParameters *parameters, bool sparse_globals) {
    if (!parameters) return true;
    if (!program || parameters->cb_count != 1 || !parameters->constant_buffers ||
        parameters->res_count != 1 || !parameters->resources || program->cbuffer_count != 1 ||
        program->cbuffer_alloc < 1 || !program->cbuffers || program->cbuffers[0].dynamic_indexed ||
        program->cbuffers[0].reg_idx < 0 ||
        (uint32_t)program->cbuffers[0].reg_idx != parameters->resources[0].bind_index ||
        program->cbuffers[0].size < 1 || program->cbuffers[0].size > 4096 ||
        program->texture_count || program->sampler_count || program->uav_count) return false;
    const SerializedConstantBuffer *buffer = &parameters->constant_buffers[0];
    if (!sparse_globals) return (uint32_t)program->cbuffers[0].size == buffer->size / 16u;
    if (buffer->var_count < 1 || buffer->var_count > 3 || !buffer->variables ||
        buffer->size < (uint32_t)program->cbuffers[0].size * 16u) return false;
    uint32_t last = 0;
    for (int field = 0; field < buffer->var_count; ++field) {
        const uint32_t row = buffer->variables[field].layout[0] / 16u;
        if (row >= (uint32_t)program->cbuffers[0].size) return false;
        if (row > last) last = row;
    }
    return last == (uint32_t)program->cbuffers[0].size - 1u;
}

static void print_digest(const char *role, const uint8_t digest[32]) {
    char hex[COMMON_SHA256_HEX_SIZE];
    common_sha256_digest_to_hex(digest, hex);
    printf("%s=%s\n", role, hex);
}

static void print_hash(const char *role, const void *bytes, size_t size) {
    uint8_t digest[32];
    common_sha256(bytes, size, digest);
    print_digest(role, digest);
    printf("%s_bytes=%zu\n", role, size);
}

static void print_status_selected(const char *role,
                                  const UnityCompilerResponseStatus *status,
                                  bool summary_only) {
    enum { SUMMARY_DIAGNOSTIC_LIMIT = 8, SUMMARY_MESSAGE_LIMIT = 384 };
    printf("%s success=%d diagnostics=%zu actionable=%zu\n", role,
           status->compiler_success, status->diagnostic_count,
           unity_compiler_response_status_actionable_diagnostic_count(status));
    if (summary_only && unity_compiler_response_status_is_clean_success(status))
        return;
    const size_t count = summary_only && status->diagnostic_count > (size_t)SUMMARY_DIAGNOSTIC_LIMIT
        ? (size_t)SUMMARY_DIAGNOSTIC_LIMIT : status->diagnostic_count;
    for (size_t index = 0; index < count; ++index) {
        const UnityCompilerDiagnostic *diagnostic = &status->diagnostics[index];
        if (summary_only)
            fprintf(stderr, "%s diagnostic=%d,%d,%d message=%.*s\n", role,
                diagnostic->fields[0], diagnostic->fields[1], diagnostic->fields[2],
                SUMMARY_MESSAGE_LIMIT, diagnostic->message ? diagnostic->message : "");
        else fprintf(stderr, "%s diagnostic=%d,%d,%d message=%s\n", role,
                diagnostic->fields[0], diagnostic->fields[1],
                diagnostic->fields[2],
                diagnostic->message ? diagnostic->message : "");
    }
}

static bool source_directory(const char *path,
                             char output[PROBE_DIRECTORY_LIMIT]) {
    const char *slash = strrchr(path, '/');
    size_t length = slash ? (size_t)(slash - path) : 1;
    if (!length)
        length = 1;
    if (length >= PROBE_DIRECTORY_LIMIT)
        return false;
    memcpy(output, slash ? path : ".", length);
    output[length] = '\0';
    return true;
}

static bool retain_provenance(UnityCompilerChannel *channel, const char *source,
                              UnityCompilerToolchainProvenance *provenance) {
    if (!channel->cache_source_root)
        return false;
    const size_t size = strlen(channel->cache_source_root) + 1;
    char *root = malloc(size);
    if (!root)
        return false;
    memcpy(root, channel->cache_source_root, size);
    /* A lease refresh may replace the channel-owned root. */
    const bool captured = unity_compiler_get_request_provenance(
        channel, root, source, provenance);
    free(root);
    return captured;
}

static bool
verify_preprocess_identity(UnityCompilerChannel *channel,
                           const UnityCompilerShaderPreprocessRequest *request,
                           const UnityCompilerPreprocessResponse *response) {
    UnityCompilerToolchainProvenance provenance;
    uint8_t *transcript = NULL, digest[32];
    size_t size = 0;
    const bool matches =
        response->has_request_identity &&
        retain_provenance(channel, request->source, &provenance) &&
        unity_compiler_serialize_preprocess_request(
            channel, request, &transcript, &size, digest) &&
        !memcmp(digest, response->request_digest, sizeof(digest)) &&
        provenance.source_authority_revision ==
            channel->source_authority_revision;
    free(transcript);
    if (matches)
        print_digest("preprocess_request_sha256", response->request_digest);
    return matches;
}

static bool
verify_compile_identity(UnityCompilerChannel *channel,
                        const UnityCompilerSnippetCompileRequest *request,
                        const UnityCompilerBinaryResponse *response,
                        UnityCompilerToolchainProvenance *provenance) {
    uint8_t *transcript = NULL, digest[32];
    size_t size = 0;
    const bool matches =
        response->has_request_identity &&
        retain_provenance(channel, request->snippet_source, provenance) &&
        unity_compiler_serialize_compile_request(channel, request, &transcript,
                                                 &size, digest) &&
        !memcmp(digest, response->request_digest, sizeof(digest)) &&
        provenance->source_authority_revision ==
            channel->source_authority_revision;
    free(transcript);
    if (matches) {
        print_digest("compile_request_sha256", response->request_digest);
        print_digest("compile_controls_sha256", response->controls_digest);
        print_digest("compiler_fingerprint", provenance->compiler_fingerprint);
        print_digest("environment_fingerprint",
                     provenance->environment_fingerprint);
        printf("canonical_digest_matches=1 canonical_bytes=%zu "
               "source_revision=%" PRIu64 "\n",
               size, provenance->source_authority_revision);
    }
    return matches;
}

static bool compile_selected(UnityCompilerChannel *channel, const char *role,
                           const char *source, const char *directory, const char *shader_name,
                           uint32_t valid_apis, UnityCompilerProgramStage stage,
                           bool summary_only,
                           UnityCompilerPreprocessResponse *preprocess,
                           UnityCompilerSnippetCompileRequest *request,
                           UnityCompilerBinaryResponse *compiled,
                           UnityCompilerToolchainProvenance *provenance) {
    printf("request_role=%s\n", role);
    const UnityCompilerShaderPreprocessRequest preprocessing = {
        .source = source,
        .source_directory = directory,
        .shader_name = shader_name,
        .caching_preprocessor = true,
        .build_platform = 1,
        .valid_apis = valid_apis};
    if (!unity_compiler_preprocess_contract_response(channel, &preprocessing,
                                                     preprocess))
        return false;
    print_status_selected("preprocess", &preprocess->status, summary_only);
    if (!unity_compiler_response_status_is_clean_success(&preprocess->status) ||
        !verify_preprocess_identity(channel, &preprocessing, preprocess) ||
        preprocess->result.snippet_count != 1 || !preprocess->result.snippets ||
        !preprocess->result.snippets[0].has_contract)
        return false;
    const PreprocessedSnippet *snippet = &preprocess->result.snippets[0];
    if (!unity_compiler_snippet_contract_validate(&snippet->contract))
        return false;
    *request = (UnityCompilerSnippetCompileRequest){
        .snippet_source = snippet->source,
        .source_directory = directory,
        .source_basename = "HullFloat3Implicit",
        .pass_name = "",
        .caching_preprocessor = true,
        /* Explicit selected-native experiment policy, not inferred Editor
         * flags.
         */
        .build_platform = 1,
        .compiler_flags = UINT32_C(0x9000),
        .shader_type = stage,
        .platform = 4,
        .requirements = unity_compiler_variant_requirements(snippet, NULL, 0),
        .program_mask = (int32_t)snippet->contract.program_types_mask,
        .program_start = snippet->contract.start_line,
        .contract = &snippet->contract};
    printf("compile build=1 platform=4 stage=%d flags=%" PRIu64 " requirements=%" PRIu64
           " program_mask=%d start=%d caching=1 pKW=0 uKW=0 dKW=0\n",
        request->shader_type,
        request->compiler_flags,
        request->requirements,
        request->program_mask,
        request->program_start);
    printf("contract flags=%" PRIu64 " language=%d platforms=%d use_dxc=%d never_dxc=%d\n",
        snippet->contract.compilation_flags,
        snippet->contract.language,
        snippet->contract.platforms,
        snippet->contract.use_dxc_apis,
        snippet->contract.never_use_dxc_apis);
    if (!unity_compiler_compile_contract_response(channel, request, compiled))
        return false;
    print_status_selected("compile", &compiled->status, summary_only);
    return unity_compiler_response_status_is_clean_success(&compiled->status) &&
           verify_compile_identity(channel, request, compiled, provenance);
}

static bool compile_source(UnityCompilerChannel *channel, const char *role,
                           const char *source, const char *directory, const char *shader_name,
                           uint32_t valid_apis,
                           UnityCompilerPreprocessResponse *preprocess,
                           UnityCompilerSnippetCompileRequest *request,
                           UnityCompilerBinaryResponse *compiled,
                           UnityCompilerToolchainProvenance *provenance) {
    return compile_selected(channel, role, source, directory, shader_name,
                            valid_apis, UNITY_COMPILER_PROGRAM_HULL, false,
                            preprocess, request, compiled, provenance);
}

static bool print_domain_signature(const char *role,
                                   const DXBCSignatureElement *elements,
                                   int count) {
    const int retained = count < PROBE_DOMAIN_SIGNATURE_LIMIT
        ? count : PROBE_DOMAIN_SIGNATURE_LIMIT;
    for (int index = 0; index < retained; ++index) {
        const DXBCSignatureElement *element = &elements[index];
        const char *name = dxbc_signature_semantic_name(element);
        printf("domain_signature role=%s index=%d semantic=%.64s semantic_index=%u "
               "system=%u component_type=%u register=%u mask=%u rw_mask=%u "
               "stream=%u precision=%u name_bytes=%zu\n", role, index, name,
               element->semantic_index, element->system_value, element->component_type,
               element->register_id, (unsigned)element->mask,
               (unsigned)element->rw_mask, element->stream_index,
               element->min_precision, element->semantic_name_length);
    }
    return retained == count;
}

static bool print_domain_operand(const DXBCOperand *operand, int instruction,
                                 int operand_index, unsigned path, unsigned depth,
                                 size_t *remaining) {
    if (!operand || !remaining || !*remaining || depth > PROBE_DOMAIN_OPERAND_DEPTH_LIMIT)
        return false;
    --*remaining;
    printf("domain_operand instruction=%d operand=%d path=%u depth=%u type=%u "
           "register=%d dimensions=%d mode=%u mask=%u components=%u,%u,%u,%u "
           "neg=%d abs=%d precision=%u extended_tokens=%zu\n",
           instruction, operand_index, path, depth, (unsigned)operand->type,
           operand->register_index, operand->register_index_dim,
           (unsigned)operand->swizzle_mode,
           (unsigned)usil_operand_destination_lane_mask(operand),
           (unsigned)operand->swizzle[0], (unsigned)operand->swizzle[1],
           (unsigned)operand->swizzle[2], (unsigned)operand->swizzle[3],
           operand->has_neg, operand->has_abs, (unsigned)operand->min_precision,
           operand->extended_token_count);
    if ((operand->extended_token_count != 0) != (operand->extended_tokens != NULL)) {
        printf("domain_operand_extensions instruction=%d operand=%d path=%u depth=%u "
               "state=count-pointer-mismatch count=%zu present=%d\n", instruction,
               operand_index, path, depth, operand->extended_token_count,
               operand->extended_tokens != NULL);
        return false;
    }
    if (operand->extended_token_count > *remaining) {
        printf("domain_operand_extensions instruction=%d operand=%d path=%u depth=%u "
               "state=owner-budget-exceeded count=%zu remaining=%zu\n", instruction,
               operand_index, path, depth, operand->extended_token_count, *remaining);
        return false;
    }
    for (size_t index = 0; index < operand->extended_token_count; ++index) {
        --*remaining;
        printf("domain_operand_extension instruction=%d operand=%d path=%u depth=%u "
               "index=%zu bits=0x%08" PRIx32 "\n", instruction, operand_index,
               path, depth, index, operand->extended_tokens[index]);
    }
    for (int dimension = 0; dimension < operand->register_index_dim && dimension < 3;
         ++dimension)
        printf("domain_operand_index instruction=%d operand=%d path=%u dimension=%d "
               "representation=%u immediate=%d value=%" PRIu64 " exceeds_int=%d\n",
               instruction, operand_index, path, dimension,
               (unsigned)operand->index_representations[dimension],
               operand->index_has_immediate[dimension], operand->index_values[dimension],
               operand->index_value_exceeds_int[dimension]);
    for (int word = 0; word < operand->immediate_word_count && word < 8; ++word)
        printf("domain_operand_literal instruction=%d operand=%d path=%u word=%d "
               "bits=0x%08" PRIx32 "\n", instruction, operand_index, path, word,
               operand->immediate_words[word]);
    const DXBCOperand *relative[] = {operand->rel_op0, operand->rel_op1,
                                    operand->rel_op2};
    bool complete = true;
    for (unsigned dimension = 0; dimension < 3; ++dimension)
        if (relative[dimension] &&
            !print_domain_operand(relative[dimension], instruction, operand_index,
                                  path * 4 + dimension + 1, depth + 1, remaining))
            complete = false;
    return complete;
}

/* This experiment recognizes the actual parsed fixture interface. Output RW
 * masks encode never-written components, unlike input RW masks. No shader text
 * or source-field spelling is used to infer a packed lane owner. */
static bool packed_output_direct_ftou(const USILProgram *program,
    const DXBCSignatureElement *field) {
    if (!program || !field || program->instruction_count < 1 ||
        program->instruction_count > PROBE_DOMAIN_INSTRUCTION_LIMIT ||
        program->instruction_alloc < program->instruction_count || !program->instructions ||
        program->cbuffer_count != 1 || program->cbuffer_alloc < 1 || !program->cbuffers)
        return false;
    unsigned declarations = 0, writes = 0;
    for (int index = 0; index < program->signature_declaration_count; ++index) {
        const USILSignatureDeclaration *declaration = &program->signature_declarations[index];
        if (declaration->operand_type != OPERAND_TYPE_OUTPUT ||
            !declaration->has_signature_register || declaration->register_id != field->register_id)
            continue;
        if (declaration->kind != USIL_SIGNATURE_DECL_OUTPUT_SIV || declaration->mask != 1u ||
            declaration->stream_index || declaration->has_array_element_count ||
            !declaration->has_system_value || declaration->system_value_name != 4u ||
            declaration->has_interpolation) return false;
        ++declarations;
    }
    for (int index = 0; index < program->instruction_count; ++index) {
        const USILInstruction *instruction = &program->instructions[index];
        if (instruction->operand_count < 0 || instruction->operand_count > 4) return false;
        if (!instruction->operand_count) continue;
        const DXBCOperand *destination = &instruction->operands[0];
        if (destination->type != OPERAND_TYPE_OUTPUT || destination->register_index < 0 ||
            (uint32_t)destination->register_index != field->register_id) continue;
        if (instruction->opcode != USIL_OP_FTOU || instruction->operand_count != 2 ||
            instruction->saturate || instruction->precise_mask ||
            usil_operand_destination_lane_mask(destination) != 1u ||
            destination->register_index_dim != 1 || destination->index_representations[0] ||
            !destination->index_has_immediate[0] || destination->index_value_exceeds_int[0] ||
            destination->index_values[0] != field->register_id ||
            destination->rel_op0 || destination->rel_op1 || destination->rel_op2 ||
            destination->has_neg || destination->has_abs || destination->min_precision ||
            destination->extended_token_count) return false;
        const DXBCOperand *source = &instruction->operands[1];
        const USILConstantBuffer *buffer = &program->cbuffers[0];
        USILOperandUseInfo use = {0};
        if (source->type != OPERAND_TYPE_CONSTANT_BUFFER || source->register_index_dim != 2 ||
            source->register_index < 0 || source->register_index != buffer->reg_idx ||
            source->rel_offset0 < 0 || source->rel_offset0 >= buffer->size || buffer->dynamic_indexed ||
            source->swizzle_mode != 2 || source->has_neg || source->has_abs || source->min_precision ||
            source->extended_token_count || source->rel_op0 || source->rel_op1 || source->rel_op2 ||
            source->index_representations[0] || source->index_representations[1] ||
            !source->index_has_immediate[0] || !source->index_has_immediate[1] ||
            source->index_value_exceeds_int[0] || source->index_value_exceeds_int[1] ||
            source->index_values[0] != (uint32_t)source->register_index ||
            source->index_values[1] != (uint32_t)source->rel_offset0 ||
            !usil_instruction_operand_use(program, instruction, 1, &use) ||
            use.use != USIL_OPERAND_USE_SOURCE || use.source_lane_mask != 1u) return false;
        for (unsigned lane = 0; lane < 4u; ++lane)
            if (source->swizzle[lane] != 1u) return false;
        ++writes;
    }
    return declarations == 1u && writes == 1u;
}

static bool packed_output_vertex_shape(const USILProgram *program,
                                       int *packed_register, int *position_field) {
    if (!program || !packed_register || !position_field ||
        program->program_type != DXBC_PROGRAM_TYPE_VERTEX ||
        !program->has_stage_contract || !program->has_parsed_signature_authority ||
        program->input_count < 0 || program->input_count > PROBE_DOMAIN_SIGNATURE_LIMIT ||
        program->input_alloc < program->input_count ||
        (program->input_alloc != 0) != (program->inputs != NULL) ||
        (program->output_count != 3 && program->output_count != 4) ||
        program->output_alloc < program->output_count || !program->outputs ||
        program->patch_constant_count ||
        program->signature_declaration_count < 0 ||
        program->signature_declaration_count > PROBE_DOMAIN_DECLARATION_LIMIT ||
        program->signature_declaration_alloc < program->signature_declaration_count ||
        (program->signature_declaration_alloc != 0) !=
            (program->signature_declarations != NULL) ||
        !usil_signature_authority_is_valid(program)) return false;
    const DXBCSignatureElement *position = NULL, *xy = NULL, *zw = NULL, *converted = NULL;
    int position_index = -1;
    for (int index = 0; index < program->output_count; ++index) {
        const DXBCSignatureElement *field = &program->outputs[index];
        if (!linked_inline_signature(field) ||
            field->stream_index || field->min_precision ||
            field->register_id >= (unsigned)HLSL_SM5_IO_REGISTER_COUNT ||
            field->rw_mask != (uint8_t)(15u & ~(unsigned)field->mask)) return false;
        if (program->output_count == 4 && index == 3 && field->component_type == 1u &&
            field->system_value == 4u && !field->semantic_index && field->mask == 1u &&
            field->rw_mask == 14u && !strcmp(field->semantic_name, "SV_RenderTargetArrayIndex")) {
            converted = field;
            continue;
        }
        if (field->component_type != 3u) return false;
        if (field->system_value == 1 && field->semantic_index == 0 &&
            field->mask == 15 && !position) {
            position = field;
            position_index = index;
        }
        else if (!field->system_value && !strcmp(field->semantic_name, "TEXCOORD") &&
                 field->semantic_index == 0 && field->mask == 3 && !xy) xy = field;
        else if (!field->system_value && !strcmp(field->semantic_name, "TEXCOORD") &&
                 field->semantic_index == 1 && field->mask == 12 && !zw) zw = field;
        else return false;
    }
    if (!position || !xy || !zw || position->register_id == xy->register_id ||
        zw->register_id != xy->register_id ||
        (program->output_count == 4 && (!converted ||
         converted->register_id == position->register_id || converted->register_id == xy->register_id ||
         !packed_output_direct_ftou(program, converted)))) return false;
    *packed_register = (int)xy->register_id;
    *position_field = position_index;
    return true;
}

/* Reuse the decoded source-use demand and component selection. Both retained
 * immediate representations must agree; no float conversion or token rewrite
 * participates in selecting the actual warm counterexample. */
static bool packed_output_literal(const USILProgram *program,
    const USILInstruction *instruction, int operand_index, int packed_register, bool scalar_globals, bool global_fields,
    uint8_t *component_mask, uint8_t *demanded_lanes) {
    if (!program || !instruction || !component_mask || !demanded_lanes ||
        (global_fields ? instruction->opcode != USIL_OP_ADD || instruction->operand_count != 3 || operand_index != 2 :
            scalar_globals ? instruction->opcode != USIL_OP_MAD || instruction->operand_count != 4 || operand_index != 3 :
            instruction->opcode != USIL_OP_MUL || instruction->operand_count != 3 || operand_index > 2) ||
        instruction->saturate || instruction->precise_mask ||
        operand_index < 1 || operand_index > 3) return false;
    const DXBCOperand *destination = &instruction->operands[0];
    const uint8_t lanes = usil_operand_destination_lane_mask(destination);
    if ((lanes != 3 && lanes != 12 && lanes != 15) ||
        destination->type != (global_fields ? OPERAND_TYPE_TEMP : OPERAND_TYPE_OUTPUT) ||
        destination->register_index < 0 || destination->register_index_dim != 1 ||
        destination->rel_op0 || destination->rel_op1 || destination->rel_op2 ||
        destination->has_neg || destination->has_abs || destination->min_precision ||
        destination->extended_token_count ||
        destination->register_index != (global_fields ? 0 : packed_register) ||
        (global_fields && lanes != 3)) return false;
    const DXBCOperand *operand = &instruction->operands[operand_index];
    USILOperandUseInfo use = {0};
    if (operand->type != OPERAND_TYPE_IMMEDIATE32 || operand->has_neg || operand->has_abs ||
        operand->min_precision || operand->extended_token_count ||
        operand->register_index_dim || operand->rel_op0 || operand->rel_op1 || operand->rel_op2 ||
        (operand->imm_value_count != 1 && operand->imm_value_count != 4) ||
        operand->immediate_word_count != operand->imm_value_count ||
        !usil_instruction_operand_use(program, instruction, operand_index, &use) ||
        use.use != USIL_OPERAND_USE_SOURCE || use.source_lane_mask != lanes) return false;
    uint8_t captured = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (!(use.source_lane_mask & (1u << lane))) continue;
        const int selected = operand->imm_value_count == 1 ? 0 :
            usil_operand_source_component(operand, lane);
        if (selected < 0 || selected >= operand->imm_value_count ||
            selected >= operand->immediate_word_count ||
            operand->imm_values[selected] != (global_fields ? UINT32_C(0x3f800000) : scalar_globals ? UINT32_C(0x3f000000) : UINT32_C(0x3ec00000)) ||
            operand->immediate_words[selected] != operand->imm_values[selected]) return false;
        captured |= (uint8_t)(1u << selected);
    }
    if (!captured) return false;
    *component_mask = captured;
    *demanded_lanes = use.source_lane_mask;
    return true;
}

/* The warm counterexample changes the demanded components of one broadcast
 * literal owned by the decoded target. It replays the ordinary inverse; it never guesses a
 * literal span or supplies authored fragment text to reconstruction. */
static bool reconstruct_structured(const DXBCContainerView *target,
    StringBuilder *source, ProbeDecodedLiteral *literal_owner, bool change_literal,
    bool vertex_fixture, bool packed_output_fixture,
    const SerializedProgramParameters *parameters, bool scalar_globals, bool inspect_only) {
    DXBCDocument document;
    dxbc_document_init(&document);
    DXBCContainer semantic = {0};
    DXBCStageContract contract;
    dxbc_stage_contract_init(&contract);
    USILProgram program = {0};
    HLSLExpressionSourceMap map = {0};
    HLSLSourceQualityResult quality = {0};
    HLSLEmitDiagnostic diagnostic;
    bool accepted = false;
    if (!target || !source || !literal_owner || !sb_ok(source) || source->len ||
        !dxbc_document_parse(&document, target->data, target->size, NULL) ||
        !dxbc_document_decode_semantic(&document, &semantic) ||
        !dxbc_stage_contract_decode(&document, &semantic, &contract, NULL) ||
        !usil_translate_with_stage_contract(&program, &semantic, &contract) ||
        program.program_type != (vertex_fixture ? DXBC_PROGRAM_TYPE_VERTEX : DXBC_PROGRAM_TYPE_PIXEL) ||
        program.instruction_count > PROBE_DOMAIN_INSTRUCTION_LIMIT ||
        program.input_count > PROBE_DOMAIN_SIGNATURE_LIMIT ||
        !native_named_program_matches(&program, parameters, scalar_globals) ||
        (packed_output_fixture
            ? program.output_count < 1 || program.output_count > PROBE_DOMAIN_SIGNATURE_LIMIT ||
              program.output_alloc < program.output_count
            : program.output_count != (vertex_fixture ? 2 : 1)) || !program.outputs) {
        puts("structured_decode=failed structured_source_result=not-attempted");
        goto done;
    }
    int packed_register = -1, position_field = -1;
    const bool packed_shape = !packed_output_fixture ||
        (print_domain_signature("packed-vertex-output", program.outputs, program.output_count) &&
         packed_output_vertex_shape(&program, &packed_register, &position_field));
    bool output_shape = packed_output_fixture || (!vertex_fixture && program.outputs[0].mask == 7 &&
        program.outputs[0].component_type == 3);
    if (vertex_fixture && !packed_output_fixture) {
        unsigned position = 0, value = 0;
        for (int index = 0; index < program.output_count; ++index) {
            const DXBCSignatureElement *field = &program.outputs[index];
            if (field->component_type != 3) goto done;
            if (field->system_value == 1 && field->mask == 15) ++position;
            else if (!field->system_value && field->mask == 7) ++value;
        }
        output_shape = position == 1 && value == 1;
    }
    if (!output_shape) goto done;
    ProbePositionOutput position_output = {0};
    bool position_split = false, position_prepared = false;
    if (packed_output_fixture && packed_shape) {
        unsigned writes = 0;
        uint8_t written_mask = 0;
        const DXBCSignatureElement *position = &program.outputs[position_field];
        for (int index = 0; index < program.instruction_count; ++index) {
            const USILInstruction *instruction = &program.instructions[index];
            if (!instruction->operand_count) continue;
            const DXBCOperand *destination = &instruction->operands[0];
            USILOperandUseInfo use = {0};
            if (destination->type != OPERAND_TYPE_OUTPUT || destination->register_index < 0 ||
                (uint32_t)destination->register_index != position->register_id ||
                !usil_instruction_operand_use(&program, instruction, 0, &use) ||
                use.use != USIL_OPERAND_USE_DESTINATION) continue;
            ++writes;
            written_mask |= usil_operand_destination_lane_mask(destination);
        }
        position_split = writes != 1u || written_mask != 15;
        position_prepared = hlsl_position_output_plan_prepare(&program, &position_output.plan) &&
            position_output.plan.assembly.present &&
            position_output.plan.assembly.output_signature_index == (uint32_t)position_field &&
            position_output.plan.assembly.output.register_id == position->register_id &&
            position_output.plan.assembly.output.system_value == 1u &&
            position_output.plan.assembly.output.mask == 15 &&
            !position_output.plan.assembly.output.rw_mask &&
            (position_output.plan.assembly.pieces[0].opcode == USIL_OP_MOV ||
             position_output.plan.assembly.pieces[0].opcode == USIL_OP_MAD) &&
            position_output.plan.assembly.pieces[1].opcode == USIL_OP_MOV &&
            position_output.plan.assembly.pieces[0].mask == 3 &&
            position_output.plan.assembly.pieces[1].mask == 12 &&
            position_output.plan.assembly.pieces[0].width == 2 &&
            position_output.plan.assembly.pieces[1].width == 2 &&
            position_output.plan.assembly.pieces[0].instruction_index !=
                position_output.plan.assembly.pieces[1].instruction_index &&
            position_mad_leaf_facts(&program, parameters, &position_output);
        const bool actual_mad = program.instruction_count && program.instructions[0].opcode == USIL_OP_MAD;
        printf("packed_output_position field=%d register=%u writes=%u union_lanes=%u "
               "scope=%s actual_mov_plan=%d\n", position_field, position->register_id,
               writes, (unsigned)written_mask, position_split
                   ? position_prepared ? actual_mad ? "mad-xy-and-mov-zw" : "two-mov-pieces"
                       : actual_mad ? "outside-bounded-mad" : "outside-bounded-mov" : "full-field",
               position_prepared && !actual_mad);
        if (actual_mad)
            printf("packed_output_position_actual_mad_plan=%d input_and_same_field_cb_facts=%d "
                   "callback_operand_indices=not-exposed\n", position_prepared, position_output.mad);
        if (position_prepared) {
            for (unsigned piece = 0; piece < (unsigned)HLSL_DOMAIN_OUTPUT_PIECE_COUNT; ++piece) {
                const HLSLDomainOutputPiece *owner = &position_output.plan.assembly.pieces[piece];
                printf("packed_output_position_piece index=%u instruction=%d raw_instruction=%u "
                       "opcode=%u destination_register=%u destination_lanes=%u width=%u\n",
                       piece, owner->instruction_index, owner->source_instruction_index,
                       (unsigned)owner->opcode, owner->destination_register,
                       (unsigned)owner->mask, (unsigned)owner->width);
            }
        }
    }
    printf("structured_decode=complete stage=%u signature_authority=%d stage_contract=%d "
           "inputs=%d outputs=%d instructions=%d temps=%d\n",
           (unsigned)program.program_type, program.has_parsed_signature_authority, program.has_stage_contract,
           program.input_count, program.output_count, program.instruction_count, program.temp_count);
    for (int index = 0; index < program.input_count; ++index) {
        const DXBCSignatureElement *field = &program.inputs[index];
        printf("structured_input index=%d semantic=%.64s semantic_index=%u register=%u mask=%u rw_mask=%u "
               "type=%u interpolation=%u\n", index, dxbc_signature_semantic_name(field),
               field->semantic_index, field->register_id, (unsigned)field->mask, (unsigned)field->rw_mask,
               field->component_type, (unsigned)field->interpolation_mode);
    }
    if (inspect_only) {
        if (program.cbuffer_count < 0 || program.cbuffer_count > HLSL_SM5_CBUFFER_REGISTER_COUNT ||
            program.cbuffer_alloc < program.cbuffer_count || (program.cbuffer_count && !program.cbuffers)) goto done;
        for (int index = 0; index < program.cbuffer_count; ++index)
            printf("structured_cbuffer index=%d register=%d rows=%d dynamic_indexed=%d\n", index,
                program.cbuffers[index].reg_idx, program.cbuffers[index].size, program.cbuffers[index].dynamic_indexed);
    }
    const bool global_fields = scalar_globals && parameters && parameters->cb_count == 1 &&
        parameters->constant_buffers[0].var_count > 1;
    ProbeDecodedLiteral captured = {0};
    unsigned packed_literal_count = 0;
    for (int index = 0; index < program.instruction_count; ++index) {
        USILInstruction *instruction = &program.instructions[index];
        printf("structured_instruction index=%d raw_instruction=%u opcode=%u name=%s "
               "operands=%d destination_lanes=%u\n", index,
               instruction->source_instruction_index, (unsigned)instruction->opcode,
               hlsl_emit_opcode_name(instruction->opcode), instruction->operand_count,
               instruction->operand_count && (instruction->opcode == USIL_OP_MOV ||
               instruction->opcode == USIL_OP_ADD || instruction->opcode == USIL_OP_MUL || instruction->opcode == USIL_OP_MAD ||
               instruction->opcode == USIL_OP_MIN || instruction->opcode == USIL_OP_MAX || instruction->opcode == USIL_OP_DIV ||
               (packed_output_fixture && instruction->opcode == USIL_OP_FTOU) ||
               instruction->opcode == USIL_OP_DP2 || instruction->opcode == USIL_OP_DP3 || instruction->opcode == USIL_OP_DP4 ||
               instruction->opcode == USIL_OP_LT || instruction->opcode == USIL_OP_GE ||
               instruction->opcode == USIL_OP_EQ || instruction->opcode == USIL_OP_NE)
                   ? (unsigned)usil_operand_destination_lane_mask(&instruction->operands[0]) : 0u);
        if (instruction->opcode == USIL_OP_LT || instruction->opcode == USIL_OP_GE ||
            instruction->opcode == USIL_OP_EQ || instruction->opcode == USIL_OP_NE ||
            instruction->opcode == USIL_OP_IF || instruction->opcode == USIL_OP_MAD ||
            instruction->opcode == USIL_OP_DP2 || instruction->opcode == USIL_OP_DP3 || instruction->opcode == USIL_OP_DP4 ||
            instruction->opcode == USIL_OP_ADD || instruction->opcode == USIL_OP_MOV ||
            (packed_output_fixture && (instruction->opcode == USIL_OP_MUL || instruction->opcode == USIL_OP_FTOU))) {
            size_t remaining = PROBE_DOMAIN_OPERAND_LIMIT;
            for (int operand_index = 0; operand_index < instruction->operand_count; ++operand_index)
                if (!print_domain_operand(&instruction->operands[operand_index], index,
                    operand_index, 0, 0, &remaining)) goto done;
        }
        if (packed_output_fixture) {
            if (!packed_shape) continue;
            for (int operand_index = 1; operand_index < instruction->operand_count; ++operand_index) {
                uint8_t component_mask = 0, demanded_lanes = 0;
                if (!packed_output_literal(&program, instruction, operand_index,
                        packed_register, scalar_globals, global_fields, &component_mask, &demanded_lanes)) continue;
                ++packed_literal_count;
                captured = (ProbeDecodedLiteral){.instruction = index, .operand = operand_index,
                    .component_mask = component_mask,
                    .raw_instruction = instruction->source_instruction_index,
                    .original_bits = global_fields ? UINT32_C(0x3f800000) : scalar_globals ? UINT32_C(0x3f000000) : UINT32_C(0x3ec00000), .opcode = instruction->opcode,
                    .demanded_lanes = demanded_lanes,
                    .destination_lanes = usil_operand_destination_lane_mask(&instruction->operands[0]),
                    .valid = true};
            }
            continue;
        }
        const bool comparison = instruction->opcode == USIL_OP_LT || instruction->opcode == USIL_OP_GE ||
            instruction->opcode == USIL_OP_EQ || instruction->opcode == USIL_OP_NE;
        const bool mad = instruction->opcode == USIL_OP_MAD;
        /* Prefer an actual third MAD operand over the comparator calibration.
         * Binary-only targets retain their original selected literal owner. */
        if ((captured.valid && (!mad || captured.opcode == USIL_OP_MAD)) ||
            (!comparison && !mad && instruction->opcode != USIL_OP_MUL && instruction->opcode != USIL_OP_ADD &&
            instruction->opcode != USIL_OP_MIN && instruction->opcode != USIL_OP_MAX) ||
            instruction->operand_count != (mad ? 4 : 3)) continue;
        for (int operand_index = mad ? 3 : 1; operand_index < instruction->operand_count; ++operand_index) {
            DXBCOperand *operand = &instruction->operands[operand_index];
            USILOperandUseInfo use = {0};
            if (operand->type != OPERAND_TYPE_IMMEDIATE32 || operand->has_neg || operand->has_abs ||
                operand->min_precision || operand->extended_token_count ||
                !usil_instruction_operand_use(&program, instruction, operand_index, &use) ||
                use.use != USIL_OPERAND_USE_SOURCE || !use.source_lane_mask) continue;
            uint8_t component_mask = 0;
            bool broadcast = true;
            const uint32_t expected_bits = mad ? UINT32_C(0x3e800000) : comparison ? UINT32_C(0x3ec00000)
                : instruction->opcode == USIL_OP_MUL || instruction->opcode == USIL_OP_MAX
                    ? UINT32_C(0x40000000) : UINT32_C(0x3f800000);
            for (int lane = 0; lane < 4; ++lane) {
                if (!(use.source_lane_mask & (1u << lane))) continue;
                const int selected = operand->imm_value_count == 1 ? 0 :
                    usil_operand_source_component(operand, lane);
                if (selected < 0 || selected >= operand->imm_value_count ||
                    selected >= operand->immediate_word_count ||
                    operand->imm_values[selected] != expected_bits ||
                    operand->immediate_words[selected] != expected_bits) {
                    broadcast = false;
                    break;
                }
                component_mask |= (uint8_t)(1u << selected);
            }
            if (!broadcast || !component_mask) continue;
            captured = (ProbeDecodedLiteral){.instruction = index, .operand = operand_index,
                .component_mask = component_mask,
                .raw_instruction = instruction->source_instruction_index,
                .original_bits = expected_bits, .opcode = instruction->opcode, .valid = true};
            break;
        }
    }
    if (packed_output_fixture) {
        if (!packed_shape) {
            puts("packed_output_signature=unavailable packed_output_source=not-attempted");
            goto done;
        }
        printf("packed_output_literal_candidates=%u required=1\n", packed_literal_count);
        if (packed_literal_count != 1) {
            puts("packed_output_literal_owner=unavailable packed_output_source=not-attempted");
            goto done;
        }
        printf("packed_output_literal_scope=%s demanded_lanes=%u destination_lanes=%u\n",
               global_fields ? "temporary-value" : captured.destination_lanes == 15 ? "whole-pair-boundary" : "whole-field",
               (unsigned)captured.demanded_lanes, (unsigned)captured.destination_lanes);
        if (captured.destination_lanes == 15) {
            printf("packed_output_whole_pair_boundary=excluded instruction=%d "
                   "raw_instruction=%u operand=%d component_mask=%u "
                   "original_bits=0x%08" PRIx32 " packed_output_source=not-attempted\n",
                   captured.instruction, captured.raw_instruction, captured.operand,
                   (unsigned)captured.component_mask, captured.original_bits);
            goto done;
        }
    }
    if (!captured.valid) {
        puts("structured_literal_owner=unavailable");
        goto done;
    }
    if (inspect_only) {
        printf("structured_literal_owner=decoded-target instruction=%d raw_instruction=%u "
               "operand=%d component_mask=%u original_bits=0x%08" PRIx32 " changed=0\n",
               captured.instruction, captured.raw_instruction, captured.operand,
               (unsigned)captured.component_mask, captured.original_bits);
        puts("structured_inspection=complete structured_source_result=not-attempted "
             "reason=unavailable-projected-metadata source_construction=not-run");
        goto done;
    }
    captured.shader_model_major = program.shader_model_major;
    if (change_literal) {
        if (!literal_owner->valid || captured.shader_model_major != literal_owner->shader_model_major ||
            captured.instruction != literal_owner->instruction ||
            captured.operand != literal_owner->operand || captured.component_mask != literal_owner->component_mask ||
            captured.raw_instruction != literal_owner->raw_instruction ||
            captured.opcode != literal_owner->opcode || captured.original_bits != literal_owner->original_bits ||
            captured.demanded_lanes != literal_owner->demanded_lanes ||
            captured.destination_lanes != literal_owner->destination_lanes)
            goto done;
        DXBCOperand *operand = &program.instructions[captured.instruction].operands[captured.operand];
        for (int component = 0; component < 4; ++component) {
            if (!(captured.component_mask & (1u << component))) continue;
            operand->imm_values[component] = UINT32_C(0x40400000);
            operand->immediate_words[component] = UINT32_C(0x40400000);
        }
    } else {
        *literal_owner = captured;
    }
    printf("structured_literal_owner=decoded-target instruction=%d raw_instruction=%u "
           "operand=%d component_mask=%u original_bits=0x%08" PRIx32 " changed=%d\n",
           captured.instruction, captured.raw_instruction, captured.operand,
           (unsigned)captured.component_mask, captured.original_bits, change_literal);
    HLSLEmitOptions options = HLSL_EMIT_HIGH_LEVEL_OPTIONS_INIT;
    options.expression_source_map = &map;
    options.source_quality = &quality;
    if (position_prepared) {
        options.source_quality_observer = position_output_observer;
        options.source_quality_observer_context = &position_output;
    }
    const HLSLEmitNames names = {.entry_point = vertex_fixture ? "vert" : "frag",
        .input_struct = vertex_fixture ? "VertexInput" : "FragmentInput",
        .output_struct = vertex_fixture ? "VertexOutput" : "FragmentOutput"};
    const bool emitted = hlsl_emit_with_options_diagnostic(&program, source,
        parameters, NULL, &names, &options, &diagnostic);
    printf("structured_source_result=%s status=%s phase=%s reason=%s instruction=%d "
           "raw_instruction=%u bytes=%zu\n", emitted ? "generated" : "unavailable",
           hlsl_emit_status_name(diagnostic.status), hlsl_emit_phase_name(diagnostic.phase),
           hlsl_emit_reason_name(diagnostic.reason), diagnostic.instruction_index,
           diagnostic.source_instruction_index, source->len);
    if (emitted) {
        const bool map_valid = hlsl_expression_source_map_matches(&map, &program, source->buf);
        print_hash(vertex_fixture
                       ? (change_literal ? "mutated_vertex_sha256" : "reconstructed_vertex_sha256")
                       : (change_literal ? "mutated_fragment_sha256" : "reconstructed_fragment_sha256"),
                   source->buf, source->len);
        printf("structured_quality=%s reasons=0x%x units=%zu incomplete=%zu residual=%zu "
               "unknown_provenance=%zu map_complete=%d map_count=%zu map_valid=%d "
               "cbuffer_declarations=%zu cbuffer_fields=%zu\n",
               hlsl_source_quality_class_name(quality.classification), quality.reasons,
               quality.counts.inspected_units, quality.counts.incomplete_units,
               quality.counts.residual_total, quality.counts.unknown_provenance,
               map.complete, map.count, map_valid,
               quality.counts.cbuffer_declarations, quality.counts.cbuffer_fields);
        StringBuilder quality_details;
        sb_init(&quality_details);
        if (hlsl_source_quality_append_json(&quality, &quality_details))
            printf("structured_quality_details=%s\n", quality_details.buf);
        sb_free(&quality_details);
        accepted = map_valid && map.complete &&
            quality.classification != HLSL_SOURCE_QUALITY_FAILED;
        if (packed_output_fixture) {
            const HLSLExpressionOrigin *origin = (size_t)captured.instruction < map.count
                ? &map.origins[captured.instruction] : NULL;
            const bool owner_printed = origin && hlsl_expression_origin_has_span(origin->kind) &&
                origin->instruction_index == captured.instruction &&
                origin->source_instruction_index == captured.raw_instruction &&
                origin->destination_lanes == captured.destination_lanes;
            printf("packed_output_decoded_literal_map_owned=%d\n", owner_printed);
            accepted = accepted && owner_printed;
            if (position_split) {
                const bool position_owned = position_prepared &&
                    position_output_map_owned(&position_output, &map, source->len);
                printf("packed_output_position_piece_map_owned=%d assembly_observations=%u "
                       "xy_child_observed=%d zw_child_observed=%d\n", position_owned,
                       position_output.assembly_observations, position_output.child_observed[0],
                       position_output.child_observed[1]);
                if (position_output.mad)
                    printf("packed_output_position_mad_owned=%d actual_mad_instruction=%d "
                           "raw_instruction=%u binary_observations=%u operand_observations=%u "
                           "input_leaf_observed=%d scale_leaf_observed=%d offset_leaf_observed=%d "
                           "callback_binary_operators=not-exposed callback_operand_indices=not-exposed\n",
                           position_owned, position_output.plan.assembly.pieces[0].instruction_index,
                           position_output.plan.assembly.pieces[0].source_instruction_index,
                           position_output.mad_binary_observations, position_output.mad_operand_observations,
                           position_output.mad_leaf_observed[0], position_output.mad_leaf_observed[1],
                           position_output.mad_leaf_observed[2]);
                if (position_owned) {
                    for (unsigned piece = 0; piece < (unsigned)HLSL_DOMAIN_OUTPUT_PIECE_COUNT; ++piece) {
                        const HLSLDomainOutputPiece *owner = &position_output.plan.assembly.pieces[piece];
                        const HLSLExpressionOrigin *child_origin =
                            &map.origins[owner->instruction_index];
                        printf("packed_output_position_child_span index=%u instruction=%d "
                               "raw_instruction=%u destination_lanes=%u begin=%zu end=%zu\n",
                            piece,
                            child_origin->instruction_index,
                            child_origin->source_instruction_index,
                            (unsigned)child_origin->destination_lanes,
                            child_origin->source_begin,
                            child_origin->source_end);
                    }
                }
                accepted = accepted && position_owned;
            }
        }
    }
done:
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&semantic);
    dxbc_document_free(&document);
    return accepted;
}

typedef enum { PROBE_FRAGMENT_INACTIVE, PROBE_FRAGMENT_SAMPLED } ProbeSimpleFragment;

/* Both closed fragment proofs use the ordinary emitter. Counterexamples
 * change an actual literal or the actual active input declaration. */
static bool reconstruct_simple_fragment(const DXBCContainerView *target,
    StringBuilder *source,
    ProbeDecodedLiteral *owner,
    bool changed,
    const SerializedProgramParameters *parameters,
    ProbeSimpleFragment family) {
    DXBCDocument document;
    dxbc_document_init(&document);
    DXBCContainer semantic = {0};
    DXBCStageContract contract;
    dxbc_stage_contract_init(&contract);
    USILProgram program = {0};
    HLSLInactiveInputPlan plan = {0};
    HLSLSampledFragmentPlan sampled = {0};
    HLSLSampledDiscardPlan discard = {0};
    const bool texture_sample = family == PROBE_FRAGMENT_SAMPLED;
    const char *prefix = texture_sample ? "sampled" : "inactive";
    bool accepted = false;
    if (!target || !source || !owner || source->len || !sb_ok(source) ||
        !dxbc_document_parse(&document, target->data, target->size, NULL) ||
        !dxbc_document_decode_semantic(&document, &semantic) ||
        !dxbc_stage_contract_decode(&document, &semantic, &contract, NULL) ||
        !usil_translate_with_stage_contract(&program, &semantic, &contract) ||
        !(texture_sample ? hlsl_sampled_fragment_plan_prepare(&program, &sampled)
                         : hlsl_inactive_input_plan_prepare(&program, &plan)) ||
        !print_domain_signature(
            texture_sample ? "sampled-fragment-input" : "inactive-fragment-input",
            program.inputs,
            program.input_count) ||
        !print_domain_signature(
            texture_sample ? "sampled-fragment-output" : "inactive-fragment-output",
            program.outputs,
            program.output_count)) {
        goto done;
    }
    const int active_field = texture_sample ? sampled.coordinate_field : plan.active_input_field;
    if (sampled.discard && !hlsl_sampled_discard_plan_prepare(&program, &discard)) {
        goto done;
    }
    bool literal = active_field < 0;
    int literal_instruction = 0;
    int literal_operand = 1;
    const char *counterexample_owner =
        literal ? "decoded-mov-literal" : "decoded-input-declaration-interpolation";
    if (texture_sample) {
        literal = sampled.explicit_level || sampled.nan_guard || sampled.discard;
        literal_operand = 4;
        counterexample_owner =
            literal ? "decoded-level-literal" : "decoded-input-declaration-interpolation";
        if (sampled.nan_guard) {
            literal_instruction = 10;
            literal_operand = 2;
            counterexample_owner = "decoded-selection-literal";
        } else if (sampled.discard) {
            literal_instruction = discard.comparison_index;
            literal_operand = discard.literal_first ? 1 : 2;
            counterexample_owner = "decoded-discard-literal";
        }
    }
    ProbeDecodedLiteral captured = {.instruction = literal ? literal_instruction : -1,
        .operand = literal ? literal_operand : active_field,
        .raw_instruction = program.instructions[literal_instruction].source_instruction_index,
        .original_bits =
            literal
                ? program.instructions[literal_instruction].operands[literal_operand].imm_values[0]
                : program.inputs[active_field].interpolation_mode,
        .opcode = program.instructions[literal_instruction].opcode,
        .shader_model_major = program.shader_model_major,
        .valid = true};
    int declaration_index = -1;
    if (!literal) {
        for (int index = 0; index < program.signature_declaration_count; ++index) {
            if (program.signature_declarations[index].kind == USIL_SIGNATURE_DECL_INPUT_PS) {
                declaration_index = index;
            }
        }
        if (declaration_index < 0) {
            goto done;
        }
        captured.raw_instruction =
            program.signature_declarations[declaration_index].source_instruction_index;
    }
    if (changed) {
        if (!owner->valid || owner->instruction != captured.instruction ||
            owner->operand != captured.operand ||
            owner->raw_instruction != captured.raw_instruction ||
            owner->original_bits != captured.original_bits ||
            owner->shader_model_major != captured.shader_model_major ||
            owner->opcode != captured.opcode) {
            goto done;
        }
        if (literal) {
            const uint32_t replacement = captured.original_bits == UINT32_C(0x3f400000)
                                             ? UINT32_C(0x3f000000)
                                             : UINT32_C(0x3f400000);
            DXBCOperand *operand =
                &program.instructions[literal_instruction].operands[literal_operand];
            operand->imm_values[0] = replacement;
            operand->immediate_words[0] = replacement;
            if (texture_sample && !sampled.nan_guard) {
                for (unsigned lane = 1; lane < 4; ++lane) {
                    operand->imm_values[lane] = replacement;
                }
            }
        } else {
            const uint8_t replacement = captured.original_bits == 3u ? 2u : 3u;
            program.inputs[active_field].interpolation_mode = replacement;
            program.signature_declarations[declaration_index].interpolation_mode = replacement;
        }
        if (!(texture_sample ? hlsl_sampled_fragment_plan_prepare(&program, &sampled)
                             : hlsl_inactive_input_plan_prepare(&program, &plan))) {
            goto done;
        }
    } else {
        *owner = captured;
    }
    printf("%s_counterexample_owner=%s instruction=%d raw_instruction=%u field_or_operand=%d "
           "original=0x%08" PRIx32 " changed=%d model=%u.0\n",
        prefix,
        counterexample_owner,
        captured.instruction,
        captured.raw_instruction,
        captured.operand,
        captured.original_bits,
        changed,
        program.shader_model_major);
    HLSLEmitOptions options = HLSL_EMIT_HIGH_LEVEL_OPTIONS_INIT;
    HLSLExpressionSourceMap map;
    HLSLSourceQualityResult quality;
    HLSLEmitDiagnostic diagnostic;
    options.expression_source_map = &map;
    options.source_quality = &quality;
    const HLSLEmitNames names = {.entry_point = "frag"};
    const bool emitted = hlsl_emit_with_options_diagnostic(
        &program, source, parameters, NULL, &names, &options, &diagnostic);
    const bool mapped =
        emitted && map.complete && hlsl_expression_source_map_matches(&map, &program, source->buf);
    printf("%s_source_result=%s status=%s phase=%s reason=%s bytes=%zu quality=%s reasons=0x%x "
           "incomplete=%zu residual=%zu unknown=%zu map_complete=%d map_count=%zu map_valid=%d\n",
        prefix,
        emitted ? "generated" : "unavailable",
        hlsl_emit_status_name(diagnostic.status),
        hlsl_emit_phase_name(diagnostic.phase),
        hlsl_emit_reason_name(diagnostic.reason),
        source->len,
        hlsl_source_quality_class_name(quality.classification),
        quality.reasons,
        quality.counts.incomplete_units,
        quality.counts.residual_total,
        quality.counts.unknown_provenance,
        map.complete,
        map.count,
        mapped);
    if (texture_sample) {
        printf("sampled_resource_declarations=%zu actual_metadata_supplied=%d\n",
            quality.counts.resource_declarations,
            parameters != NULL);
    }
    if (emitted) {
        print_hash(changed ? "mutated_fragment_sha256" : "reconstructed_fragment_sha256",
            source->buf,
            source->len);
    }
    accepted = mapped && map.count == (size_t)program.instruction_count &&
               quality.classification == HLSL_SOURCE_QUALITY_CLEAN && !quality.reasons &&
               !quality.counts.incomplete_units && !quality.counts.residual_total &&
               !quality.counts.unknown_provenance;
done:
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&semantic);
    dxbc_document_free(&document);
    return accepted;
}

static bool structured_wrapper(const StringBuilder *fragment, StringBuilder *wrapper,
                               const char *shader_name, bool vertex_fixture, unsigned shader_model_major) {
    if ((shader_model_major != 4u && shader_model_major != 5u) || !fragment || !sb_ok(fragment) || !fragment->buf || fragment->len > PROBE_SOURCE_LIMIT ||
        !wrapper || !sb_ok(wrapper) || wrapper->len) return false;
    sb_appendf(wrapper, "Shader \"%s\"\n{\n    SubShader\n    {\n        Pass\n        {\n"
        "            HLSLPROGRAM\n#pragma target %u.0\n#pragma only_renderers d3d11\n"
        "#pragma vertex vert\n#pragma fragment frag\n", shader_name, shader_model_major);
    sb_append_len(wrapper, fragment->buf, fragment->len);
    sb_append(wrapper, vertex_fixture
        ? "float4 frag() : SV_Target { return float4(0.25f, 0.5f, 0.75f, 1.0f); }\n"
        : "float4 vert(float4 position : POSITION) : SV_POSITION { return position; }\n");
    sb_append(wrapper, "ENDHLSL\n        }\n    }\n}\n");
    return sb_ok(wrapper) && wrapper->len <= PROBE_SOURCE_LIMIT;
}

/* Inspect the compiler's actual DOMAIN target, then attempt the normal inverse.
 * Authored fixture text and preprocessing controls are not inverse inputs. This
 * mode prints bounded facts only and supplies no substitute DOMAIN or metadata.
 */
static bool inspect_domain(const DXBCContainerView *target, StringBuilder *source,
                           OwnedLiteralMutation *mutation,
                           ProbeLinkedInterface *linked_interface) {
    DXBCDocument document;
    dxbc_document_init(&document);
    DXBCContainer semantic = {0};
    DXBCStageContract contract;
    dxbc_stage_contract_init(&contract);
    USILProgram program = {0};
    StringBuilder owned_source;
    sb_init(&owned_source);
    HLSLStageCoverage coverage = {0};
    HLSLExpressionSourceMap map = {0};
    HLSLSourceQualityResult quality = {0};
    HLSLEmitDiagnostic diagnostic;
    bool accepted = false;
    if (!dxbc_document_parse(&document, target->data, target->size, NULL) ||
        !dxbc_document_decode_semantic(&document, &semantic) ||
        !dxbc_stage_contract_decode(&document, &semantic, &contract, NULL) ||
        !usil_translate_with_stage_contract(&program, &semantic, &contract) ||
        program.program_type != DXBC_PROGRAM_TYPE_DOMAIN) {
        puts("domain_decode=failed domain_source_result=not-attempted");
        goto done;
    }
    printf("domain_decode=complete stage=%u model=%u.%u signature_authority=%d "
           "stage_contract=%d domain=%u input_control_points=%u "
           "inputs=%d outputs=%d patch_constants=%d declarations=%d "
           "instructions=%d temps=%d cbuffers=%d textures=%d samplers=%d "
           "uavs=%d icb_words=%d global_flags=0x%x\n",
           (unsigned)program.program_type, (unsigned)program.shader_model_major,
           (unsigned)program.shader_model_minor, program.has_parsed_signature_authority,
           program.has_stage_contract, (unsigned)program.tessellation.domain,
           program.tessellation.input_control_point_count, program.input_count,
           program.output_count, program.patch_constant_count,
           program.signature_declaration_count, program.instruction_count,
           program.temp_count, program.cbuffer_count, program.texture_count,
           program.sampler_count, program.uav_count, program.icb_value_count,
           program.global_flags);
    bool complete = print_domain_signature("input", program.inputs, program.input_count);
    if (!print_domain_signature("output", program.outputs, program.output_count))
        complete = false;
    if (!print_domain_signature("patch", program.patch_constants,
                                 program.patch_constant_count))
        complete = false;
    const int declaration_count = program.signature_declaration_count <
        PROBE_DOMAIN_DECLARATION_LIMIT ? program.signature_declaration_count
        : PROBE_DOMAIN_DECLARATION_LIMIT;
    for (int index = 0; index < declaration_count; ++index) {
        const USILSignatureDeclaration *declaration = &program.signature_declarations[index];
        printf("domain_declaration index=%d raw_instruction=%u kind=%u type=%u "
               "has_register=%d register=%u mask=%u stream=%u has_array=%d "
               "array_count=%u has_system=%d system=%u has_interpolation=%d "
               "interpolation=%u\n", index, declaration->source_instruction_index,
               (unsigned)declaration->kind, (unsigned)declaration->operand_type,
               declaration->has_signature_register, declaration->register_id,
               (unsigned)declaration->mask, (unsigned)declaration->stream_index,
               declaration->has_array_element_count,
               (unsigned)declaration->array_element_count, declaration->has_system_value,
               declaration->system_value_name, declaration->has_interpolation,
               (unsigned)declaration->interpolation_mode);
    }
    if (declaration_count != program.signature_declaration_count)
        complete = false;
    const int instruction_count = program.instruction_count < PROBE_DOMAIN_INSTRUCTION_LIMIT
        ? program.instruction_count : PROBE_DOMAIN_INSTRUCTION_LIMIT;
    size_t operands_remaining = PROBE_DOMAIN_OPERAND_LIMIT;
    for (int index = 0; index < instruction_count; ++index) {
        const USILInstruction *instruction = &program.instructions[index];
        printf("domain_instruction index=%d raw_instruction=%u opcode=%u name=%s "
               "operands=%d saturate=%d precise=%u shape_valid=%d\n", index,
               instruction->source_instruction_index, (unsigned)instruction->opcode,
               hlsl_emit_opcode_name(instruction->opcode), instruction->operand_count,
               instruction->saturate, (unsigned)instruction->precise_mask,
               usil_instruction_shape_valid(&program, instruction));
        for (int operand = 0; operand < instruction->operand_count && operand < DXBC_MAX_OPERANDS;
             ++operand) {
            USILOperandUseInfo use = {0};
            const bool valid = usil_instruction_operand_use(&program, instruction, operand, &use);
            printf("domain_operand_use instruction=%d operand=%d valid=%d use=%u "
                   "demanded_lanes=%u\n", index, operand, valid, (unsigned)use.use,
                   (unsigned)use.source_lane_mask);
            if (!print_domain_operand(&instruction->operands[operand], index, operand,
                                      0, 0, &operands_remaining))
                complete = false;
        }
    }
    if (instruction_count != program.instruction_count)
        complete = false;
    printf("domain_summary_complete=%d instruction_limit=%d declaration_limit=%d "
           "signature_limit=%d operand_limit=%d operand_depth_limit=%d\n", complete,
           PROBE_DOMAIN_INSTRUCTION_LIMIT, PROBE_DOMAIN_DECLARATION_LIMIT,
           PROBE_DOMAIN_SIGNATURE_LIMIT, PROBE_DOMAIN_OPERAND_LIMIT,
           PROBE_DOMAIN_OPERAND_DEPTH_LIMIT);
    HLSLEmitOptions options = HLSL_EMIT_HIGH_LEVEL_OPTIONS_INIT;
    options.expression_source_map = &map;
    options.source_quality = &quality;
    const HLSLEmitNames names = {.entry_point = "domain", .input_struct = "DomainPoint"};
    const bool emitted = hlsl_emit_with_options_diagnostic(&program, source,
        NULL, NULL, &names, &options, &diagnostic);
    printf("domain_source_result=%s status=%s phase=%s reason=%s instruction=%d "
           "raw_instruction=%u opcode=%d operand=%d bytes=%zu\n",
           emitted ? "generated" : diagnostic.status == HLSL_EMIT_STATUS_UNSUPPORTED
               ? "unavailable" : "failed",
           hlsl_emit_status_name(diagnostic.status), hlsl_emit_phase_name(diagnostic.phase),
           hlsl_emit_reason_name(diagnostic.reason), diagnostic.instruction_index,
           diagnostic.source_instruction_index, diagnostic.opcode,
           diagnostic.operand_index, source->len);
    if (emitted) {
        const bool map_valid = hlsl_expression_source_map_matches(&map, &program, source->buf);
        print_hash("reconstructed_domain_sha256", source->buf, source->len);
        printf("domain_quality=%s reasons=0x%x units=%zu incomplete=%zu residual=%zu "
               "unknown_provenance=%zu map_complete=%d map_count=%zu map_valid=%d\n",
               hlsl_source_quality_class_name(quality.classification), quality.reasons,
               quality.counts.inspected_units, quality.counts.incomplete_units,
               quality.counts.residual_total, quality.counts.unknown_provenance,
               map.complete, map.count, map_valid);
        HLSLExpressionSourceMap owned_map = {0};
        HLSLSourceQualityResult owned_quality = {0};
        HLSLEmitOptions owned_options = options;
        owned_options.expression_source_map = &owned_map;
        owned_options.source_quality = &owned_quality;
        const bool captured = hlsl_emit_with_stage_coverage(&program, &owned_source,
            NULL, NULL, &names, &owned_options, &coverage, &diagnostic);
        const bool coverage_valid = captured &&
            hlsl_stage_coverage_validate(&coverage, &owned_source);
        bool unchanged = captured && owned_source.len == source->len &&
            !memcmp(owned_source.buf, source->buf, source->len) &&
            hlsl_source_quality_results_equal(&owned_quality, &quality) &&
            owned_map.complete == map.complete && owned_map.count == map.count &&
            hlsl_expression_source_map_matches(&owned_map, &program, owned_source.buf);
        for (size_t index = 0; unchanged && index < map.count; ++index)
            unchanged = hlsl_expression_origins_equal(&map.origins[index], &owned_map.origins[index]);
        printf("domain_private_stage_capture=%d quality=%s units=%zu roots=%zu syntax=%zu "
               "obligations=0x%x source_and_classification_unchanged=%d "
               "original_target_receipt=not-supplied\n", coverage_valid,
               captured ? hlsl_source_quality_class_name(owned_quality.classification) : "unavailable",
               coverage.unit_count, coverage.root_count, coverage.syntax_count,
               coverage.obligations, unchanged);
        /* Isolated authored stubs remain the established triangle shape. The
         * paired route links the actual decoded domain/counts and appends both
         * generated stages without replacing their source. */
        HLSLDomainShape linked_shape;
        const bool wrapper_shape = linked_interface
            ? hlsl_domain_shape(program.tessellation.domain, &linked_shape) &&
                program.tessellation.input_control_point_count > 0u &&
                program.tessellation.input_control_point_count <= (unsigned)PROBE_LINKED_CONTROL_POINT_LIMIT
            : program.tessellation.domain == DXBC_TESSELLATOR_DOMAIN_TRIANGLE &&
                program.tessellation.input_control_point_count == 3u;
        accepted = map_valid && coverage_valid && unchanged && mutation &&
            wrapper_shape &&
            program.input_count == 1 && program.inputs[0].mask == 7 &&
            program.inputs[0].component_type == 3 && !program.inputs[0].system_value &&
            !strcmp(dxbc_signature_semantic_name(&program.inputs[0]), "POINTVALUE") &&
            program.output_count == 1 && program.outputs[0].mask == 15 &&
            program.outputs[0].system_value == 1;
        size_t matches = 0;
        for (size_t index = 0; accepted && index < coverage.root_count; ++index) {
            const HLSLStageOwnedRoot *root = &coverage.roots[index];
            if (root->owner.kind != HLSL_STAGE_ROOT_INSTRUCTION || root->instruction < 0 ||
                root->instruction >= program.instruction_count)
                continue;
            const USILInstruction *instruction = &program.instructions[root->instruction];
            if (instruction->opcode != USIL_OP_MOV || instruction->operand_count != 2 ||
                instruction->operands[0].type != OPERAND_TYPE_OUTPUT ||
                usil_operand_destination_lane_mask(&instruction->operands[0]) != 8)
                continue;
            const DXBCOperand *literal = &instruction->operands[1];
            const int component = literal->imm_value_count == 1 ? 0 :
                usil_operand_source_component(literal, 3);
            if (root->owner.source_instruction_index != instruction->source_instruction_index ||
                literal->type != OPERAND_TYPE_IMMEDIATE32 || component < 0 ||
                component >= literal->imm_value_count ||
                literal->imm_values[component] != UINT32_C(0x3f800000) ||
                !root->tree || root->tree->kind != AST_EXPR_LITERAL ||
                root->tree->u.literal.scalar_type != AST_SCALAR_FLOAT32 ||
                root->tree->u.literal.components != 1 ||
                root->tree->u.literal.val[0] != UINT32_C(0x3f800000) ||
                root->begin >= root->end || root->end > source->len) {
                accepted = false;
                break;
            }
            *mutation = (OwnedLiteralMutation){root->begin, root->end,
                root->tree->u.literal.val[0], true};
            ++matches;
            printf("domain_mutation_owner instruction=%d raw_instruction=%u "
                   "destination_lanes=8 begin=%zu end=%zu bits=0x%08" PRIx32 "\n",
                   root->instruction, root->owner.source_instruction_index,
                   root->begin, root->end, root->tree->u.literal.val[0]);
        }
        accepted = accepted && matches == 1;
        if (accepted && linked_interface)
            accepted = linked_interface_freeze(&program, linked_interface);
        printf("domain_%s_wrapper_shape_and_mutation_owned=%d\n",
               linked_interface ? "paired" : "isolated", accepted);
    } else {
        puts("domain_quality=unavailable domain_map=unavailable");
    }
done:
    if (!accepted)
        puts("domain_candidate_comparison=not-run domain_warm_mutation=not-run "
             "domain_warm_restore=not-run");
    if (!linked_interface)
        puts("linked_hull_domain_reconstruction=not-run linked_stage_certificate=not-run");
    hlsl_stage_coverage_dispose(&coverage);
    sb_free(&owned_source);
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&semantic);
    dxbc_document_free(&document);
    return accepted;
}

/* Print only bounded decoded facts for an actual explicit control-point phase.
 * Reuse the existing signature/operand printer; no source or target is exported. */
static bool print_hull_control_point_facts(const USILProgram *program) {
    const USILTessellationContract *contract = &program->tessellation;
    if (contract->phase_count > PROBE_DOMAIN_INSTRUCTION_LIMIT ||
        contract->phase_capacity < contract->phase_count ||
        (contract->phase_count && !contract->phases)) return false;
    for (size_t phase = 0; phase < contract->phase_count; ++phase) {
        const USILHullPhase *scope = &contract->phases[phase];
        if (scope->kind != DXBC_HULL_PHASE_CONTROL_POINT) continue;
        if (scope->first_instruction_index < 0 || scope->end_instruction_index < scope->first_instruction_index ||
            scope->end_instruction_index > program->instruction_count ||
            scope->end_instruction_index > program->instruction_alloc ||
            scope->end_instruction_index - scope->first_instruction_index > PROBE_DOMAIN_INSTRUCTION_LIMIT)
            return false;
        printf("hull_cp_phase index=%zu marker=%u first=%d end=%d input_points=%u output_points=%u temps=%u\n",
            phase, scope->marker_source_instruction_index, scope->first_instruction_index,
            scope->end_instruction_index, contract->input_control_point_count,
            contract->output_control_point_count, scope->temp_count);
        if (!print_domain_signature("hull-input", program->inputs, program->input_count) ||
            !print_domain_signature("hull-output", program->outputs, program->output_count)) return false;
        size_t remaining = PROBE_DOMAIN_OPERAND_LIMIT;
        for (int index = scope->first_instruction_index; index < scope->end_instruction_index; ++index) {
            const USILInstruction *owner = &program->instructions[index];
            printf("hull_cp_instruction index=%d raw_instruction=%u opcode=%u name=%s operands=%d shape_valid=%d\n",
                index, owner->source_instruction_index, (unsigned)owner->opcode,
                hlsl_emit_opcode_name(owner->opcode), owner->operand_count,
                usil_instruction_shape_valid(program, owner));
            if (owner->operand_count < 0 || owner->operand_count > DXBC_MAX_OPERANDS) return false;
            for (int operand = 0; operand < owner->operand_count; ++operand)
                if (!print_domain_operand(&owner->operands[operand], index, operand, 0, 0, &remaining)) return false;
        }
    }
    return true;
}

/* The source inverse consumes the complete target and, in the explicit scalar
 * calibration, a fixed controlled API layout. Neither authored source nor its
 * preprocessing contract enters this function. No player authority is inferred.
 */
static bool reconstruct_hull(const DXBCContainerView *target,
                             const SerializedProgramParameters *parameters,
                             StringBuilder *source, bool icb_fixture,
                             OwnedLiteralMutation *icb_mutation,
                             ProbeLinkedInterface *linked_interface,
                             OwnedLiteralMutation *maximum_mutation) {
    DXBCDocument document;
    dxbc_document_init(&document);
    DXBCContainer semantic = {0};
    DXBCStageContract contract;
    dxbc_stage_contract_init(&contract);
    USILProgram program = {0};
    bool accepted = false;
    if (!dxbc_document_parse(&document, target->data, target->size, NULL) ||
        !dxbc_document_decode_semantic(&document, &semantic) ||
        !dxbc_stage_contract_decode(&document, &semantic, &contract, NULL) ||
        !usil_translate_with_stage_contract(&program, &semantic, &contract) ||
        !print_hull_control_point_facts(&program))
        goto done;
    /* The isolated authored wrapper remains triangle-only. A paired wrapper
     * takes domain and patch extent from the actual copied stage interface. */
    HLSLDomainShape linked_shape;
    const bool wrapper_shape = linked_interface
        ? hlsl_domain_shape(program.tessellation.domain, &linked_shape) &&
            program.tessellation.input_control_point_count > 0u &&
            program.tessellation.input_control_point_count <= (unsigned)PROBE_LINKED_CONTROL_POINT_LIMIT &&
            program.tessellation.output_control_point_count == program.tessellation.input_control_point_count
        : program.tessellation.domain == DXBC_TESSELLATOR_DOMAIN_TRIANGLE &&
            program.tessellation.input_control_point_count == 3u &&
            program.tessellation.output_control_point_count == 3u;
    if (program.program_type != DXBC_PROGRAM_TYPE_HULL ||
        !wrapper_shape ||
        program.input_count != 1 || program.output_count != 1 ||
        program.inputs[0].mask != 7 || program.outputs[0].mask != 7)
        goto done;
    if (icb_fixture && (!icb_mutation || !program.icb_value_count ||
                        !usil_icb_declaration_is_valid(&program))) {
        fputs("Requested native ICB grammar was not produced.\n", stderr);
        goto done;
    }
    HLSLExpressionSourceMap map = {0};
    HLSLSourceQualityResult quality = {0};
    HLSLEmitDiagnostic diagnostic;
    HLSLEmitOptions options = HLSL_EMIT_HIGH_LEVEL_OPTIONS_INIT;
    options.expression_source_map = &map;
    options.source_quality = &quality;
    const HLSLEmitNames names = {.entry_point = "hull"};
    if (parameters || icb_fixture) {
        const char *kind = icb_fixture ? "icb" : "scalar";
        printf("%s_target phases=%zu cbuffers=%d icb_words=%d instructions=%d\n", kind,
               program.tessellation.phase_count, program.cbuffer_count,
               program.icb_value_count, program.instruction_count);
        for (size_t index = 0; index < program.tessellation.phase_count; ++index) {
            const USILHullPhase *phase = &program.tessellation.phases[index];
            printf("%s_phase=%zu kind=%u instances=%u first=%d end=%d\n",
                   kind, index, (unsigned)phase->kind, phase->instance_count,
                   phase->first_instruction_index, phase->end_instruction_index);
        }
        for (int index = 0; index < program.instruction_count; ++index) {
            const USILInstruction *instruction = &program.instructions[index];
            printf("%s_instruction=%d opcode=%u operands=%d destination_mask=%u\n",
                   kind, index, (unsigned)instruction->opcode, instruction->operand_count,
                   instruction->operand_count ? usil_operand_destination_lane_mask(
                       &instruction->operands[0]) : 0);
        }
        if (icb_fixture) {
            for (int word = 0; word < program.icb_value_count && word < HLSL_HULL_ICB_WORD_LIMIT; ++word)
                printf("icb_word=%d bits=0x%08" PRIx32 "\n", word, program.icb_values[word]);
            for (int index = 0; index < program.instruction_count && index < HLSL_HULL_ICB_CONSUMER_LIMIT; ++index) {
                const USILInstruction *instruction = &program.instructions[index];
                for (int operand = 1; operand < instruction->operand_count; ++operand) {
                    const DXBCOperand *source_operand = &instruction->operands[operand];
                    if (source_operand->type != OPERAND_TYPE_IMMEDIATE_CONSTANT_BUFFER) continue;
                    printf("icb_consumer instruction=%d operand=%d dimensions=%d base=%d "
                           "swizzle_mode=%u column=%u relative_type=%u\n", index, operand,
                           source_operand->register_index_dim, source_operand->register_index,
                           source_operand->swizzle_mode, source_operand->swizzle[0],
                           source_operand->rel_op0 ? (unsigned)source_operand->rel_op0->type : UINT32_MAX);
                }
            }
        }
    }
    if (!hlsl_emit_with_options_diagnostic(&program, source, parameters, NULL, &names,
                                           &options, &diagnostic)) {
        fprintf(stderr, "source status=%s phase=%s reason=%s instruction=%d\n",
                hlsl_emit_status_name(diagnostic.status),
                hlsl_emit_phase_name(diagnostic.phase),
                hlsl_emit_reason_name(diagnostic.reason),
                diagnostic.instruction_index);
        goto done;
    }
    const bool map_valid =
        hlsl_expression_source_map_matches(&map, &program, source->buf);
    size_t compiler_clamps = 0;
    for (size_t index = 0; index < map.count; ++index)
        if (map.origins[index].kind == HLSL_EXPRESSION_ORIGIN_HULL_FACTOR_CLAMP)
            ++compiler_clamps;
    const bool quality_observed = icb_fixture
        ? quality.classification == HLSL_SOURCE_QUALITY_MIXED &&
          quality.counts.incomplete_units == 1
        : quality.classification == HLSL_SOURCE_QUALITY_CLEAN &&
          !quality.counts.incomplete_units;
    accepted = quality_observed && !quality.counts.unknown_provenance && map_valid;
    printf("source scope=%s quality=%s map_valid=%d "
           "instructions=%d units=%zu compiler_clamps=%zu "
           "input_mask=%u input_rw=%u output_mask=%u output_rw=%u\n",
           icb_fixture ? "target-only-icb-hull-configuration-gap"
                       : parameters ? "controlled-scalar-API-calibration" : "target-only-hull",
           hlsl_source_quality_class_name(quality.classification), map_valid,
           program.instruction_count, quality.counts.inspected_units, compiler_clamps,
           program.inputs[0].mask, program.inputs[0].rw_mask,
           program.outputs[0].mask, program.outputs[0].rw_mask);
    StringBuilder owned_source;
    sb_init(&owned_source);
    HLSLStageCoverage coverage = {0};
    HLSLExpressionSourceMap owned_map = {0};
    HLSLSourceQualityResult owned_quality = {0};
    HLSLEmitOptions owned_options = options;
    owned_options.expression_source_map = &owned_map;
    owned_options.source_quality = &owned_quality;
    const bool captured = hlsl_emit_with_stage_coverage(&program, &owned_source,
        parameters, NULL, &names, &owned_options, &coverage, &diagnostic);
    const bool coverage_valid = captured &&
        hlsl_stage_coverage_validate(&coverage, &owned_source);
    bool unchanged = captured && owned_source.len == source->len &&
        !memcmp(owned_source.buf, source->buf, source->len) &&
        hlsl_source_quality_results_equal(&owned_quality, &quality) &&
        owned_map.complete == map.complete && owned_map.count == map.count &&
        hlsl_expression_source_map_matches(&owned_map, &program, owned_source.buf);
    for (size_t index = 0; unchanged && index < map.count; ++index)
        unchanged = hlsl_expression_origins_equal(&map.origins[index], &owned_map.origins[index]);
    printf("private_stage_capture=%d units=%zu roots=%zu syntax=%zu "
           "obligations=0x%x source_and_classification_unchanged=%d "
           "original_target_receipt=not-supplied\n",
           coverage_valid, coverage.unit_count, coverage.root_count,
           coverage.syntax_count, coverage.obligations, unchanged);
    accepted = accepted && coverage_valid && unchanged && coverage.unit_count == 3 &&
        (coverage.obligations & HLSL_STAGE_COVERAGE_BODY);
    if (icb_fixture) {
        const HLSLHullICBPlan *plan = &coverage.hull_icb.plan;
        const size_t root_index = coverage.hull_icb.literal_root_indices[0];
        accepted = accepted && plan->present && plan->row_count == 3 &&
            plan->consumer_count && root_index < coverage.root_count;
        if (accepted) {
            const HLSLStageOwnedRoot *literal = &coverage.roots[root_index];
            accepted = literal->begin < literal->end && literal->end <= source->len;
            if (accepted) {
                *icb_mutation = (OwnedLiteralMutation){literal->begin, literal->end,
                    plan->payload[plan->physical_column], true};
                printf("icb_target words=%zu rows=%zu column=%u consumers=%zu transports=%zu "
                       "declaration=%u token=0x%x block_words=%u configuration_gap=retained\n",
                       (size_t)plan->payload_count, (size_t)plan->row_count,
                       (unsigned)plan->physical_column,
                       (size_t)plan->consumer_count, (size_t)plan->transport_count,
                       plan->declaration_source_instruction_index, plan->declaration_token,
                       plan->declaration_word_count);
            }
        }
    }
    if (accepted && linked_interface) {
        accepted = maximum_mutation && linked_interface_freeze(&program, linked_interface) &&
            coverage.hull_contract.tessellation.has_max_tessellation_factor &&
            coverage.hull_contract.tessellation.max_tessellation_factor_bits == UINT32_C(0x42000000);
        size_t matches = 0;
        for (size_t index = 0; accepted && index < coverage.root_count; ++index) {
            const HLSLStageOwnedRoot *root = &coverage.roots[index];
            if (root->owner.kind != HLSL_STAGE_ROOT_HULL_MAXIMUM) continue;
            if (root->instruction != -1 || root->owner.phase_index != -1 ||
                root->owner.source_instruction_index !=
                    coverage.hull_contract.tessellation.max_tessellation_factor_source_instruction_index ||
                root->owner.value_bits != UINT32_C(0x42000000) ||
                !root->tree || root->tree->kind != AST_EXPR_LITERAL ||
                root->tree->u.literal.scalar_type != AST_SCALAR_FLOAT32 ||
                root->tree->u.literal.components != 1 ||
                root->tree->u.literal.val[0] != root->owner.value_bits ||
                root->source_unit_id != 2 || root->begin >= root->end || root->end > source->len) {
                accepted = false;
                break;
            }
            *maximum_mutation = (OwnedLiteralMutation){root->begin, root->end,
                root->owner.value_bits, true};
            ++matches;
            printf("hull_maximum_mutation_owner raw_instruction=%u begin=%zu end=%zu bits=0x%08" PRIx32 "\n",
                   root->owner.source_instruction_index, root->begin, root->end, root->owner.value_bits);
        }
        accepted = accepted && matches == 1;
    }
    hlsl_stage_coverage_dispose(&coverage);
    sb_free(&owned_source);
done:
    usil_free(&program);
    dxbc_stage_contract_free(&contract);
    dxbc_free(&semantic);
    dxbc_document_free(&document);
    return accepted;
}

static bool candidate_wrapper(const StringBuilder *stage,
                              StringBuilder *wrapper, const char *shader_name,
                              bool domain_fixture, const StringBuilder *paired_domain) {
    if (paired_domain && (domain_fixture || !sb_ok(stage) || !stage->buf ||
        !sb_ok(paired_domain) || !paired_domain->buf ||
        stage->len > PROBE_SOURCE_LIMIT || paired_domain->len > PROBE_SOURCE_LIMIT - stage->len))
        return false;
    sb_appendf(
        wrapper,
        "// SPDX-License-Identifier: GPL-3.0-only\n"
        "%sShader \"%s\"\n{\n"
        "    SubShader\n    {\n        Pass\n        {\n            "
        "HLSLPROGRAM\n"
        "#pragma target 5.0\n#pragma only_renderers d3d11\n#pragma vertex "
        "vert\n"
        "#pragma hull hull\n#pragma domain domain\n#pragma fragment frag\n%s\n",
        paired_domain ? "// Vertex and fragment are authored evaluation stubs.\n"
                      : "// Other stages are authored evaluation stubs.\n",
        shader_name, stage->buf);
    if (paired_domain) {
        sb_append_len(wrapper, paired_domain->buf, paired_domain->len);
        sb_append(wrapper,
        "\nHullPoint vert(float4 input : POSITION) {\n"
        "    HullPoint result = { input.xyz }; return result;\n}\n");
    } else if (domain_fixture) {
        sb_append(wrapper,
        "DomainPoint vert(float4 input : POSITION) {\n"
        "    DomainPoint result = { input.xyz }; return result;\n}\n"
        "DomainFactors ProbePatchFactors(InputPatch<DomainPoint, 3> patch,\n"
        "                                uint id : SV_PrimitiveID) {\n"
        "    DomainFactors result;\n"
        "    result.outer[0] = 3.0f; result.outer[1] = 3.0f; result.outer[2] = 3.0f;\n"
        "    result.inner = 4.0f; return result;\n}\n"
        "[domain(\"tri\")]\n[partitioning(\"integer\")]\n"
        "[outputtopology(\"triangle_cw\")]\n[outputcontrolpoints(3)]\n"
        "[patchconstantfunc(\"ProbePatchFactors\")]\n[maxtessfactor(32.0f)]\n"
        "DomainPoint hull(InputPatch<DomainPoint, 3> patch,\n"
        "                 uint index : SV_OutputControlPointID) { return patch[index]; }\n");
    } else {
        sb_append(wrapper,
        "HullPoint vert(float4 input : POSITION) {\n"
        "    HullPoint result; result.pointValue = input.xyz; return "
        "result;\n}\n"
        "[domain(\"tri\")]\n"
        "float4 domain(HullFactors factors, const OutputPatch<HullPoint, 3> "
        "patch,\n"
        "              float3 weights : SV_DomainLocation) : SV_POSITION {\n"
        "    float3 value = patch[0].pointValue * weights.x + "
        "patch[1].pointValue * weights.y\n"
        "                 + patch[2].pointValue * weights.z;\n    return "
        "float4(value, 1.0f);\n}\n");
    }
    sb_append(wrapper,
        "float4 frag() : SV_Target { return float4(0.25f, 0.5f, 0.75f, 1.0f); "
        "}\n"
        "ENDHLSL\n        }\n    }\n}\n");
    return sb_ok(wrapper) && (!paired_domain || wrapper->len <= PROBE_SOURCE_LIMIT);
}

static bool changed_factor_wrapper(const StringBuilder *hull,
                                   StringBuilder *wrapper, const char *shader_name,
                                   bool scalar_fixture, const OwnedLiteralMutation *icb_mutation,
                                   bool domain_fixture) {
    /* Match one owned factor assignment or use an independently captured literal.
     * A failed cold comparison remains a failure after this replay check. */
    if (!sb_ok(hull) || !hull->buf || hull->len > PROBE_SOURCE_LIMIT)
        return false;
    if (domain_fixture && !icb_mutation)
        return false;
    if (icb_mutation) {
        if (!icb_mutation->valid || icb_mutation->begin >= icb_mutation->end ||
            icb_mutation->end > hull->len) return false;
        if (domain_fixture && icb_mutation->original_bits != UINT32_C(0x3f800000))
            return false;
        const uint32_t changed_bits = domain_fixture ? UINT32_C(0x40000000)
            : icb_mutation->original_bits == UINT32_C(0x40200000)
            ? UINT32_C(0x40700000) : UINT32_C(0x40200000);
        ASTExpr *literal = ast_create_literal_bits(&changed_bits, 1, AST_SCALAR_FLOAT32);
        if (!literal) return false;
        StringBuilder mutated;
        sb_init(&mutated);
        sb_append_len(&mutated, hull->buf, icb_mutation->begin);
        ast_format_expr(literal, &mutated);
        sb_append_len(&mutated, hull->buf + icb_mutation->end, hull->len - icb_mutation->end);
        ast_free_expr(literal);
        const bool built = sb_ok(&mutated) && candidate_wrapper(&mutated, wrapper, shader_name,
                                                                domain_fixture, NULL);
        if (built) {
            puts(domain_fixture
                ? "warm_mutation owned_domain_w_literal_span=1 classification=not-promoted"
                : "warm_mutation owned_icb_literal_span=1 classification=not-promoted");
            print_hash(domain_fixture ? "mutated_domain_sha256" : "mutated_hull_sha256",
                       mutated.buf, mutated.len);
        }
        sb_free(&mutated);
        return built;
    }
    const char *original = "factors.outer[factorIndex] = 3.0f;";
    const char *changed = "factors.outer[factorIndex] = 5.0f;";
    if (scalar_fixture) {
        original = "factors.outer[factorIndex] = (_Factor);";
        changed = "factors.outer[factorIndex] = (_Factor * 2.0f);";
        if (!strstr(hull->buf, original)) {
            original = "factors.outer[factorIndex] = min((_Factor), 32.0f);";
            changed = "factors.outer[factorIndex] = min((_Factor * 2.0f), 32.0f);";
        }
    }
    const size_t original_length = strlen(original);
    const char *match = strstr(hull->buf, original);
    if (!match || strstr(match + original_length, original))
        return false;
    StringBuilder mutated;
    sb_init(&mutated);
    sb_append_len(&mutated, hull->buf, (size_t)(match - hull->buf));
    sb_append(&mutated, changed);
    sb_append(&mutated, match + original_length);
    const bool built = sb_ok(&mutated) && candidate_wrapper(&mutated, wrapper, shader_name, false, NULL);
    if (built) {
        printf("warm_mutation matched_owned_inverse_occurrences=1 scalar_fixture=%d\n",
               scalar_fixture);
        print_hash("mutated_hull_sha256", mutated.buf, mutated.len);
    }
    sb_free(&mutated);
    return built;
}

static bool static_factor_calibration(const StringBuilder *hull,
                                      StringBuilder *wrapper,
                                      const char *shader_name) {
    /* A controlled compiler experiment, not an inverse-source lift. Keep the
     * normal candidate's comparison and provenance unchanged. */
    const char *loop =
        "    for (uint factorIndex = 0; factorIndex < 3; ++factorIndex) {\n"
        "        factors.outer[factorIndex] = (_Factor);\n"
        "    }\n";
    const char *assignments =
        "    factors.outer[0] = (_Factor);\n"
        "    factors.outer[1] = (_Factor);\n"
        "    factors.outer[2] = (_Factor);\n";
    if (!sb_ok(hull) || !hull->buf || hull->len > PROBE_SOURCE_LIMIT)
        return false;
    const char *match = strstr(hull->buf, loop);
    if (!match || strstr(match + strlen(loop), loop)) return false;
    StringBuilder calibration;
    sb_init(&calibration);
    sb_append_len(&calibration, hull->buf, (size_t)(match - hull->buf));
    sb_append(&calibration, assignments);
    sb_append(&calibration, match + strlen(loop));
    const bool built = sb_ok(&calibration) &&
        candidate_wrapper(&calibration, wrapper, shader_name, false, NULL);
    if (built) {
        puts("source_shape_calibration=three-authored-static-assignments "
             "inverse_source_map=not-retained quality=not-classified");
        print_hash("calibration_hull_sha256", calibration.buf, calibration.len);
    }
    sb_free(&calibration);
    return built;
}

static bool explicit_packoffset_calibration(const StringBuilder *hull,
                                          StringBuilder *calibration) {
    /* This one controlled declaration counterexample is independent of the
     * static-factor experiment and never changes the ordinary inverse. */
    const char *declaration = "float _Factor;";
    if (!sb_ok(hull) || !hull->buf || hull->len > PROBE_SOURCE_LIMIT ||
        !sb_ok(calibration) || calibration->len) return false;
    const char *match = strstr(hull->buf, declaration);
    if (!match || strstr(match + strlen(declaration), declaration)) return false;
    sb_append_len(calibration, hull->buf, (size_t)(match - hull->buf));
    sb_append(calibration, "float _Factor : packoffset(c0);");
    sb_append(calibration, match + strlen(declaration));
    if (!sb_ok(calibration)) return false;
    puts("source_shape_calibration=add-only-scalar-packoffset "
         "inverse_source_map=not-retained quality=not-classified");
    print_hash("calibration_hull_sha256", calibration->buf, calibration->len);
    return true;
}

static bool inner_factor_brace_calibration(const StringBuilder *hull,
                                          StringBuilder *calibration) {
    /* Start from the untouched inverse, retaining its cbuffer declaration,
     * outer-factor loop and every other scope and identifier. */
    const char *block =
        "    {\n"
        "        factors.inner = (_Factor);\n"
        "    }\n";
    if (!sb_ok(hull) || !hull->buf || hull->len > PROBE_SOURCE_LIMIT ||
        !sb_ok(calibration) || calibration->len) return false;
    const char *match = strstr(hull->buf, block);
    if (!match || strstr(match + strlen(block), block)) return false;
    sb_append_len(calibration, hull->buf, (size_t)(match - hull->buf));
    sb_append(calibration, "    factors.inner = (_Factor);\n");
    sb_append(calibration, match + strlen(block));
    if (!sb_ok(calibration)) return false;
    puts("source_shape_calibration=omit-only-singleton-inner-factor-brace "
         "inverse_source_map=not-retained quality=not-classified");
    print_hash("calibration_hull_sha256", calibration->buf, calibration->len);
    return true;
}

static bool string_arrays_equal(char *const *left, int left_count,
                                char *const *right, int right_count) {
    if (left_count != right_count || left_count < 0 ||
        (left_count && (!left || !right)))
        return false;
    for (int index = 0; index < left_count; ++index)
        if (!left[index] || !right[index] || strcmp(left[index], right[index]))
            return false;
    return true;
}

static bool keyword_sets_equal(const SnippetKeywordVariantSet *left,
                               const SnippetKeywordVariantSet *right) {
    return left->present == right->present &&
           string_arrays_equal(left->combinations, left->combination_count,
                               right->combinations, right->combination_count);
}

static bool keyword_contracts_equal(const SnippetCompileContract *left,
                                    const SnippetCompileContract *right) {
    if (!string_arrays_equal(left->non_stripped_user_keywords,
                             left->non_stripped_user_keyword_count,
                             right->non_stripped_user_keywords,
                             right->non_stripped_user_keyword_count) ||
        !string_arrays_equal(
            left->builtin_keywords, left->builtin_keyword_count,
            right->builtin_keywords, right->builtin_keyword_count) ||
        left->program_keyword_variant_count !=
            right->program_keyword_variant_count ||
        left->conditional_requirement_count !=
            right->conditional_requirement_count)
        return false;
    for (int index = 0; index < left->program_keyword_variant_count; ++index) {
        const SnippetProgramKeywordVariants *x =
            &left->program_keyword_variants[index];
        const SnippetProgramKeywordVariants *y =
            &right->program_keyword_variants[index];
        if (x->compiler_program != y->compiler_program ||
            !keyword_sets_equal(&x->user_global, &y->user_global) ||
            !keyword_sets_equal(&x->user_local, &y->user_local) ||
            !keyword_sets_equal(&x->builtin, &y->builtin))
            return false;
    }
    for (int index = 0; index < left->conditional_requirement_count; ++index) {
        const ConditionalShaderRequirement *x =
            &left->conditional_requirements[index];
        const ConditionalShaderRequirement *y =
            &right->conditional_requirements[index];
        if (x->requirements != y->requirements ||
            strcmp(x->keyword, y->keyword))
            return false;
    }
    return true;
}

static bool
selected_controls_equal(const UnityCompilerSnippetCompileRequest *left,
                        const UnityCompilerSnippetCompileRequest *right) {
    const SnippetCompileContract *x = left->contract, *y = right->contract;
    /* These are measured selected wire controls. Both complete actual contracts
     * remain canonicalized independently; differing source hashes/start lines
     * are reported, never rewritten to assert whole request equivalence. */
    return left->compiler_flags == right->compiler_flags &&
           left->requirements == right->requirements &&
           left->program_mask == right->program_mask &&
           left->build_platform == right->build_platform &&
           left->platform == right->platform &&
           left->shader_type == right->shader_type &&
           x->compilation_flags == y->compilation_flags &&
           x->language == y->language && x->platforms == y->platforms &&
           x->quality_variants == y->quality_variants &&
           x->use_dxc_apis == y->use_dxc_apis &&
           x->never_use_dxc_apis == y->never_use_dxc_apis &&
           keyword_contracts_equal(x, y);
}

static bool
compiler_environment_equal(const UnityCompilerToolchainProvenance *left,
                           const UnityCompilerToolchainProvenance *right) {
    return !memcmp(left->compiler_fingerprint, right->compiler_fingerprint,
                   32) &&
           !memcmp(left->environment_fingerprint,
                   right->environment_fingerprint, 32);
}

static bool mutate_owned_literal(const StringBuilder *source,
                                 const OwnedLiteralMutation *mutation,
                                 uint32_t changed_bits, StringBuilder *changed) {
    if (!source || !sb_ok(source) || !source->buf || source->len > PROBE_SOURCE_LIMIT ||
        !mutation || !mutation->valid || mutation->begin >= mutation->end ||
        mutation->end > source->len || !changed || !sb_ok(changed) || changed->len ||
        changed_bits == mutation->original_bits) return false;
    ASTExpr *original = ast_create_literal_bits(&mutation->original_bits, 1, AST_SCALAR_FLOAT32);
    ASTExpr *replacement = ast_create_literal_bits(&changed_bits, 1, AST_SCALAR_FLOAT32);
    StringBuilder formatted;
    sb_init(&formatted);
    if (original) ast_format_expr(original, &formatted);
    const bool bound = original && replacement && sb_ok(&formatted) &&
        formatted.len == mutation->end - mutation->begin &&
        !memcmp(formatted.buf, source->buf + mutation->begin, formatted.len);
    if (bound) {
        sb_append_len(changed, source->buf, mutation->begin);
        ast_format_expr(replacement, changed);
        sb_append_len(changed, source->buf + mutation->end, source->len - mutation->end);
    }
    ast_free_expr(original);
    ast_free_expr(replacement);
    sb_free(&formatted);
    return bound && sb_ok(changed) && changed->len <= PROBE_SOURCE_LIMIT;
}

/* Each pair compiles exactly the same actual source for two selected stages.
 * Responses own their contracts/containers until all comparisons finish. */
static bool compile_linked_pair(UnityCompilerChannel *channel, const char *role,
    const StringBuilder *source, const char *directory, const char *shader_name,
    uint32_t valid_apis, bool scalar_fixture,
    UnityCompilerPreprocessResponse preprocessing[PROBE_LINKED_STAGE_COUNT],
    UnityCompilerSnippetCompileRequest requests[PROBE_LINKED_STAGE_COUNT],
    UnityCompilerBinaryResponse compiled[PROBE_LINKED_STAGE_COUNT],
    UnityCompilerToolchainProvenance provenance[PROBE_LINKED_STAGE_COUNT],
    DXBCContainerView containers[PROBE_LINKED_STAGE_COUNT]) {
    const UnityCompilerProgramStage stages[] = {
        UNITY_COMPILER_PROGRAM_HULL, UNITY_COMPILER_PROGRAM_DOMAIN};
    const char *const names[] = {"hull", "domain"};
    if (!source || !sb_ok(source) || !source->buf || source->len > PROBE_SOURCE_LIMIT)
        return false;
    for (unsigned stage = 0; stage < (unsigned)PROBE_LINKED_STAGE_COUNT; ++stage) {
        printf("paired_request phase=%s stage=%s\n", role, names[stage]);
        if (!compile_selected(channel, role, source->buf, directory, shader_name,
            valid_apis, stages[stage], true, &preprocessing[stage], &requests[stage],
            &compiled[stage], &provenance[stage]) ||
            !dxbc_container_view_first(compiled[stage].data, compiled[stage].size,
                &containers[stage]) ||
            (stage == 0 && scalar_fixture && !scalar_fixture_reflection(&compiled[stage])))
            return false;
        print_hash(stage ? "paired_domain_complete_dxbc_sha256"
                         : "paired_hull_complete_dxbc_sha256",
                   containers[stage].data, containers[stage].size);
    }
    return true;
}

static int run_linked_fixture(char *const argv[], const char *shader_name,
    bool scalar_fixture, bool icb_fixture, const SerializedProgramParameters *parameters) {
    CommonFileBytes authored = {0};
    UnityCompilerChannel channel = {.socket_fd = -1};
    UnityCompilerPreprocessResponse preprocessing[PROBE_LINKED_COMPILE_SLOTS];
    UnityCompilerSnippetCompileRequest requests[PROBE_LINKED_COMPILE_SLOTS] = {0};
    UnityCompilerBinaryResponse compiled[PROBE_LINKED_COMPILE_SLOTS];
    UnityCompilerToolchainProvenance provenance[PROBE_LINKED_COMPILE_SLOTS];
    DXBCContainerView containers[PROBE_LINKED_COMPILE_SLOTS] = {0};
    ProbeLinkedInterface interfaces[PROBE_LINKED_STAGE_COUNT] = {0};
    OwnedLiteralMutation maximum_mutation = {0}, domain_mutation = {0}, icb_mutation = {0};
    StringBuilder source, hull, domain, wrapper, changed, changed_wrapper;
    sb_init(&source);
    sb_init(&hull);
    sb_init(&domain);
    sb_init(&wrapper);
    sb_init(&changed);
    sb_init(&changed_wrapper);
    for (unsigned slot = 0; slot < (unsigned)PROBE_LINKED_COMPILE_SLOTS; ++slot) {
        unity_compiler_preprocess_response_init(&preprocessing[slot]);
        unity_compiler_binary_response_init(&compiled[slot]);
    }
    char directory[PROBE_DIRECTORY_LIMIT];
    UnityCompilerSessionCapabilities capabilities, cold_capabilities;
    uint32_t valid_apis = 0, cold_valid_apis = 0;
    bool reconstructed = false, cold_exact = false;
    unsigned warm_cycles = 0;
    int result = 1;
    puts("scope=selected-native-paired-hull-domain authored_stubs=vertex,fragment "
         "editor=not-run import=not-run semantic_certificate=not-run native_D3D11=not-run "
         "linked_stage_certificate=not-run exported_source=none exported_binary=none");
    printf("metadata_authority=%s player_metadata=not-supplied compile_response_limit=%d\n",
           scalar_fixture ? "controlled-API-fixture" : "none-required", PROBE_LINKED_COMPILE_SLOTS);
    if (common_file_read_regular_terminated(argv[1], PROBE_SOURCE_LIMIT, &authored) != COMMON_FILE_OK ||
        !authored.data || memchr(authored.data, 0, authored.size) ||
        !source_directory(argv[1], directory)) goto done;
    sb_append_len(&source, (char *)authored.data, authored.size);
    print_hash("paired_authored_source_sha256", authored.data, authored.size);
    if (!sb_ok(&source) || !unity_compiler_start_lazy(&channel, argv[2],
            !strcmp(argv[3], "-") ? NULL : argv[3]) ||
        !unity_compiler_capture_session_capabilities(&channel, &capabilities) ||
        !unity_compiler_session_capabilities_valid_apis(&capabilities, &valid_apis) ||
        !(valid_apis & (UINT32_C(1) << 4)) ||
        !unity_compiler_set_expected_valid_apis(&channel, valid_apis) ||
        !compile_linked_pair(&channel, "authored-target", &source, directory, shader_name,
            valid_apis, scalar_fixture, &preprocessing[0], &requests[0], &compiled[0],
            &provenance[0], &containers[0])) goto done;
    if (!reconstruct_hull(&containers[0], scalar_fixture ? parameters : NULL, &hull,
            icb_fixture, icb_fixture ? &icb_mutation : NULL, &interfaces[0], &maximum_mutation) ||
        !inspect_domain(&containers[1], &domain, &domain_mutation, &interfaces[1]) ||
        !linked_interfaces_match(&interfaces[0], &interfaces[1]) ||
        !candidate_wrapper(&hull, &wrapper, shader_name, false, &domain)) goto done;
    reconstructed = true;
    print_hash("paired_reconstructed_hull_sha256", hull.buf, hull.len);
    print_hash("paired_reconstructed_domain_sha256", domain.buf, domain.len);
    print_hash("paired_candidate_source_sha256", wrapper.buf, wrapper.len);
    HLSLDomainShape linked_shape;
    if (!hlsl_domain_shape(interfaces[0].domain, &linked_shape)) goto done;
    printf("paired_interface_match=1 point_semantic=POINTVALUE point_components=3 "
         "hull_input_rw=7 hull_output_rw=8 domain_input_rw=7 hull_patch_rw=14 domain_patch_rw=0 "
         "control_points=%u generated_stage_text_unchanged=1 distinct_generated_types=1 "
         "source_quality=not-promoted domain=%s coordinates=%u outer_factors=%u inner_factors=%u "
         "factor_order=%s\n", interfaces[0].output_control_points, linked_shape.attribute,
         (unsigned)linked_shape.coordinate_count, (unsigned)linked_shape.outer_count,
         (unsigned)linked_shape.inner_count, interfaces[0].inner_first ? "inner-first" : "outer-first");
    /* Both actual target containers and contracts outlive the original process. */
    unity_compiler_shutdown(&channel);
    channel = (UnityCompilerChannel){.socket_fd = -1};
    if (!unity_compiler_start_lazy(&channel, argv[2], !strcmp(argv[3], "-") ? NULL : argv[3]) ||
        !unity_compiler_capture_session_capabilities(&channel, &cold_capabilities) ||
        !unity_compiler_session_capabilities_valid_apis(&cold_capabilities, &cold_valid_apis) ||
        cold_valid_apis != valid_apis ||
        !unity_compiler_session_capabilities_equal(&capabilities, &cold_capabilities) ||
        !unity_compiler_set_expected_valid_apis(&channel, valid_apis) ||
        !compile_linked_pair(&channel, "cold-generated-pair", &wrapper, directory, shader_name,
            valid_apis, scalar_fixture, &preprocessing[2], &requests[2], &compiled[2],
            &provenance[2], &containers[2])) goto done;
    const pid_t cold_process = channel.process_id;
    if (!cold_process) goto done;
    cold_exact = true;
    for (unsigned stage = 0; stage < (unsigned)PROBE_LINKED_STAGE_COUNT; ++stage) {
        DXBCCompareResult comparison;
        const DXBCCompareStatus status = dxbc_compare_exact(containers[stage].data,
            containers[stage].size, containers[2 + stage].data, containers[2 + stage].size, &comparison);
        const bool controls = selected_controls_equal(&requests[stage], &requests[2 + stage]);
        const bool environment = compiler_environment_equal(&provenance[stage], &provenance[2 + stage]);
        printf("paired_cold stage=%s complete_comparison=%s expected_bytes=%zu actual_bytes=%zu "
               "selected_controls_equal=%d compiler_environment_equal=%d chunk=%u instruction=%u token=%u\n",
               stage ? "domain" : "hull", dxbc_compare_status_name(status),
               containers[stage].size, containers[2 + stage].size, controls, environment,
               comparison.chunk_index, comparison.instruction_index, comparison.token_index);
        cold_exact = cold_exact && status == DXBC_COMPARE_EQUAL && controls && environment;
    }
    if (!cold_exact) goto done;
    puts("paired_cold_exact=1 process_count=2 candidate_cold=1 session_capabilities_identical=1");
    /* Independent source changes: maximum32->16, then W1->2. The unchanged
     * sibling is compiled from the same joint source and must remain exact. */
    for (unsigned mutation_stage = 0; mutation_stage < (unsigned)PROBE_LINKED_STAGE_COUNT; ++mutation_stage) {
        const unsigned mutation_slot = 4 + mutation_stage * 4;
        const unsigned restore_slot = mutation_slot + 2;
        const StringBuilder *original = mutation_stage ? &domain : &hull;
        const OwnedLiteralMutation *mutation = mutation_stage ? &domain_mutation : &maximum_mutation;
        const uint32_t changed_bits = mutation_stage ? UINT32_C(0x40000000) : UINT32_C(0x41800000);
        if (mutation->original_bits != (mutation_stage ? UINT32_C(0x3f800000) : UINT32_C(0x42000000)) ||
            !mutate_owned_literal(original, mutation, changed_bits, &changed) ||
            !candidate_wrapper(mutation_stage ? &hull : &changed, &changed_wrapper, shader_name,
                false, mutation_stage ? &changed : &domain)) goto done;
        print_hash("paired_mutated_source_sha256", changed_wrapper.buf, changed_wrapper.len);
        if (!compile_linked_pair(&channel, mutation_stage ? "warm-domain-w-mutated" : "warm-hull-maximum-mutated",
            &changed_wrapper, directory, shader_name, valid_apis, scalar_fixture,
            &preprocessing[mutation_slot], &requests[mutation_slot], &compiled[mutation_slot],
            &provenance[mutation_slot], &containers[mutation_slot])) goto done;
        for (unsigned stage = 0; stage < (unsigned)PROBE_LINKED_STAGE_COUNT; ++stage) {
            DXBCCompareResult comparison;
            const unsigned slot = mutation_slot + stage, cold_slot = 2 + stage;
            const DXBCCompareStatus status = dxbc_compare_exact(containers[stage].data,
                containers[stage].size, containers[slot].data, containers[slot].size, &comparison);
            const bool differs = status != DXBC_COMPARE_EQUAL && status != DXBC_COMPARE_INVALID_ARGUMENT &&
                status != DXBC_COMPARE_EXPECTED_INVALID && status != DXBC_COMPARE_ACTUAL_INVALID;
            const bool authority = selected_controls_equal(&requests[cold_slot], &requests[slot]) &&
                compiler_environment_equal(&provenance[cold_slot], &provenance[slot]) &&
                provenance[cold_slot].source_authority_revision == provenance[slot].source_authority_revision &&
                cold_process == channel.process_id;
            printf("paired_warm_mutation changed_stage=%s compiled_stage=%s complete_comparison=%s "
                   "expected_relation=%s authority_equal=%d same_process=%d\n",
                   mutation_stage ? "domain" : "hull", stage ? "domain" : "hull",
                   dxbc_compare_status_name(status), stage == mutation_stage ? "different" : "exact-sibling",
                   authority, cold_process == channel.process_id);
            if (!authority || (stage == mutation_stage ? !differs : status != DXBC_COMPARE_EQUAL)) goto done;
        }
        if (!compile_linked_pair(&channel, mutation_stage ? "warm-domain-original-restored" : "warm-hull-original-restored",
            &wrapper, directory, shader_name, valid_apis, scalar_fixture,
            &preprocessing[restore_slot], &requests[restore_slot], &compiled[restore_slot],
            &provenance[restore_slot], &containers[restore_slot])) goto done;
        for (unsigned stage = 0; stage < (unsigned)PROBE_LINKED_STAGE_COUNT; ++stage) {
            DXBCCompareResult comparison;
            const unsigned slot = restore_slot + stage, cold_slot = 2 + stage;
            const DXBCCompareStatus status = dxbc_compare_exact(containers[stage].data,
                containers[stage].size, containers[slot].data, containers[slot].size, &comparison);
            const bool identity = !memcmp(compiled[cold_slot].request_digest, compiled[slot].request_digest, 32) &&
                !memcmp(compiled[cold_slot].controls_digest, compiled[slot].controls_digest, 32);
            const bool authority = selected_controls_equal(&requests[cold_slot], &requests[slot]) &&
                compiler_environment_equal(&provenance[cold_slot], &provenance[slot]) &&
                provenance[cold_slot].source_authority_revision == provenance[slot].source_authority_revision &&
                cold_process == channel.process_id;
            printf("paired_warm_restore changed_stage=%s compiled_stage=%s reference=original-target "
                   "complete_comparison=%s canonical_identity_equal=%d authority_equal=%d same_process=%d\n",
                   mutation_stage ? "domain" : "hull", stage ? "domain" : "hull",
                   dxbc_compare_status_name(status), identity, authority, cold_process == channel.process_id);
            if (status != DXBC_COMPARE_EQUAL || !identity || !authority) goto done;
        }
        ++warm_cycles;
        sb_free(&changed);
        sb_init(&changed);
        sb_free(&changed_wrapper);
        sb_init(&changed_wrapper);
    }
    result = 0;
done:
    printf("paired_generated_sources=%s paired_cold_comparison=%s paired_warm_cycles=%u paired_warm_comparison=%s "
           "paired_source_native_stage_exact=%d linked_stage_certificate=not-run "
           "editor=not-run import=not-run semantic_certificate=not-run native_D3D11=not-run\n",
           reconstructed ? "complete" : "unavailable-or-failed",
           cold_exact ? "exact" : "not-qualified", warm_cycles,
           !cold_exact ? "not-run" : warm_cycles == 2 ? "qualified" : "not-qualified", !result);
    for (unsigned slot = 0; slot < (unsigned)PROBE_LINKED_COMPILE_SLOTS; ++slot) {
        unity_compiler_binary_response_free(&compiled[slot]);
        unity_compiler_preprocess_response_free(&preprocessing[slot]);
    }
    unity_compiler_shutdown(&channel);
    common_file_bytes_dispose(&authored);
    sb_free(&source);
    sb_free(&hull);
    sb_free(&domain);
    sb_free(&wrapper);
    sb_free(&changed);
    sb_free(&changed_wrapper);
    return result;
}

static void usage(const char *name) {
    fprintf(
        stderr,
        "usage: %s SOURCE.shader PROJECT_ROOT INCLUDES_DIR [--icb-fixture | "
        "--scalar-fixture [--static-factor-calibration | --explicit-packoffset-calibration | "
        "--inner-factor-brace-calibration]] [--domain-fixture | --linked-fixture | --structured-fixture | --structured-vertex-fixture | --packed-output-vertex-fixture | --inactive-input-fixture | --sampled-fragment-fixture | --scalar-global-fixture | --global-fields-fixture]\n"
        "Use '-' for no additional includes. Selected-native isolated stage comparison "
        "only; no source or binary files exported.\n"
        "--scalar-fixture supplies a controlled FactorInputs/_Factor API layout,\n"
        "validated against native reflection; no player metadata authority.\n"
        "--icb-fixture requires an actual parsed scalar table; its configuration "
        "gap remains MIXED.\n"
        "--domain-fixture instead compiles the supplied fixture's actual DOMAIN "
        "target, prints bounded decoded facts, and attempts the high-level inverse. "
        "Generated source is compared in a separate cold process; an exact result "
        "enables an owned W-literal mutation and exact warm restoration. "
        "It prints no source and grants no linked HULL/DOMAIN certificate. "
        "It cannot be combined with a HULL source calibration.\n"
        "--linked-fixture reconstructs the actual HULL and DOMAIN targets together; "
        "only vertex/fragment are authored stubs. Typed triangle/quad/isoline FLOAT3 interfaces "
        "must match. Both cold full-container comparisons must be exact before "
        "independent owned maximum/W mutations and exact sibling/restoration checks. "
        "This summary-only experiment grants no runtime or semantic certificate "
        "and cannot be combined with a source calibration.\n"
        "--structured-fixture reconstructs the actual FLOAT3 fragment target. "
        "Only vertex is an authored stub; --structured-vertex-fixture instead "
        "reconstructs vertex with a fragment stub. An exact cold comparison enables a "
        "decoded broadcast literal change, followed by exact original-target "
        "warm restoration. It cannot be combined with other fixture options.\n"
        "--packed-output-vertex-fixture uses the same isolated vertex comparison, "
        "requiring actual FLOAT32 SV_POSITION plus TEXCOORD0.xy/TEXCOORD1.zw "
        "sharing one output register. It selects exactly one decoded MUL "
        "broadcast 0.375 literal with whole-field demand for the warm change to 3.0. "
        "A whole-pair MUL is separately labeled as a boundary observation. "
        "Unavailable shapes never receive substitute source or target bytes.\n"
        "--inactive-input-fixture reconstructs a constant or identity-color fragment "
        "with unread typed/packed signature fields. Cold exact comparison enables "
        "an actual MOV literal or active input interpolation change and exact warm restoration.\n"
        "--sampled-fragment-fixture uses actual native texture-binding callbacks and "
        "the decoded sampled fragment. Its warm change owns a level, selection color, or active input interpolation.\n"
        "--scalar-global-fixture projects one actual native F32 scalar and a full CB shell. "
        "It reuses the packed vertex flow, a decoded MAD 0.5 literal, and a CB-only COMPATIBLE "
        "reflection certificate; declared-variable count and input bindings remain uncertified.\n"
        "--global-fields-fixture uses the same CB certificate and cold/warm flow for two or three "
        "actual scalar/float4 fields. Its counterexample changes the decoded temporary ADD literal.\n"
        "Static-factor calibration is a separate cold compiler experiment; it "
        "does not repair the normal inverse-source comparison.\n"
        "Explicit-packoffset and inner-factor-brace calibrations each change only one "
        "fragment of the original inverse in an independent cold process; warm "
        "mutation/restoration runs only after their exact cold match.\n",
        name);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage(argv[0]);
        return 0;
    }
    const bool sampled_fragment_fixture = argc == 5 && !strcmp(argv[4], "--sampled-fragment-fixture");
    const bool inactive_input_fixture = argc == 5 && !strcmp(argv[4], "--inactive-input-fixture");
    const bool global_fields_fixture = argc == 5 && !strcmp(argv[4], "--global-fields-fixture");
    const bool scalar_globals_fixture = global_fields_fixture ||
        (argc == 5 && !strcmp(argv[4], "--scalar-global-fixture"));
    const bool packed_output_vertex_fixture = scalar_globals_fixture ||
        (argc == 5 && !strcmp(argv[4], "--packed-output-vertex-fixture"));
    const bool structured_vertex_fixture = packed_output_vertex_fixture ||
        (argc == 5 && !strcmp(argv[4], "--structured-vertex-fixture"));
    const bool structured_fixture = sampled_fragment_fixture || inactive_input_fixture || structured_vertex_fixture ||
        (argc == 5 && !strcmp(argv[4], "--structured-fixture"));
    const bool scalar_fixture = argc >= 5 && !strcmp(argv[4], "--scalar-fixture");
    const bool icb_fixture = argc >= 5 && !strcmp(argv[4], "--icb-fixture");
    const bool domain_fixture =
        (argc == 5 && !strcmp(argv[4], "--domain-fixture")) ||
        (argc == 6 && (scalar_fixture || icb_fixture) &&
         !strcmp(argv[5], "--domain-fixture"));
    const bool linked_fixture =
        (argc == 5 && !strcmp(argv[4], "--linked-fixture")) ||
        (argc == 6 && (scalar_fixture || icb_fixture) &&
         !strcmp(argv[5], "--linked-fixture"));
    const bool calibrate_static_factors = argc == 6 && scalar_fixture &&
        !strcmp(argv[5], "--static-factor-calibration");
    const bool calibrate_explicit_packoffset = argc == 6 && scalar_fixture &&
        !strcmp(argv[5], "--explicit-packoffset-calibration");
    const bool calibrate_inner_factor_brace = argc == 6 && scalar_fixture &&
        !strcmp(argv[5], "--inner-factor-brace-calibration");
    const bool calibrate_source_shape = calibrate_static_factors ||
        calibrate_explicit_packoffset || calibrate_inner_factor_brace;
    if (argc != 4 && !domain_fixture && !linked_fixture && !structured_fixture && !(icb_fixture && argc == 5) &&
        !(scalar_fixture && (argc == 5 || calibrate_source_shape))) {
        usage(argv[0]);
        return 2;
    }
    CommonFileBytes authored = {0};
    const char *shader_name = scalar_globals_fixture ? "Fixture/HighLevel/SparseGlobals" : sampled_fragment_fixture ? "Fixture/HighLevel/SampledFloatTexture" :
        inactive_input_fixture ? "Fixture/HighLevel/InactiveFragmentInputs" :
        packed_output_vertex_fixture ? "Fixture/HighLevel/PackedFloat2VertexOutput" :
        structured_vertex_fixture ? "Fixture/HighLevel/StructuredFloat3VertexBranch" :
        structured_fixture ? "Fixture/HighLevel/StructuredFloat3Branch" : scalar_fixture ? "Fixture/HighLevel/HullFloat3ScalarCBuffer"
        : icb_fixture ? "Fixture/HighLevel/HullFloat3ICB" : default_shader_name;
    OwnedLiteralMutation icb_mutation = {0};
    OwnedLiteralMutation domain_mutation = {0};
    ProbeDecodedLiteral structured_literal = {0};
    const UnityCompilerProgramStage selected_stage = structured_vertex_fixture ? UNITY_COMPILER_PROGRAM_VERTEX :
        structured_fixture ? UNITY_COMPILER_PROGRAM_FRAGMENT :
        domain_fixture ? UNITY_COMPILER_PROGRAM_DOMAIN : UNITY_COMPILER_PROGRAM_HULL;
    const bool summary_only = domain_fixture || structured_fixture;
    SerializedVariable field = {.name = "_Factor", .layout = {0, 0, 0, 1, 0, 0}};
    SerializedConstantBuffer buffer = {.name = "FactorInputs", .size = 16,
        .role = SERIALIZED_CBUFFER_NAMED, .variables = &field, .var_count = 1};
    SerializedResourceParam binding = {.name = "FactorInputs",
        .bind_type = SERIALIZED_RESOURCE_CONSTANT_BUFFER, .array_size = 1};
    SerializedProgramParameters parameters = {.constant_buffers = &buffer,
        .cb_count = 1, .resources = &binding, .res_count = 1};
    if (linked_fixture)
        return run_linked_fixture(argv, shader_name, scalar_fixture, icb_fixture, &parameters);
    SerializedProgramParameters native_parameters;
    serialized_program_parameters_init(&native_parameters);
    UnityCompilerChannel channel = {.socket_fd = -1};
    UnityCompilerPreprocessResponse preprocessing[PROBE_COMPILE_SLOTS];
    UnityCompilerBinaryResponse compiled[PROBE_COMPILE_SLOTS];
    UnityCompilerSnippetCompileRequest requests[PROBE_COMPILE_SLOTS] = {0};
    UnityCompilerToolchainProvenance provenance[PROBE_COMPILE_SLOTS];
    StringBuilder hull, wrapper, changed_wrapper, calibration_wrapper;
    sb_init(&hull);
    sb_init(&wrapper);
    sb_init(&changed_wrapper);
    sb_init(&calibration_wrapper);
    for (unsigned index = 0; index < PROBE_COMPILE_SLOTS; ++index) {
        unity_compiler_preprocess_response_init(&preprocessing[index]);
        unity_compiler_binary_response_init(&compiled[index]);
    }
    int result = 1;
    char directory[PROBE_DIRECTORY_LIMIT];
    UnityCompilerSessionCapabilities capabilities;
    uint32_t valid_apis = 0;
    if (common_file_read_regular_terminated(argv[1], PROBE_SOURCE_LIMIT,
                                            &authored) != COMMON_FILE_OK ||
        !authored.data || memchr(authored.data, 0, authored.size) ||
        !source_directory(argv[1], directory))
        goto done;
    if (!unity_compiler_start_lazy(&channel, argv[2],
                                   !strcmp(argv[3], "-") ? NULL : argv[3]) ||
        !unity_compiler_capture_session_capabilities(&channel, &capabilities) ||
        !unity_compiler_session_capabilities_valid_apis(&capabilities,
                                                        &valid_apis) ||
        !(valid_apis & (UINT32_C(1) << 4)) ||
        !unity_compiler_set_expected_valid_apis(&channel, valid_apis))
        goto done;
    printf("scope=%s authored_stubs=%s "
           "editor=not-run "
           "import=not-run semantic_certificate=not-run native_D3D11=not-run\n"
           "session raw_mask=0x%08" PRIx32 " valid_apis=0x%08" PRIx32 "\n",
           packed_output_vertex_fixture ? "selected-native-packed-output-vertex" :
               structured_vertex_fixture ? "selected-native-structured-vertex" :
               structured_fixture ? "selected-native-structured-fragment" :
               domain_fixture ? "selected-native-domain" : "selected-native-hull",
           structured_vertex_fixture ? "fragment" : structured_fixture ? "vertex" : domain_fixture ? "vertex,hull,fragment" : "vertex,domain,fragment",
           capabilities.raw_available_platform_mask, valid_apis);
    print_hash("authored_source_sha256", authored.data, authored.size);
    printf("metadata_authority=%s player_metadata=not-supplied\n",
           scalar_fixture && !domain_fixture ? "controlled-API-fixture" : "none-required");
    if (!compile_selected(&channel, structured_fixture ? "authored-structured-target" :
                          domain_fixture ? "authored-domain-target" : "authored-target",
                          (char *)authored.data, directory, shader_name, valid_apis,
                          selected_stage, summary_only, &preprocessing[0], &requests[0],
                          &compiled[0], &provenance[0]))
        goto done;
    DXBCContainerView target = {0}, candidate = {0};
    if (structured_fixture) {
        if (!dxbc_container_view_first(compiled[0].data, compiled[0].size, &target)) goto done;
        print_hash("target_complete_dxbc_sha256", target.data, target.size);
        if (packed_output_vertex_fixture && !inspect_native_cb_records(&compiled[0], "original")) {
            puts("native_cb_inspection=incomplete actual_metadata_not_substituted=1");
            goto done;
        }
        if (packed_output_vertex_fixture &&
            !(scalar_globals_fixture ? native_global_parameters(&compiled[0], &native_parameters, NULL, "original") :
                native_named_parameters(&compiled[0], &native_parameters, "original"))) {
            puts("native_cb_projection=unavailable actual_metadata_not_substituted=1");
            (void)reconstruct_structured(&target, &hull, &structured_literal, false,
                structured_vertex_fixture, packed_output_vertex_fixture, NULL, scalar_globals_fixture, true);
            puts("packed_output_source=not-attempted reason=unavailable-projected-metadata "
                 "packed_output_candidate=not-run packed_output_warm_mutation=not-run "
                 "packed_output_warm_restore=not-run");
            goto done;
        }
        if (sampled_fragment_fixture && !native_sampled_parameters(&compiled[0], &native_parameters, "original")) {
            puts("native_texture_projection=unavailable sampled_source=not-attempted");
            goto done;
        }
        if (native_parameters.cb_count || native_parameters.res_count)
            puts("metadata_authority=actual-native-callback-projection player_metadata=not-supplied");
        if (!(inactive_input_fixture || sampled_fragment_fixture ? reconstruct_simple_fragment(&target, &hull, &structured_literal, false,
                sampled_fragment_fixture ? &native_parameters : NULL,
                sampled_fragment_fixture ? PROBE_FRAGMENT_SAMPLED : PROBE_FRAGMENT_INACTIVE) :
                reconstruct_structured(&target, &hull, &structured_literal, false,
                    structured_vertex_fixture, packed_output_vertex_fixture,
                    native_parameters.cb_count ? &native_parameters : NULL, scalar_globals_fixture, false)) ||
            !structured_wrapper(&hull, &wrapper, shader_name, structured_vertex_fixture, structured_literal.shader_model_major)) {
            if (packed_output_vertex_fixture)
                puts("packed_output_candidate=not-run packed_output_warm_mutation=not-run "
                     "packed_output_warm_restore=not-run");
            goto done;
        }
    }
    if (domain_fixture) {
        if (!dxbc_container_view_first(compiled[0].data, compiled[0].size, &target))
            goto done;
        print_hash("target_complete_dxbc_sha256", target.data, target.size);
        if (!inspect_domain(&target, &hull, &domain_mutation, NULL) ||
            !candidate_wrapper(&hull, &wrapper, shader_name, true, NULL))
            goto done;
        puts("stage_comparison=isolated-domain authored_stubs=vertex,hull,fragment "
             "linked_hull_domain_reconstruction=not-run linked_stage_certificate=not-run");
    }
    if (!domain_fixture && scalar_fixture && !scalar_fixture_reflection(&compiled[0])) {
        fputs("Controlled scalar fixture reflection mismatch.\n", stderr);
        goto done;
    }
    if (!domain_fixture && !structured_fixture) {
        if (scalar_fixture) printf("controlled_API_layout_native_reflection_checked=1\n");
        if (!dxbc_container_view_first(compiled[0].data, compiled[0].size, &target))
            goto done;
        print_hash("target_complete_dxbc_sha256", target.data, target.size);
        if (!reconstruct_hull(&target, scalar_fixture ? &parameters : NULL, &hull,
                          icb_fixture, icb_fixture ? &icb_mutation : NULL, NULL, NULL) ||
            !candidate_wrapper(&hull, &wrapper, shader_name, false, NULL))
            goto done;
        print_hash("reconstructed_hull_sha256", hull.buf, hull.len);
        printf("generated_hull_begin\n%s\ngenerated_hull_end\n", hull.buf);
    }
    /* Retain the owned target response and contract, but remove all native
     * resident source before the candidate is independently preprocessed. */
    unity_compiler_shutdown(&channel);
    channel = (UnityCompilerChannel){.socket_fd = -1};
    UnityCompilerSessionCapabilities candidate_capabilities;
    uint32_t candidate_valid_apis = 0;
    if (!unity_compiler_start_lazy(&channel, argv[2],
                                   !strcmp(argv[3], "-") ? NULL : argv[3]) ||
        !unity_compiler_capture_session_capabilities(&channel,
                                                     &candidate_capabilities) ||
        !unity_compiler_session_capabilities_valid_apis(
            &candidate_capabilities, &candidate_valid_apis) ||
        candidate_valid_apis != valid_apis ||
        !unity_compiler_session_capabilities_equal(&capabilities,
                                                   &candidate_capabilities) ||
        !unity_compiler_set_expected_valid_apis(&channel, valid_apis))
        goto done;
    printf(
        "process_count=2 candidate_cold=1 session_capabilities_identical=1\n");
    if (!compile_selected(&channel, structured_fixture ? "target-only-structured-candidate" :
                        domain_fixture ? "target-only-domain-candidate" : "target-only-hull-candidate",
                        wrapper.buf, directory, shader_name, valid_apis,
                        selected_stage, summary_only, &preprocessing[1], &requests[1],
                        &compiled[1], &provenance[1]) ||
        !dxbc_container_view_first(compiled[1].data, compiled[1].size,
                                   &candidate))
        goto done;
    if (!domain_fixture && scalar_fixture && !scalar_fixture_reflection(&compiled[1])) goto done;
    if (native_parameters.cb_count && !sampled_fragment_fixture &&
        !native_cb_parameters_equal(&compiled[1], &native_parameters, scalar_globals_fixture, "cold-candidate")) goto done;
    if (sampled_fragment_fixture &&
        !native_sampled_parameters_equal(&compiled[1], &native_parameters, "cold-candidate")) goto done;
    const bool controls_equal =
        selected_controls_equal(&requests[0], &requests[1]);
    const bool toolchain_equal =
        compiler_environment_equal(&provenance[0], &provenance[1]);
    printf(
        "selected_wire_scalars_and_keyword_records_equal=%d "
        "compiler_environment_equal=%d "
        "complete_controls_digest_identical=%d original_start=%d "
        "candidate_start=%d "
        "preprocess_source_hash_identical=%d\n",
        controls_equal, toolchain_equal,
        !memcmp(compiled[0].controls_digest, compiled[1].controls_digest, 32),
        requests[0].program_start, requests[1].program_start,
        !memcmp(requests[0].contract->source_hash,
                requests[1].contract->source_hash,
                sizeof(requests[0].contract->source_hash)));
    DXBCCompareResult comparison;
    const DXBCCompareStatus status = dxbc_compare_exact(
        target.data, target.size, candidate.data, candidate.size, &comparison);
    print_hash("candidate_complete_dxbc_sha256", candidate.data,
               candidate.size);
    printf("complete_container_comparison=%s expected_bytes=%zu "
           "actual_bytes=%zu\n",
           dxbc_compare_status_name(status), target.size, candidate.size);
    printf("comparison chunk=%u instruction=%u token=%u expected=0x%" PRIx64
           " actual=0x%" PRIx64 "\n", comparison.chunk_index,
           comparison.instruction_index, comparison.token_index,
           comparison.expected_value, comparison.actual_value);
    const bool cold_equal = status == DXBC_COMPARE_EQUAL;
    if (domain_fixture)
        printf("domain_candidate_comparison=%s source_quality=not-promoted "
               "linked_stage_certificate=not-run\n", dxbc_compare_status_name(status));
    if (!controls_equal || !toolchain_equal ||
        (!cold_equal && (domain_fixture || (!scalar_fixture && !icb_fixture)))) {
        if (domain_fixture)
            puts("domain_warm_mutation=not-run domain_warm_restore=not-run cold_exact=0");
        if (packed_output_vertex_fixture)
            puts("packed_output_warm_mutation=not-run packed_output_warm_restore=not-run cold_exact=0");
        goto done;
    }

    /* A changed source must affect a warm compiler, and returning to the
     * original source must restore both exact bytes and canonical identity. */
    const pid_t candidate_process = channel.process_id;
    DXBCContainerView changed = {0}, repeated = {0};
    bool mutation_built = false;
    if (structured_fixture) {
        StringBuilder mutated_fragment;
        sb_init(&mutated_fragment);
        mutation_built = (inactive_input_fixture || sampled_fragment_fixture ? reconstruct_simple_fragment(&target, &mutated_fragment, &structured_literal, true,
                sampled_fragment_fixture ? &native_parameters : NULL,
                sampled_fragment_fixture ? PROBE_FRAGMENT_SAMPLED : PROBE_FRAGMENT_INACTIVE) :
                reconstruct_structured(&target, &mutated_fragment, &structured_literal, true,
                    structured_vertex_fixture, packed_output_vertex_fixture,
                    native_parameters.cb_count ? &native_parameters : NULL, scalar_globals_fixture, false)) &&
            structured_wrapper(&mutated_fragment, &changed_wrapper, shader_name, structured_vertex_fixture, structured_literal.shader_model_major);
        sb_free(&mutated_fragment);
    } else {
        mutation_built = changed_factor_wrapper(&hull, &changed_wrapper, shader_name, scalar_fixture,
            domain_fixture ? &domain_mutation : icb_fixture ? &icb_mutation : NULL, domain_fixture);
    }
    if (!candidate_process || !mutation_built ||
        !compile_selected(&channel, structured_fixture ? "warm-mutated-structured" :
                        domain_fixture ? "warm-mutated-domain" : "warm-mutated-hull",
                        changed_wrapper.buf, directory, shader_name, valid_apis,
                        selected_stage, summary_only, &preprocessing[2], &requests[2],
                        &compiled[2], &provenance[2]) ||
        !dxbc_container_view_first(compiled[2].data, compiled[2].size,
                                   &changed))
        goto done;
    if (!domain_fixture && scalar_fixture && !scalar_fixture_reflection(&compiled[2])) goto done;
    if (native_parameters.cb_count && !sampled_fragment_fixture &&
        !native_cb_parameters_equal(&compiled[2], &native_parameters, scalar_globals_fixture, "warm-mutated")) goto done;
    if (sampled_fragment_fixture &&
        !native_sampled_parameters_equal(&compiled[2], &native_parameters, "warm-mutated")) goto done;
    const DXBCCompareStatus mutation_status = dxbc_compare_exact(
        candidate.data, candidate.size, changed.data, changed.size, &comparison);
    const bool mutation_diff =
        mutation_status != DXBC_COMPARE_EQUAL &&
        mutation_status != DXBC_COMPARE_INVALID_ARGUMENT &&
        mutation_status != DXBC_COMPARE_EXPECTED_INVALID &&
        mutation_status != DXBC_COMPARE_ACTUAL_INVALID;
    const bool mutation_authority =
        selected_controls_equal(&requests[1], &requests[2]) &&
        compiler_environment_equal(&provenance[1], &provenance[2]) &&
        provenance[1].source_authority_revision ==
            provenance[2].source_authority_revision &&
        candidate_process == channel.process_id;
    print_hash("warm_mutation_complete_dxbc_sha256", changed.data,
               changed.size);
    printf("warm_mutation_diff=%d comparison=%s authority_equal=%d "
           "same_process=%d\n",
           mutation_diff, dxbc_compare_status_name(mutation_status),
           mutation_authority, candidate_process == channel.process_id);
    if (!mutation_diff || !mutation_authority)
        goto done;
    if (!compile_selected(&channel, structured_fixture ? "warm-original-structured" :
                        domain_fixture ? "warm-original-domain" : "warm-original-hull",
                        wrapper.buf, directory, shader_name, valid_apis,
                        selected_stage, summary_only, &preprocessing[3], &requests[3],
                        &compiled[3], &provenance[3]) ||
        !dxbc_container_view_first(compiled[3].data, compiled[3].size,
                                   &repeated))
        goto done;
    if (!domain_fixture && scalar_fixture && !scalar_fixture_reflection(&compiled[3])) goto done;
    if (native_parameters.cb_count && !sampled_fragment_fixture &&
        !native_cb_parameters_equal(&compiled[3], &native_parameters, scalar_globals_fixture, "warm-restored")) goto done;
    if (sampled_fragment_fixture &&
        !native_sampled_parameters_equal(&compiled[3], &native_parameters, "warm-restored")) goto done;
    const DXBCCompareStatus repeated_status = dxbc_compare_exact(
        summary_only ? target.data : candidate.data,
        summary_only ? target.size : candidate.size,
        repeated.data, repeated.size, &comparison);
    const bool repeated_identity =
        !memcmp(compiled[1].request_digest, compiled[3].request_digest, 32) &&
        !memcmp(compiled[1].controls_digest, compiled[3].controls_digest, 32);
    const bool repeated_authority =
        selected_controls_equal(&requests[1], &requests[3]) &&
        compiler_environment_equal(&provenance[1], &provenance[3]) &&
        provenance[1].source_authority_revision ==
            provenance[3].source_authority_revision &&
        candidate_process == channel.process_id;
    print_hash("warm_original_complete_dxbc_sha256", repeated.data,
               repeated.size);
    printf("warm_original_equal=%d comparison=%s reference=%s canonical_identity_equal=%d "
           "authority_equal=%d same_process=%d\n",
           repeated_status == DXBC_COMPARE_EQUAL,
           dxbc_compare_status_name(repeated_status),
           summary_only ? "original-target" : "cold-candidate", repeated_identity,
           repeated_authority, candidate_process == channel.process_id);
    result = cold_equal && repeated_status == DXBC_COMPARE_EQUAL && repeated_identity &&
                     repeated_authority
                 ? 0
                 : 1;
    if (inactive_input_fixture)
        printf("inactive_input_isolated_stage_qualified=%d original_target_reference=1 "
               "actual_owned_mutation=%s warm_restore=%s import=not-run runtime=not-run semantic_certificate=not-run\n",
               !result, mutation_diff && mutation_authority ? "different" : "failed", !result ? "exact" : "failed");
    if (sampled_fragment_fixture)
        printf("sampled_fragment_isolated_stage_qualified=%d original_target_reference=1 "
               "actual_owned_mutation=%s warm_restore=%s import=not-run runtime=not-run semantic_certificate=not-run\n",
               !result, mutation_diff && mutation_authority ? "different" : "failed", !result ? "exact" : "failed");
    if (structured_fixture && !inactive_input_fixture && !sampled_fragment_fixture)
        printf("structured_isolated_stage_qualified=%d original_target_reference=1 "
               "decoded_literal_mutation=%s warm_restore=%s source_quality=not-promoted\n",
               !result, mutation_diff && mutation_authority ? "different" : "failed",
               !result ? "exact" : "failed");
    if (global_fields_fixture)
        printf("global_fields_isolated_stage_qualified=%d original_target_reference=1 "
               "actual_add_literal_mutation=%s warm_restore=%s scope=CB-only "
               "import=not-run runtime=not-run semantic_certificate=not-run\n",
               !result, mutation_diff && mutation_authority ? "different" : "failed", !result ? "exact" : "failed");
    if (scalar_globals_fixture && !global_fields_fixture)
        printf("scalar_global_isolated_stage_qualified=%d original_target_reference=1 "
               "actual_mad_literal_mutation=%s warm_restore=%s scope=CB-only "
               "import=not-run runtime=not-run semantic_certificate=not-run\n",
               !result, mutation_diff && mutation_authority ? "different" : "failed", !result ? "exact" : "failed");
    if (packed_output_vertex_fixture && !scalar_globals_fixture)
        printf("packed_output_isolated_stage_qualified=%d original_target_reference=1 "
               "actual_mul_literal_mutation=%s warm_restore=%s source_quality=not-promoted\n",
               !result, mutation_diff && mutation_authority ? "different" : "failed",
               !result ? "exact" : "failed");
    if (domain_fixture)
        printf("domain_isolated_stage_qualified=%d domain_warm_mutation=%s "
               "domain_warm_restore=%s linked_hull_domain_reconstruction=not-run "
               "linked_stage_certificate=not-run\n", !result,
               mutation_diff && mutation_authority ? "different" : "failed",
               !result ? "exact" : "failed");
    if (calibrate_source_shape) {
        /* The held target bytes survive a third independent cold process.
         * This optional result cannot change the normal candidate's failure. */
        const int normal_candidate_result = result;
        result = 1;
        DXBCContainerView calibration = {0};
        const char *calibration_name = calibrate_static_factors ? "static" :
            calibrate_explicit_packoffset ? "explicit_packoffset" : "inner_factor_brace";
        const char *calibration_role = calibrate_static_factors ? "cold-static-factor-calibration" :
            calibrate_explicit_packoffset ? "cold-explicit-packoffset-calibration" : "cold-inner-factor-brace-calibration";
        if (calibrate_static_factors) {
            if (!static_factor_calibration(&hull, &calibration_wrapper, shader_name)) goto done;
        } else {
            /* The normal mutation wrapper is no longer needed. Reuse its
             * builder for one transformed ORIGINAL hull, without a source bank. */
            sb_clear(&changed_wrapper);
            const bool transformed = calibrate_explicit_packoffset
                ? explicit_packoffset_calibration(&hull, &changed_wrapper)
                : inner_factor_brace_calibration(&hull, &changed_wrapper);
            if (!transformed || !candidate_wrapper(&changed_wrapper, &calibration_wrapper, shader_name, false, NULL))
                goto done;
        }
        unity_compiler_shutdown(&channel);
        channel = (UnityCompilerChannel){.socket_fd = -1};
        UnityCompilerSessionCapabilities calibration_capabilities;
        uint32_t calibration_valid_apis = 0;
        if (!unity_compiler_start_lazy(&channel, argv[2],
                !strcmp(argv[3], "-") ? NULL : argv[3]) ||
            !unity_compiler_capture_session_capabilities(&channel,
                &calibration_capabilities) ||
            !unity_compiler_session_capabilities_valid_apis(
                &calibration_capabilities, &calibration_valid_apis) ||
            calibration_valid_apis != valid_apis ||
            !unity_compiler_session_capabilities_equal(&capabilities,
                &calibration_capabilities) ||
            !unity_compiler_set_expected_valid_apis(&channel, valid_apis) ||
            !compile_source(&channel, calibration_role,
                calibration_wrapper.buf, directory, shader_name, valid_apis,
                &preprocessing[4], &requests[4], &compiled[4], &provenance[4]) ||
            !scalar_fixture_reflection(&compiled[4]) ||
            !dxbc_container_view_first(compiled[4].data, compiled[4].size,
                &calibration)) goto done;
        const DXBCCompareStatus calibration_status = dxbc_compare_exact(
            target.data, target.size, calibration.data, calibration.size,
            &comparison);
        print_hash("calibration_complete_dxbc_sha256", calibration.data,
                   calibration.size);
        const bool calibration_controls =
            selected_controls_equal(&requests[0], &requests[4]);
        const bool calibration_environment =
            compiler_environment_equal(&provenance[0], &provenance[4]);
        printf("%s_calibration_comparison=%s cold_process=3 "
               "selected_controls_equal=%d compiler_environment_equal=%d "
               "normal_candidate_result=%d\n",
               calibration_name, dxbc_compare_status_name(calibration_status),
               calibration_controls, calibration_environment,
               normal_candidate_result);
        printf("%s_calibration_difference chunk=%u instruction=%u token=%u "
               "expected=0x%" PRIx64 " actual=0x%" PRIx64 "\n",
               calibration_name, comparison.chunk_index, comparison.instruction_index,
               comparison.token_index, comparison.expected_value,
               comparison.actual_value);
        const bool calibration_exact = calibration_status == DXBC_COMPARE_EQUAL &&
            calibration_controls && calibration_environment;
        if (calibrate_static_factors) {
            /* Preserve the original static calibration's cold-only behavior. */
            result = !normal_candidate_result && calibration_exact ? 0 : 1;
        } else if (!calibration_exact) {
            printf("%s_calibration_warm=not-run cold_exact=0 normal_candidate_result=%d\n",
                   calibration_name, normal_candidate_result);
        } else {
            const pid_t calibration_process = channel.process_id;
            DXBCContainerView calibration_changed = {0}, calibration_repeated = {0};
            sb_clear(&wrapper);
            if (!calibration_process ||
                !changed_factor_wrapper(&changed_wrapper, &wrapper, shader_name, true, NULL, false) ||
                !compile_source(&channel, "warm-mutated-calibration", wrapper.buf,
                    directory, shader_name, valid_apis, &preprocessing[5], &requests[5],
                    &compiled[5], &provenance[5]) ||
                !scalar_fixture_reflection(&compiled[5]) ||
                !dxbc_container_view_first(compiled[5].data, compiled[5].size,
                    &calibration_changed)) goto done;
            const DXBCCompareStatus calibration_mutation_status = dxbc_compare_exact(
                calibration.data, calibration.size, calibration_changed.data,
                calibration_changed.size, &comparison);
            const bool calibration_mutation_diff =
                calibration_mutation_status != DXBC_COMPARE_EQUAL &&
                calibration_mutation_status != DXBC_COMPARE_INVALID_ARGUMENT &&
                calibration_mutation_status != DXBC_COMPARE_EXPECTED_INVALID &&
                calibration_mutation_status != DXBC_COMPARE_ACTUAL_INVALID;
            const bool calibration_mutation_authority =
                selected_controls_equal(&requests[4], &requests[5]) &&
                compiler_environment_equal(&provenance[4], &provenance[5]) &&
                provenance[4].source_authority_revision == provenance[5].source_authority_revision &&
                calibration_process == channel.process_id;
            print_hash("calibration_warm_mutation_complete_dxbc_sha256",
                       calibration_changed.data, calibration_changed.size);
            printf("%s_calibration_warm_mutation_diff=%d comparison=%s authority_equal=%d "
                   "same_process=%d\n", calibration_name, calibration_mutation_diff,
                   dxbc_compare_status_name(calibration_mutation_status),
                   calibration_mutation_authority, calibration_process == channel.process_id);
            if (!calibration_mutation_diff || !calibration_mutation_authority) goto done;
            if (!compile_source(&channel, "warm-original-calibration", calibration_wrapper.buf,
                    directory, shader_name, valid_apis, &preprocessing[6], &requests[6],
                    &compiled[6], &provenance[6]) ||
                !scalar_fixture_reflection(&compiled[6]) ||
                !dxbc_container_view_first(compiled[6].data, compiled[6].size,
                    &calibration_repeated)) goto done;
            const DXBCCompareStatus calibration_repeated_status = dxbc_compare_exact(
                target.data, target.size, calibration_repeated.data,
                calibration_repeated.size, &comparison);
            const bool calibration_repeated_identity =
                !memcmp(compiled[4].request_digest, compiled[6].request_digest, 32) &&
                !memcmp(compiled[4].controls_digest, compiled[6].controls_digest, 32);
            const bool calibration_repeated_authority =
                selected_controls_equal(&requests[4], &requests[6]) &&
                compiler_environment_equal(&provenance[4], &provenance[6]) &&
                provenance[4].source_authority_revision == provenance[6].source_authority_revision &&
                calibration_process == channel.process_id;
            print_hash("calibration_warm_original_complete_dxbc_sha256",
                       calibration_repeated.data, calibration_repeated.size);
            printf("%s_calibration_warm_original_equal=%d comparison=%s reference=original-target "
                   "canonical_identity_equal=%d authority_equal=%d same_process=%d\n",
                   calibration_name, calibration_repeated_status == DXBC_COMPARE_EQUAL,
                   dxbc_compare_status_name(calibration_repeated_status), calibration_repeated_identity,
                   calibration_repeated_authority, calibration_process == channel.process_id);
            const bool calibration_warm_qualified = calibration_repeated_status == DXBC_COMPARE_EQUAL &&
                calibration_repeated_identity && calibration_repeated_authority;
            printf("%s_calibration_qualified=%d normal_candidate_result=%d "
                   "inverse_source_map=not-retained quality=not-classified\n",
                   calibration_name, calibration_warm_qualified, normal_candidate_result);
            result = !normal_candidate_result && calibration_warm_qualified ? 0 : 1;
        }
    }
done:
    serialized_program_parameters_free(&native_parameters);
    for (unsigned index = 0; index < PROBE_COMPILE_SLOTS; ++index) {
        unity_compiler_binary_response_free(&compiled[index]);
        unity_compiler_preprocess_response_free(&preprocessing[index]);
    }
    unity_compiler_shutdown(&channel);
    common_file_bytes_dispose(&authored);
    sb_free(&hull);
    sb_free(&wrapper);
    sb_free(&changed_wrapper);
    sb_free(&calibration_wrapper);
    return result;
}
