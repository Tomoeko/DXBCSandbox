// SPDX-License-Identifier: GPL-3.0-only

#ifndef HLSL_EMITTER_INTERNAL_H
#define HLSL_EMITTER_INTERNAL_H

#include "translation/hlsl_emitter.h"
#include "translation/hlsl_unity_uv_lift.h"
#include "translation/hlsl_compiler_model.h"
#include "translation/hlsl_cfg.h"
#include "translation/hlsl_semantic.h"
#include "translation/hlsl_storage_plan.h"
#include "translation/hlsl_use_def.h"
#include "translation/hlsl_ssa.h"
#include "hlsl_instruction_owners.h"
#include "translation/hlsl_ast.h"
#include "translation/hlsl_source_quality.h"
#include "translation/hlsl_stage_coverage_internal.h"
#include "translation/hlsl_literal.h"
#include "translation/hlsl_value_analysis.h"
#include "translation/dxbc_cbuffer_projection.h"
#include "io/parameter_layout.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char* name;
    uint32_t type;
    uint32_t rows;
    uint32_t dim;
    uint32_t is_matrix;
    uint32_t matrix_array_size;
    uint32_t reg_offset;
    uint32_t byte_offset;
    uint32_t byte_size;
    bool row_major;
    /* 1 = stage-specific compiled parameters, 2 = common TypeTree
     * parameters, 3 = readable-only builtin fallback. */
    uint8_t authority;
} TempVariable;

/* Shader Model 5 / Direct3D 11 architectural register limits.  Keeping these
 * distinct is important: the old implementation used 128 for nearly every
 * register class, which both rejected valid r128+/v16+ programs and accepted
 * invalid s16+/cb15+ programs. */
enum {
    HLSL_SM5_TEMP_REGISTER_COUNT = 4096,
    HLSL_SM5_IO_REGISTER_COUNT = 32,
    HLSL_SM5_PIXEL_OUTPUT_REGISTER_COUNT = 8,
    HLSL_SM5_RESOURCE_REGISTER_COUNT = 128,
    HLSL_SM5_SAMPLER_REGISTER_COUNT = 16,
    HLSL_SM5_CBUFFER_REGISTER_COUNT = 15,
    HLSL_SM5_UAV_REGISTER_COUNT = 8,
    HLSL_SM5_FLOW_CONTROL_NESTING_LIMIT = 64,
    HLSL_D3D11_MAX_STRUCTURED_STRIDE = 2048,
    HLSL_D3D11_MAX_MULTISAMPLE_SAMPLE_COUNT = 32
};

#define HLSL_MAX_CBUFFER_LAYOUTS HLSL_SM5_CBUFFER_REGISTER_COUNT

typedef struct {
    int reg;
    /* Rows retained by the stripped DXBC declaration. They bound every
     * executable access and must not be inflated to reproduce reflection. */
    int row_count;
    /* Full source declaration shell retained by Unity serialization. Unused
     * trailing declarations may extend this beyond row_count * 16 without
     * changing the optimized DXBC declaration or instruction stream. */
    uint32_t reflection_size_bytes;
    bool has_reflection_size_authority;
    const char* serialized_name;
    char* declaration_name;
    bool is_globals;
    /* Named, row-aligned fields cover the captured implicit-global shell.
     * Explicit bindings or proven natural packing preserve the full layout. */
    bool compact_global_layout;
    bool compact_global_tail;
    bool compact_global_packing;
    /* Derived only after the strict high-level HULL scalar preparation and
     * named declaration authority both pass: b0 has one 4-byte float at
     * offset zero in one 16-byte row. Implicit cbuffer rounding preserves
     * that layout without a packoffset qualifier or an anonymous tail.
     * Ordinary and freshly built layouts leave this flag false. */
    bool natural_hull_scalar_packing;
    bool is_unity_builtin;
    bool omit_declaration;
    bool raw_storage;
    /* Exact inverse for an HLSL array-of-row-struct declaration.  DXBC only
     * retains the flattened row address, so this mode is enabled solely when
     * the instruction stream proves that one scalar relative base is the
     * low result of an exact constant row-stride scale and every use of that
     * result selects a row in [0, row_struct_stride), including the exact
     * D3DCompiler-trimmed tail of the final element.  Recompile emission
     * replaces the scale with a capture of its unscaled source; spelling the
     * serialized array access then makes D3DCompiler regenerate the scale
     * instead of adding a lossy shift/divide inverse. */
    bool row_struct_storage;
    int row_struct_stride;
    int row_struct_elements;
    /* -1 denotes the serialized one-row identity stride, which needs no
     * scale/capture and uses the operand's relative scalar directly. */
    int row_struct_scale_instruction;
    const DXBCOperand* row_struct_index_source;
    /* When non-NULL, the array-of-struct topology is serialized reflection
     * authority rather than an anonymous executable-only inverse.  The
     * parameter record owns both borrowed pointers for the lifetime of one
     * emission. */
    const SerializedProgramParameters* row_struct_parameters;
    const SerializedStructParam* row_struct_parameter;
    bool has_serialized_authority;
    TempVariable* variables;
    /* Typed, explicitly overlapping packoffset views retained by a partial
     * common parameter table. Physical reads resolve through variables;
     * these declarations retain their separate reflection identities. */
    TempVariable *storage_aliases;
    int storage_alias_count;
    int storage_alias_alloc;
    DXBCCBufferVariableUse* uses;
    int variable_count;
    int variable_alloc;
    int use_alloc;
    DXBCCBufferProjection projection;
    DXBCCBufferProjectionStatus projection_status;
    bool source_quality_begin_emitted;
    int source_quality_fields_emitted;
    bool source_quality_end_emitted;
} HLSLCBufferLayout;

typedef struct {
    const char* cb_name;
    const char* var_name;
    uint32_t offset;
    uint32_t type; // 0 for float, 1 for int
    uint32_t rows;
    uint32_t dim;
    uint32_t is_matrix;
    uint32_t matrix_array_size;
} BuiltinVariable;

typedef struct {
    int dxbc_reg;           // DXBC register index (b0, b1, ...)
    const char* cb_name;    // Borrowed resolved metadata cbuffer name
    int metadata_cb_idx;    // Index into params->constant_buffers (-1 if unresolved)
    bool resolved;          // True if deterministically resolved
    uint8_t authority;      // 1 = stage-specific, 2 = common TypeTree
} CBufferRegMapEntry;

typedef struct {
    int DestRegIdx;
    int SrcRegIdx;
    int IntDestComp;
    int FloatDestComps[2];
    char IntVarName[64];
    char Float2VarName[64];
    int Permutation[3];
} SwizzleDecomposition;

typedef enum {
    HLSL_TYPED_LOOP_BOUND_NONE = 0,
    HLSL_TYPED_LOOP_BOUND_FTOI,
    HLSL_TYPED_LOOP_BOUND_IMAX,
    HLSL_TYPED_LOOP_BOUND_IMIN,
    HLSL_TYPED_LOOP_BOUND_ITOF
} HLSLTypedLoopBoundPhase;

#define HLSL_TYPED_LOOP_BOUND_ALIAS_SIZE 96

typedef struct {
    bool is_optimized;
    int comparison_inst_idx;
    int breakc_inst_idx;
    int inc_inst_idx;
    /* Exact compiler inverse for a scalar FTOI/IMAX/IMIN/ITOF loop bound.
     * The indices remain -1 unless the decoded stream also proves that the
     * loop-prefix comparison result is overwritten before its first read.
     * This keeps the typed source spelling confined to one certified
     * straight-line definition and one certified loop consumer. */
    int typed_bound_ftoi_idx;
    int typed_bound_imax_idx;
    int typed_bound_imin_idx;
    int typed_bound_itof_idx;
    /* Reserved once during analysis and reused verbatim by every emission
     * phase.  An empty name disables the inverse even when the instruction
     * shape otherwise matches. */
    char typed_bound_alias[HLSL_TYPED_LOOP_BOUND_ALIAS_SIZE];
} LoopOptimizationInfo;

typedef struct {
    /* -1 means unclaimed; -2 permanently records a conflicting association. */
    int loop_instruction;
    HLSLTypedLoopBoundPhase phase;
} HLSLTypedLoopBoundInstruction;

typedef struct {
    bool is_cross_mul;
    bool is_cross_mad;
    int source_instruction;
} CrossProductInfo;

typedef struct {
    bool valid;
    int transform_start;
    int tangent_start;
    int tangent_end;
    int position_input_reg;
    int normal_input_reg;
    int tangent_input_reg;
    int clip_output_reg;
    int clip_temp_reg;
    int tangent_output_regs[3];
} SurfaceTangentFrameInfo;

typedef struct {
    bool valid;
    int start;
    int end;
    int uv_input_reg;
    int output_reg;
} IndexedFaceBasisInfo;

/* The declaration that physically backs a formatted operand lane.  This is
 * deliberately independent of identifier spelling and of the value-domain
 * requested by an opcode (for example, reading raw uint storage as float).
 */
typedef enum HLSLBackingStorage {
    HLSL_BACKING_STORAGE_FLOAT = 0,
    HLSL_BACKING_STORAGE_SINT,
    HLSL_BACKING_STORAGE_UINT,
    HLSL_BACKING_STORAGE_MIXED,
    HLSL_BACKING_STORAGE_INVALID
} HLSLBackingStorage;

/* Representation produced by the opcode emitter before assignment. */
typedef enum HLSLExpressionKind {
    HLSL_EXPRESSION_FLOAT_VALUE = 0,
    HLSL_EXPRESSION_NATIVE_INTEGER,
    HLSL_EXPRESSION_INTEGER_BITS_AS_FLOAT
} HLSLExpressionKind;

/* A pre-scale scalar captured at its reaching definition. The program owns
 * source; one emission owns the instruction-count-sized capture table. */
typedef struct {
    const DXBCOperand *source;
    uint32_t mask;
    char name[96];
} HLSLMatrixIndexCapture;

typedef struct {
    int stride;
    int field_count;
    int field_alloc;
    int* offsets;
    int* widths;
} StructuredResourceLayout;

typedef char HLSLTempLaneNames[4][64];
typedef bool HLSLTempLaneFlags[4];
typedef uint8_t HLSLTempLaneStorage[4];
typedef int HLSLRegisterPermutation[4];

struct HLSLNaturalStructuredBodyInventory;
struct HLSLPackedOutputGuard;
struct HLSLUVFramePlan;

/* At most two pure two-MUL signatures: the product precedes or follows the
 * scale in the outer operation. A group is emitted only for repeated uses. */
typedef struct {
    int group[HLSL_HIGH_LEVEL_INSTRUCTION_LIMIT];
    int scale_operand[HLSL_HIGH_LEVEL_INSTRUCTION_LIMIT];
    unsigned use_count[2];
    size_t definition_begin[2][2];
    size_t definition_end[2][2];
} HLSLFloat4FunctionPlan;

typedef struct HLSLEmitterContext {
    const USILProgram* program;
    HLSLEmitDiagnostic* diagnostic;
    HLSLEmitMode emit_mode;
    bool omit_unity_builtin_declarations;
    bool is_vertex;
    bool is_geometry;
    const SerializedProgramParameters* params;
    const SerializedProgramParameters* common_params; // Shared/common parameters from TypeTree (m_CommonParameters)
    StringBuilder* sb;
    bool use_uint_temps;
    bool emit_unity_builtins;
    /* Borrowed from HLSLEmitOptions for this emission only. */
    const char* const* reserved_preprocessor_identifiers;
    size_t reserved_preprocessor_identifier_count;
    HLSLExpressionSourceMap *expression_source_map;
    struct HLSLMatrixUseCapture *matrix_use_capture; /* Private owned factory only. */
    struct HLSLStageCoverage *stage_coverage; /* Independent private stage capture. */
    HLSLSourceQualityAnalysis *source_quality_analysis;
    HLSLSourceQualityObserver source_quality_forward_observer;
    void *source_quality_forward_observer_context;
    const ASTExpr *source_quality_root;
    int source_quality_instruction;
    bool high_level_direct_return;
    bool high_level_interface;
    bool high_level_geometry;
    bool high_level_domain;
    HLSLDomainOutputPlan domain_output_plan;
    HLSLPositionOutputPlan position_output_plan;
    size_t domain_output_return_begin;
    uint8_t domain_owner_digest[32];
    bool natural_structured_owners_guarded;
    uint8_t natural_structured_owner_digest[32];
    struct HLSLNaturalStructuredBodyInventory *natural_structured_body_inventory;
    char high_level_domain_point_type[96];
    char high_level_domain_factors_type[96];
    char high_level_domain_factors_variable[96];
    bool high_level_domain_factors_struct_emitted;
    uint32_t high_level_domain_factor_fields_emitted;
    bool high_level_domain_factors_parameter_emitted;
    char high_level_domain_patch_variable[96];
    char high_level_domain_location_variable[96];
    bool high_level_domain_point_struct_emitted;
    uint32_t high_level_domain_point_fields_emitted;
    bool high_level_domain_attribute_emitted;
    bool high_level_domain_patch_parameter_emitted;
    bool high_level_domain_location_parameter_emitted;
    /* Independent coverage of actual natural interface source spans. Names
     * and syntax eligibility are established from signatures before emission;
     * these masks are set only after the corresponding syntax was appended. */
    bool high_level_interface_prepared;
    bool source_quality_interface_required;
    bool source_quality_cbuffer_required;
    uint32_t high_level_input_parameters_emitted;
    /* The packed natural IF route owns each actual signature field, even
     * when two parameter declarations share one physical input register. */
    bool high_level_packed_inputs;
    bool high_level_inactive_inputs;
    bool high_level_sampled_fragment;
    bool high_level_sampled_nan_guard;
    bool high_level_sampled_discard;
    bool high_level_inactive_sample_inputs;
    bool high_level_packed_sample_inputs;
    uint32_t high_level_input_fields_emitted;
    /* A separate straight-line proof binds packed output signature ordinals,
     * while the established register bitmaps retain their original meaning. */
    bool high_level_packed_outputs;
    uint32_t high_level_output_field_declarations;
    uint32_t high_level_output_field_statements;
    struct HLSLStraightLineGuard *straightline_guard;
    struct HLSLSampledDiscardTree *sampled_discard_tree; /* Borrowed during body emission. */
    /* Every frozen natural structured route retains this callback-free
     * interface replay. Disposal shares the natural body inventory lifecycle. */
    StringBuilder natural_structured_header_source;
    size_t natural_structured_header_begin;
    bool natural_structured_header_replay;
    /* The original append prefix is frozen before source callbacks. The second
     * digest binds preceding bytes from header preparation onward; it does
     * not establish independent syntax authority for a generated preamble. */
    size_t natural_structured_append_prefix_length;
    uint8_t natural_structured_append_prefix_digest[32];
    uint8_t natural_structured_header_prefix_digest[32];
    uint32_t high_level_output_fields_emitted;
    uint32_t high_level_output_statements_emitted;
    bool high_level_output_struct_emitted;
    bool high_level_result_local_emitted;
    bool high_level_entry_signature_emitted;
    bool high_level_return_block_emitted;
    bool high_level_geometry_input_struct_emitted;
    uint32_t high_level_geometry_input_fields_emitted;
    bool high_level_geometry_attribute_emitted;
    bool high_level_geometry_stream_parameter_emitted;
    uint64_t high_level_geometry_statements_emitted;
    size_t high_level_statement_expression_begin;
    int high_level_statement_instruction;
    char high_level_input_names[HLSL_SM5_IO_REGISTER_COUNT][96]; /* Signature ordinal. */
    char high_level_output_names[HLSL_SM5_IO_REGISTER_COUNT][96];
    char high_level_output_type[96];
    char high_level_output_variable[96];
    char high_level_geometry_input_type[96];
    char high_level_geometry_input_variable[96];
    char high_level_geometry_stream_variable[96];
    const char *preferred_input_struct_name;
    const char *preferred_output_struct_name;
    const char *entry_point_name;
    const struct HLSLGlobalDeclarationUnion *global_declarations;
    bool unity_uv_helper;
    bool high_level_functions_prepared;
    HLSLFloat4FunctionPlan float4_functions;
    int current_instruction_index;
    bool is_formatting_dest;
    int indent;
    bool* skip_instruction;
    HLSLMatrixIndexCapture *matrix_index_captures;

    // Deterministic cbuffer register → metadata name mapping
    CBufferRegMapEntry* cb_reg_map;
    int cb_reg_map_count;
    int cb_reg_map_alloc;
    HLSLCBufferLayout cbuffer_layouts[HLSL_MAX_CBUFFER_LAYOUTS];
    int cbuffer_layout_count;
    bool cbuffer_layouts_built;

    // Sampler names proven by serialized metadata or unique sample t#/s# use.
    char* sampler_names[HLSL_SM5_SAMPLER_REGISTER_COUNT];

    // Generation / Liveness Tracking. Sized to the validated program rather
    // than embedding a worst-case 16 MiB register matrix in every context.
    int* inst_src_gen;
    int* inst_dest_gen;
    int* reg_max_gen;
    int generation_instruction_count;
    int generation_register_count;

    // Swizzle/Temp Tracking
    int temp_state_count;
    SwizzleDecomposition* decompositions;
    bool* has_decomposition;
    HLSLTempLaneNames* ftoi_temps;
    HLSLTempLaneFlags* has_ftoi_temp;
    HLSLTempLaneNames* int_temps;
    HLSLTempLaneFlags* has_int_temp;
    HLSLTempLaneNames* write_redirects;
    HLSLTempLaneFlags* has_write_redirect;
    HLSLTempLaneStorage* write_redirect_storage;
    HLSLTempLaneNames* deferred_floats;
    HLSLTempLaneFlags* has_deferred_float;
    struct HLSLUVFramePlan *uv_frame;

    // ScreenPos Pattern Tracking
    int readable_screen_pos_mul_y_idx;
    int readable_screen_pos_mul_xzw_idx;
    int readable_screen_pos_add_idx;
    int readable_screen_pos_mov_idx;

    // Scrambled Register Tracking (dynamic simulation per instruction index)
    HLSLRegisterPermutation* inst_reg_permutation;
    bool* inst_reg_is_scrambled;
    int* modulo_divisor;
    LoopOptimizationInfo* loop_info;
    HLSLTypedLoopBoundInstruction* typed_loop_bound_instructions;
    CrossProductInfo* cross_info;
    int* saved_mul_id;
    bool* saved_mul_is_definition;
    bool* saved_mul_reverse_definition;
    unsigned short *saved_mul_components;
    int saved_mul_count;
    SurfaceTangentFrameInfo surface_tangent_frame;
    IndexedFaceBasisInfo indexed_face_basis;
    HLSLComponentProvenance *component_provenance;
    int provenance_register_count;
    HLSLControlFlowGraph cfg;
    HLSLValueAnalysis value_analysis;
    HLSLUseDefGraph use_def;
    HLSLSSAGraph ssa;
    HLSLStoragePlan storage_plan;
    /* Integer lanes of mixed vertex outputs whose MOV/bitwise writes are kept
     * in separate uint carriers instead of crossing float local storage. */
    uint8_t output_word_masks[HLSL_SM5_IO_REGISTER_COUNT];
    HLSLSemanticProgram semantic_program;
    HLSLCompilerModelProgram compiler_model;
    const char* readable_screen_pos_helper;
    bool source_quality_geometry_flow_required;
    struct HLSLGeometryFlowSourceInventory *geometry_flow_source_inventory;
    struct HLSLGeometryAffinePlan *geometry_affine_plan;
    struct HLSLThresholdMaskPlan *threshold_mask_plan;
    struct HLSLNormalScalePlan *normal_scale_plan;
    struct HLSLUniformProductPlan *uniform_product_plan;
    struct HLSLBranchVectorPlan *branch_vector_plan;
    struct HLSLBitfieldSumPlan *bitfield_sum_plan;
    struct HLSLPolarPlan *polar_plan;
    struct HLSLCubicColorPlan *cubic_color_plan;
    struct HLSLColorPowerPlan *color_power_plan;
    struct HLSLColorPacketPlan *color_packet_plan;
    struct HLSLDeclarationOrderPlan *declaration_order_plan;
    struct HLSLLoopCounterPlan *loop_counter_plan;
    struct HLSLCrossProductPlan *cross_product_plan;
    struct HLSLTextureBlendPlan *texture_blend_plan;
    struct HLSLTentFilterPlan *tent_filter_plan;
    struct HLSLDotPairPlan *dot_pair_plan;
    struct HLSLUVRotationPlan *uv_rotation_plan;
} HLSLEmitterContext;

/* Complete by-value origins only; no program/root inference. */
bool hlsl_source_quality_owned_expression_facts(
    void *context, uint32_t unit_id, const ASTExpr *expression,
    HLSLSourceQualityFacts *facts);
bool hlsl_source_quality_observe_expression(HLSLEmitterContext *ctx,
                                            const ASTExpr *expression, int instruction);
bool hlsl_source_quality_observe_owned_expression(HLSLEmitterContext *ctx,
    const ASTExpr *expression, int instruction, const HLSLStageRootOwner *owner);
void hlsl_source_quality_emission(HLSLEmitterContext *ctx, uint32_t artifacts,
                                  bool logical_operation, int instruction);
/* Initialize after program/sb/diagnostic/context fields, then begin one unit
 * before observing syntax. New stage routes must keep incomplete coverage
 * until their complete emitted dependency inventory is represented. */
bool hlsl_source_quality_initialize(HLSLEmitterContext *ctx, const HLSLEmitOptions *options);
bool hlsl_source_quality_body_inventory_supported(HLSLEmitterContext *ctx);
bool hlsl_source_quality_inventory_supported(HLSLEmitterContext *ctx);
bool hlsl_source_quality_begin_entry(HLSLEmitterContext *ctx, bool complete);
void hlsl_source_quality_finish_emission(HLSLEmitterContext *ctx);
/* Bounded compute projection. Class72 source-artifact authority and complete
 * resource/effect reconstruction remain separate from this entry emitter. */
bool hlsl_emit_compute_stage(const USILProgram *program, StringBuilder *output,
                             const HLSLEmitNames *names, const HLSLEmitOptions *options,
                             HLSLEmitDiagnostic *diagnostic);
bool hlsl_prepare_high_level_interface(HLSLEmitterContext *ctx);
bool hlsl_source_quality_interface_inventory_supported(const HLSLEmitterContext *ctx);
bool hlsl_source_quality_interface_inventory_complete(const HLSLEmitterContext *ctx);
void hlsl_source_quality_interface_expression_begin(HLSLEmitterContext *ctx, int instruction);
void hlsl_source_quality_interface_statement_emitted(HLSLEmitterContext *ctx, int instruction);
bool hlsl_expression_effects_supported(const USILProgram *program,
                                        const USILInstruction *instruction);
bool hlsl_high_level_struct_interface_supported(const USILProgram *program, HLSLEmitMode mode);
/* Actual point[1]/stream0 straight-line geometry contract. Effects remain
 * anchored at their decoded instruction sites and snapshot a persistent typed
 * output tuple; this is candidate admission, never a compiler certificate. */
enum { HLSL_DOMAIN_SOURCE_INSTRUCTION_LIMIT = 64 };
typedef struct {
    const char *attribute;
    uint8_t coordinate_count, outer_count, inner_count;
    uint32_t outer_system_values[4], inner_system_values[2];
    /* Raw per-edge/inside D3D10_SB_NAME tokens remain distinct from PCSG enums. */
    uint32_t raw_outer_siv_names[4], raw_inner_siv_names[2];
} HLSLDomainShape;
bool hlsl_domain_shape(DXBCTessellatorDomain domain, HLSLDomainShape *shape);
bool hlsl_domain_factor_order(const USILProgram *program, bool *inner_first);
bool hlsl_float_source_modifier_supported(const DXBCOperand *operand);
bool hlsl_high_level_domain_interface_supported(const USILProgram *program, HLSLEmitMode mode);
bool hlsl_custom_zero_index_semantic_supported(const char *semantic);
const DXBCSignatureElement *hlsl_high_level_domain_point_signature(
    const USILProgram *program, const DXBCOperand *operand);
bool hlsl_high_level_geometry_interface_supported(const USILProgram *program,
                                                  HLSLEmitMode mode);
bool hlsl_high_level_geometry_effect_supported(const HLSLEmitterContext *ctx,
                                               int instruction);
bool hlsl_emit_high_level_geometry_effect(HLSLEmitterContext *ctx, int instruction);
const DXBCSignatureElement *hlsl_high_level_input_operand_signature(
    const HLSLEmitterContext *ctx, const DXBCOperand *operand);
const char *hlsl_high_level_output_name(const HLSLEmitterContext *ctx, int register_index);
bool hlsl_append_high_level_output(HLSLEmitterContext *ctx, const DXBCOperand *destination);
typedef struct {
    int field_index;
    uint32_t register_index;
    uint8_t field_mask;
    uint8_t natural_components;
    bool packed;
} HLSLNaturalOutputProjection;
/* Exact complete-field selection, never a physical-register fallback. */
bool hlsl_high_level_output_projection(const USILProgram *program,
    const DXBCOperand *destination, HLSLNaturalOutputProjection *projection);
/* Storage/shape safety shared by the bounded graphics owner digests. */
typedef enum {
    HLSL_GRAPHICS_OWNER_PURE,
    HLSL_GRAPHICS_OWNER_CONSTANT_BUFFERS,
    HLSL_GRAPHICS_OWNER_SAMPLED_FRAGMENT,
    HLSL_GRAPHICS_OWNER_SAMPLED_MATERIAL
} HLSLGraphicsOwnerStorage;
bool hlsl_decoded_graphics_owner_storage_valid(const USILProgram *program, HLSLGraphicsOwnerStorage storage);
typedef struct {
    bool present;
    int active_input_field; /* -1 for a literal return. */
    uint32_t input_registers;
} HLSLInactiveInputPlan;
bool hlsl_inactive_input_plan_prepare(const USILProgram *program, HLSLInactiveInputPlan *plan);
bool hlsl_inactive_input_owned_contract_digest(const USILProgram *program, uint8_t digest[32]);
/* The caller separately validates signature storage, types, masks and use. */
bool hlsl_inactive_input_semantic_supported(const DXBCSignatureElement *field);
typedef enum {
    HLSL_SAMPLED_TEXTURE_2D,
    HLSL_SAMPLED_TEXTURE_CUBE,
    HLSL_SAMPLED_TEXTURE_2D_ARRAY
} HLSLSampledTextureKind;
typedef struct {
    bool present;
    HLSLSampledTextureKind texture_kind;
    bool explicit_level;
    bool inactive_typed_inputs;
    bool packed_inputs;
    bool nan_guard;
    bool discard;
    bool material_discard;
    int coordinate_field;
    uint32_t input_registers;
    uint32_t texture_register, sampler_register;
} HLSLSampledFragmentPlan;
bool hlsl_sampled_fragment_plan_prepare(const USILProgram *program, HLSLSampledFragmentPlan *plan);
bool hlsl_sampled_fragment_admission(const HLSLEmitterContext *ctx);
bool hlsl_sampled_fragment_owned_contract_digest(const USILProgram *program, uint8_t digest[32]);
typedef struct {
    bool present;
    bool material;
    USILOpcode arithmetic_opcode;
    uint8_t arithmetic_component;
    uint8_t sampled_component;
    bool scalar_sample;
    int comparison_index;
    int discard_index;
    int output_index;
    USILOpcode comparison_opcode;
    int color_register;
    int predicate_register;
    uint8_t color_component;
    uint8_t predicate_component;
    bool literal_first;
    bool discard_on_zero;
    uint32_t threshold_bits;
} HLSLSampledDiscardPlan;
/* Decoded shape only; does not grant source, SSA, effect or quality coverage.
 * A non-NULL output is reset on entry and populated only on success. */
bool hlsl_sampled_discard_plan_prepare(const USILProgram *program, HLSLSampledDiscardPlan *plan);
/* Requires prepared CFG, dominance, SSA and use/def graphs; grants no source coverage.
 * Material fields must also agree with the current serialized authority. */
bool hlsl_sampled_discard_preflight(const HLSLEmitterContext *ctx);
bool hlsl_sampled_discard_tree_matches(const HLSLEmitterContext *ctx);
bool hlsl_sampled_discard_statement_facts(
    void *context, uint32_t unit_id, const ASTStmt *statement, HLSLSourceQualityFacts *facts);
bool hlsl_emit_sampled_discard(HLSLEmitterContext *ctx);
bool hlsl_sampled_nan_guard_preflight(const HLSLEmitterContext *ctx);
bool hlsl_emit_sampled_nan_guard(HLSLEmitterContext *ctx);
bool hlsl_format_owned_expression(HLSLEmitterContext *ctx, const ASTExpr *expression,
    ASTExpr **roots, const HLSLInstructionOwners *owners, bool function);
bool hlsl_format_owned_statement(HLSLEmitterContext *ctx,
    const ASTStmt *statement,
    ASTExpr **roots,
    const HLSLInstructionOwners *owners,
    int indent);

bool hlsl_packed_output_candidate(const USILProgram *program);
bool hlsl_packed_output_preflight(HLSLEmitterContext *ctx);
/* One direct unsigned system output in the packed vertex route. This is a
 * numeric instruction/signature proof; serialized FLOAT1 authority is checked
 * separately in the consuming context factory. Failure leaves a zero plan. */
typedef struct {
    bool present;
    int output_signature_index;
    int instruction_index;
    uint32_t source_instruction_index;
    uint8_t destination_lanes;
    int cbuffer_binding;
    uint32_t row;
    uint8_t physical_component;
    uint32_t byte_offset;
} HLSLPackedUIntOutputPlan;
bool hlsl_packed_uint_output_plan_prepare(const USILProgram *program,
    HLSLPackedUIntOutputPlan *plan);
/* Consumes the actual owned scalar material leaf on success and failure.
 * FLOAT32 to UINT32 is a numeric CAST, with the decoded output writer owner. */
ASTExpr *hlsl_packed_output_uint_expression(HLSLEmitterContext *ctx,
    int instruction, ASTExpr *source);
/* Consumes both actual owned pieces on success and failure. Interface assembly
 * has a canonical synthetic origin; neither decoded writer is widened. */
ASTExpr *hlsl_output_assembly_expression(const HLSLDomainOutputPlan *plan,
    uint64_t logical_id, ASTExpr *first, ASTExpr *second);
bool hlsl_append_position_output(HLSLEmitterContext *ctx);
/* Scratch naming only, after program/input-demand proof; never grants live
 * interface or quality authority. Ordinary preparation repeats preflight. */
bool hlsl_prepare_packed_output_preflight_names(HLSLEmitterContext *ctx);
const char *hlsl_high_level_output_field_name(const HLSLEmitterContext *ctx, int field);
bool hlsl_packed_output_owned_contract_digest(const USILProgram *program, uint8_t digest[32]);
const DXBCSignatureElement *hlsl_high_level_input_signature(
    const HLSLEmitterContext *ctx, int register_index);
const char *hlsl_high_level_input_name(const HLSLEmitterContext *ctx, int register_index);
const char *hlsl_high_level_input_field_name(const HLSLEmitterContext *ctx, int field_index);
#define HLSL_NATURAL_INPUT_FIELD_LOGICAL_ID_BASE UINT64_C(0x8000000000070000)
typedef struct {
    int field_index;
    uint32_t register_index;
    uint8_t field_mask, natural_components, result_components;
    uint8_t selected_components[4];
    uint64_t logical_value_id;
    bool packed;
} HLSLNaturalInputProjection;
/* Pure authority/projection helpers, independent of allocated names. The
 * additional shape is one parsed V/F XYZ+W or XY+ZW pair; existing unique
 * prefix fields retain their names and identities. Outputs are zero on failure. */
bool hlsl_natural_input_layout_supported(const USILProgram *program, bool *has_packed);
bool hlsl_natural_input_projection(const USILProgram *program, const DXBCOperand *operand,
    uint8_t demanded_lanes, HLSLNaturalInputProjection *projection);
bool hlsl_high_level_input_projection(const HLSLEmitterContext *ctx, const DXBCOperand *operand,
    uint8_t demanded_lanes, HLSLNaturalInputProjection *projection);
/* Append the same synthetic field name used by the raw input declaration. */
bool hlsl_raw_input_field_name(const USILProgram *program, int field_index, StringBuilder *name);
bool hlsl_natural_structured_header_matches(const HLSLEmitterContext *ctx);
bool hlsl_high_level_input_provenance(HLSLEmitterContext *ctx,
    const DXBCOperand *operand, uint8_t demanded_lanes, ASTOperandProvenance *provenance);

/* First-failure-wins diagnostic helpers.  They never allocate and are safe to
 * call while unwinding an allocation failure. */
void hlsl_emit_fail(HLSLEmitterContext* ctx, HLSLEmitStatus status,
                    HLSLEmitPhase phase, HLSLEmitReason reason);
void hlsl_emit_fail_instruction(HLSLEmitterContext* ctx,
                                HLSLEmitStatus status,
                                HLSLEmitReason reason,
                                int instruction_index,
                                int operand_index);
void hlsl_emit_fail_metadata(HLSLEmitterContext* ctx,
                             HLSLEmitStatus status,
                             HLSLEmitPhase phase,
                             HLSLEmitReason reason,
                             HLSLEmitMetadataSource source,
                             HLSLEmitMetadataKind kind,
                             int record_index, int member_index,
                             int register_index);
bool hlsl_emit_check_output(HLSLEmitterContext* ctx,
                            HLSLEmitPhase phase);

/* Single policy boundary for non-bijective, readability-only transforms
 * inferred from instruction fragments.  The separately validated full-
 * program geometry inverse does not use this permission. */
static inline bool hlsl_readability_transforms_enabled(
    const HLSLEmitterContext* ctx) {
    return ctx && ctx->emit_mode == HLSL_EMIT_MODE_READABLE;
}

static inline HLSLRegisterPermutation* hlsl_register_permutation_at(
    HLSLEmitterContext* ctx, int instruction, int reg) {
    return &ctx->inst_reg_permutation[
        (size_t)instruction * (size_t)ctx->temp_state_count + (size_t)reg];
}

static inline const HLSLRegisterPermutation*
hlsl_register_permutation_at_const(const HLSLEmitterContext* ctx,
                                   int instruction, int reg) {
    return (const HLSLRegisterPermutation*)&ctx->inst_reg_permutation[
        (size_t)instruction * (size_t)ctx->temp_state_count + (size_t)reg];
}

static inline bool* hlsl_register_scrambled_at(HLSLEmitterContext* ctx,
                                               int instruction, int reg) {
    return &ctx->inst_reg_is_scrambled[
        (size_t)instruction * (size_t)ctx->temp_state_count + (size_t)reg];
}

static inline bool hlsl_register_is_scrambled(
    const HLSLEmitterContext* ctx, int instruction, int reg) {
    return ctx->inst_reg_is_scrambled[
        (size_t)instruction * (size_t)ctx->temp_state_count + (size_t)reg];
}

extern const BuiltinVariable g_builtins[];
extern const size_t g_builtins_count;
#define G_BUILTINS_COUNT g_builtins_count

// Top-level emission phases. Each phase owns one coherent HLSL section.
void emit_comments_and_icb(HLSLEmitterContext* ctx);
void emit_cbuffers(HLSLEmitterContext* ctx);
bool hlsl_source_quality_local_cbuffer_supported(const HLSLEmitterContext *ctx, int index);
bool hlsl_source_quality_local_cbuffer_complete(const HLSLEmitterContext *ctx, int index);
bool hlsl_source_quality_cbuffer_inventory_supported(const HLSLEmitterContext *ctx);
bool hlsl_source_quality_cbuffer_inventory_complete(const HLSLEmitterContext *ctx);
bool hlsl_source_quality_named_cbuffer_supported(const HLSLEmitterContext *ctx,
    int layout_index, uint8_t *shell_authority);
bool hlsl_source_quality_packed_output_guard_active(const HLSLEmitterContext *ctx);
bool hlsl_source_quality_sampled_discard_guard_active(const HLSLEmitterContext *ctx);
/* One declaration at the final reflected register preserves an unread tail
 * within the 64 KiB $Globals shell. Complete source replay supplies coverage. */
#define HLSL_GLOBAL_TAIL_IDENTIFIER "_GlobalsLayoutEnd"
#define HLSL_GLOBAL_FIELD_LIMIT 128
bool hlsl_global_field_order(const HLSLCBufferLayout *layout, int order[HLSL_GLOBAL_FIELD_LIMIT]);
#define HLSL_GLOBAL_PREFIX_IDENTIFIER "_GlobalsLayoutPrefix"
#define HLSL_GLOBAL_SUFFIX_IDENTIFIER "_GlobalsLayoutSuffix"
bool hlsl_global_tail_supported(const HLSLEmitterContext *ctx, int index);
/* Adjacent typed fields retain implicit HLSL packing. Unread float4 arrays
 * preserve prefix/suffix rows; the exact projection excludes reads of either. */
bool hlsl_global_packing_supported(const HLSLEmitterContext *ctx, int index,
    uint32_t *prefix_rows, uint32_t *suffix_rows);
int hlsl_unity_include_global_alias_status(const TempVariable *variable);
bool hlsl_cbuffer_field_matches(const TempVariable *field, const SerializedVariable *variable,
    const DecodedVariableLayout *decoded);
bool hlsl_material_metadata_unique(const HLSLEmitterContext *ctx,
    const HLSLCBufferLayout *buffer, const TempVariable *field);
bool hlsl_source_quality_cbuffer_syntax(HLSLEmitterContext *ctx, int layout_index,
    HLSLSourceQualityCBufferDeclarationKind kind, int field_index, uint8_t authority);
void emit_cbuffer_helpers(HLSLEmitterContext* ctx);
bool build_cbuffer_emission_layouts(HLSLEmitterContext* ctx);
void free_cbuffer_emission_layouts(HLSLEmitterContext* ctx);
const HLSLCBufferLayout* get_cbuffer_emission_layout(
    const HLSLEmitterContext* ctx, int reg);
/* Borrowed field lookup rejects overlapping declarations. Natural packing
 * validates all fields, generated padding names, tail size and comparison order. */
const TempVariable *hlsl_cbuffer_field_at_byte(
    const HLSLCBufferLayout *layout, uint32_t byte_offset);
bool hlsl_cbuffer_natural_packing_supported(
    HLSLEmitterContext *ctx, const HLSLCBufferLayout *layout, bool require_cbuffer_first);
void emit_resources(HLSLEmitterContext* ctx);
bool hlsl_texture_declaration_supported(const USILTexture* texture);
bool hlsl_uav_declaration_supported(const USILUav* uav);
bool hlsl_structured_atomic_address(const USILProgram* program,
                                    const USILInstruction* instruction,
                                    int* uav_register, int* byte_offset);
bool get_structured_resource_layout(const USILProgram* program, int reg,
                                    StructuredResourceLayout* layout);
void free_structured_resource_layout(StructuredResourceLayout* layout);
void emit_io_structs(HLSLEmitterContext* ctx, const char* input_struct,
                     const char* output_struct);
void emit_entry_point_declarations(HLSLEmitterContext* ctx,
                                   const char* entry_point,
                                   const char* input_struct,
                                   const char* output_struct,
                                   const bool inputs_used[HLSL_SM5_IO_REGISTER_COUNT],
                                   const bool outputs_used[HLSL_SM5_IO_REGISTER_COUNT]);
/* Exact compiler-inverse lift for the canonical triangle edge-distance DAG.
 * The predicate checks the complete opcode/operand graph; it is independent
 * of shader names, paths, and bytecode hashes. */
bool hlsl_triangle_edge_distance_lift_matches(const USILProgram* program);
/* Exact compiler-inverse lift for the canonical six-vertex extrusion
 * geometry DAG produced by two fixed trip-count loops, object-to-clip
 * transforms, a normalized face cross product, and two explicit stream
 * cuts.  Admission checks the complete opcode/operand graph rather than an
 * asset name or bytecode digest. */
bool hlsl_extruded_triangle_lift_matches(const USILProgram* program);
/* Exact compiler inverse for the ray/box slab-intersection DAG.  The matcher
 * proves the reciprocal, paired near/far products, min/max reduction, and
 * packed three-intersection discard chain before any source lift is emitted. */
bool hlsl_ray_box_intersection_lift_matches(const USILProgram* program);
/* Exact continuation of the ray/box inverse through a three-filter volume
 * sample diamond and its normal-map unpack/saturate join.  This predicate
 * validates the complete decoded operand graph; names and asset identity are
 * deliberately outside the contract. */
bool hlsl_volume_slice_sampling_lift_matches(const USILProgram* program);
void emit_exact_structural_helpers(HLSLEmitterContext* ctx);
bool hlsl_local_identifier_conflicts(const HLSLEmitterContext *ctx, const char *candidate);
bool hlsl_prepare_matrix_index_captures(HLSLEmitterContext *ctx);
void emit_instructions(HLSLEmitterContext* ctx);
/* Private pure phase scope over the original validated stage program. The
 * destination callbacks validate and format actual stage-owned writes; omitted
 * instructions must be independently accounted for by the stage producer. */
typedef struct {
    int first_instruction;
    int end_instruction;
    /* Scope opt-in: compose pure, independently owned SSA definitions into a
     * natural vector. Each definition is materialized at its original site. */
    bool compose_disjoint_temp_lanes;
    /* Optional selected-compiler spelling for a stage-proven scalar ADD. The
     * callback retains the decoded children; it cannot reorder or reassociate
     * reads. Other scopes keep their existing source-order policy. */
    bool (*ordered_add_supported)(HLSLEmitterContext *ctx, int instruction, void *context);
    /* The HULL stage producer owns a final scalar MIN's exact declared maximum
     * and single-use output route. Its attribute reintroduces the operation;
     * the instruction remains mapped as HULL_FACTOR_CLAMP after formatting. */
    bool (*hull_factor_clamp_supported)(HLSLEmitterContext *ctx, int instruction, void *context);
    void (*assignment_span)(HLSLEmitterContext *ctx, int instruction, size_t begin,
                            size_t end, void *context);
    const HLSLInstructionOwners *omitted_instructions;
    bool (*destination_supported)(HLSLEmitterContext *ctx, int instruction, void *context);
    bool (*append_destination)(HLSLEmitterContext *ctx, int instruction, void *context);
    /* Optional typed stage reads retain their own declaration/index authority.
     * The AST factory returns an owned, unmodified value for the demanded mask. */
    bool (*source_supported)(HLSLEmitterContext *ctx, int instruction, int operand, void *context);
    ASTExpr *(*source_expression)(HLSLEmitterContext *ctx, int instruction, int operand,
                                  uint8_t mask, void *context);
    void *context;
} HLSLPureExpressionScope;
bool hlsl_emit_pure_expression_scope(HLSLEmitterContext *ctx,
                                      const HLSLPureExpressionScope *scope);
bool emit_high_level_expressions(HLSLEmitterContext* ctx);
bool emit_high_level_functions(HLSLEmitterContext *ctx);
bool hlsl_prepare_high_level_functions(HLSLEmitterContext *ctx);
ASTExpr *hlsl_float4_function_call(HLSLEmitterContext *ctx, int instruction);
bool hlsl_float4_validate_expressions(HLSLEmitterContext *ctx,
                                     unsigned uses[HLSL_HIGH_LEVEL_INSTRUCTION_LIMIT]);
bool emit_high_level_structured(HLSLEmitterContext *ctx);
/* A bounded parsed natural-width IF hint can defer the early multi-output
 * rejection. Only the complete post-analysis preflight grants admission. */
bool hlsl_natural_structured_candidate(const USILProgram *program);
/* Reuses the complete natural-width plan over already prepared CFG/SSA without
 * emitting text, changing diagnostics, or notifying quality observers. */
bool hlsl_natural_structured_preflight(HLSLEmitterContext *ctx);
/* The natural structured producer retains and independently replays its actual
 * body, return syntax and instruction map. The final check needs no analysis
 * state and runs after the last quality callback, before owned disposal. */
bool hlsl_natural_structured_body_inventory_complete(HLSLEmitterContext *ctx);
bool hlsl_natural_structured_body_inventory_matches(HLSLEmitterContext *ctx);
void hlsl_natural_structured_body_inventory_dispose(HLSLEmitterContext *ctx);
bool hlsl_signature_semantic_storage_valid(const DXBCSignatureElement *element);
void hlsl_expression_source_map_begin(HLSLEmitterContext *ctx);
/* Shared closed float4 contracts and compiler inverse AST construction. */
bool hlsl_lift_operand_is_plain(const DXBCOperand *value);
bool hlsl_instruction_resource_authority_valid(const USILProgram *program, const USILInstruction *instruction);
HLSLEmitReason hlsl_float4_program_contract(const USILProgram *program);
bool hlsl_float4_program_supported(HLSLEmitterContext *ctx);
bool emit_unity_uv_lift(HLSLEmitterContext *ctx);
bool hlsl_float4_instruction_supported(HLSLEmitterContext *ctx, int instruction);
bool hlsl_float4_append_output(HLSLEmitterContext *ctx, const DXBCOperand *destination);
ASTExpr *hlsl_float4_source_atom(HLSLEmitterContext *ctx, const DXBCOperand *source);
/* Consumes both children on success and failure. MOV expects a NULL right. */
ASTExpr *hlsl_float4_operation(HLSLEmitterContext *ctx, int instruction, ASTExpr *left,
                              ASTExpr *right);

/* Shared natural-width atoms and physical-lane projection. Structured callers
 * retain their own closed opcode/control-flow gate and prove that every TEMP
 * lane belongs to the supplied logical value, including synthetic phi values.
 * Expression-taking helpers consume their argument on success and failure. */
bool hlsl_natural_float_program_supported(HLSLEmitterContext *ctx);
HLSLEmitReason hlsl_natural_float_program_contract(const USILProgram *program);
bool hlsl_natural_float_instruction_supported(HLSLEmitterContext *ctx, int instruction);
/* Consumes every supplied child on every outcome, freeing aliased roots once
 * when rejecting them. MOV takes one child, binary operations two, and MAD
 * three; every unused child must be NULL. DP2/DP3/DP4 take two ordered vector
 * children and reduce to one actual TEMP lane. The structured planner proves
 * the natural FLOAT32 sources and lane mappings; this bounded factory reuses
 * the ordinary vector operation without any stage-specific scope callbacks. */
ASTExpr *hlsl_natural_float_operation(HLSLEmitterContext *ctx,
    int instruction, ASTExpr *owned_left, ASTExpr *owned_right, ASTExpr *owned_third);
ASTExpr *hlsl_natural_source_atom(HLSLEmitterContext *ctx, int instruction,
                                 int operand, uint8_t demanded_lanes);
/* A temporary formatting/projection view, never a replacement decoded owner.
 * Original raw continuation, one modifier extension and ABS/NEG flags must
 * agree before their fields are cleared. The nonalias output is zero on
 * failure; an output aliasing the immutable original is rejected untouched. */
bool hlsl_natural_float_source_view(const DXBCOperand *original, DXBCOperand *plain_view);
/* Consumes the unmodified FLOAT32 child on every outcome. Natural arithmetic
 * sources apply ABS then NEG exactly once after actual input/TEMP projection;
 * static FLOAT32 material reads also require current serialized field agreement.
 * IF controls, comparisons and BOOL values do not gain modifier admission.
 * hlsl_natural_source_atom applies this wrapper to its own returned atom. */
ASTExpr *hlsl_natural_float_source_modifiers(HLSLEmitterContext *ctx,
    int instruction, int operand, uint8_t demanded_lanes, ASTExpr *owned_expression);
ASTExpr *hlsl_project_logical_temp(HLSLEmitterContext *ctx, ASTExpr *owned_expression,
    uint8_t producer_mask, unsigned natural_width, const DXBCOperand *source,
    uint8_t demanded_lanes, int consumer_instruction);
ASTExpr *hlsl_instruction_logical_expression(HLSLEmitterContext *ctx,
    ASTExpr *owned_expression, int instruction, uint8_t lanes, unsigned width);

/* Reuse the existing geometry control-use/dominance proof. The legacy policy
 * permits its established multiple IF/BREAKC nonzero uses. The scalar float
 * comparison wrapper instead proves one IF NZ/Z use and no phi, relative,
 * transport or numeric uses of the actual singleton TEMP SSA definition. */
bool hlsl_predicate_control_only(const HLSLEmitterContext *ctx,
    int definition, int ssa);
bool hlsl_scalar_comparison_predicate_supported(const HLSLEmitterContext *ctx,
    int definition, int *if_instruction);
/* Consumes both children on every outcome. The structured planner supplies
 * scalar FLOAT32 atoms/projections from its closed natural source contract;
 * this helper owns the actual LT/GE/EQ/NE BOOL writer and physical lane. */
ASTExpr *hlsl_scalar_comparison_expression(HLSLEmitterContext *ctx,
    int definition, ASTExpr *owned_left, ASTExpr *owned_right);

bool hlsl_expression_identifiers_available(HLSLEmitterContext* ctx, size_t source_start);
bool hlsl_format_single_pixel_return(HLSLEmitterContext* ctx,
                                     const DXBCSignatureElement* element,
                                     char* text, size_t capacity);
void emit_return_block(HLSLEmitterContext* ctx);

/* Complete, source-backed tessellation compiler inverses. Hull/domain stages
 * outside these exact structural contracts remain fail-closed. */
bool hlsl_exact_tessellation_lift_matches(const USILProgram* program);
bool hlsl_emit_exact_tessellation_stage(HLSLEmitterContext* ctx,
                                        const char* entry_point);
bool hlsl_output_field_name(HLSLEmitterContext* ctx,
                            const DXBCSignatureElement* element,
                            int element_index, char* name,
                            size_t name_size);

// Deterministic dataflow and pattern analysis (hlsl_emitter_analysis.c)
bool RunAnalysisPasses(HLSLEmitterContext* ctx);
bool build_cbuffer_register_map(HLSLEmitterContext* ctx);
bool build_sampler_name_map(HLSLEmitterContext* ctx);
const USILTexture *hlsl_instruction_texture(const USILProgram *program,
    const USILInstruction *instruction, int resource_operand_index);
bool hlsl_texture_sample_opcode(USILOpcode opcode);
bool hlsl_texture_sample_supported(HLSLEmitterContext *ctx, int instruction);
bool hlsl_source_quality_resource_inventory_complete(const HLSLEmitterContext *ctx);
bool hlsl_high_level_name_available(const HLSLEmitterContext *ctx, const char *name);
bool hlsl_allocate_interface_name(HLSLEmitterContext *ctx, const char *base, char destination[96]);
bool hlsl_high_level_hull_source_supported(const USILProgram *program, HLSLEmitMode mode);
bool hlsl_high_level_hull_join_supported(const USILProgram *program, HLSLEmitMode mode);
bool hlsl_emit_high_level_hull_join(HLSLEmitterContext *ctx);
bool hlsl_high_level_patch_domain_supported(const USILProgram *program, HLSLEmitMode mode);
bool hlsl_emit_high_level_patch_domain(HLSLEmitterContext *ctx);
bool hlsl_hull_phase_return_owned(const USILProgram *program, int instruction);
bool hlsl_hull_factor_clamp_origin_matches(const HLSLExpressionOrigin *origin,
    const USILProgram *program, const char *source);
bool hlsl_hull_factor_clamp_map_kinds_match(const HLSLExpressionSourceMap *map, const USILProgram *program);
bool hlsl_hull_factor_clamp_origins_equal(const HLSLHullFactorClampOrigin *left,
                                         const HLSLHullFactorClampOrigin *right);
bool hlsl_emit_high_level_hull_stage(HLSLEmitterContext *ctx);
/* Always consumes all supplied expressions, including on failure. Parameters
 * are absent for Sample, one for level/bias, and two for gradients. */
ASTExpr *hlsl_texture_sample_expression(HLSLEmitterContext *ctx, int instruction,
                                       ASTExpr *coordinates, ASTExpr *parameter,
                                       ASTExpr *second_parameter);
/* A proved material-discard sample's semantic component; always consumes coordinates. */
ASTExpr *hlsl_texture_sample_component_expression(HLSLEmitterContext *ctx, int instruction,
    ASTExpr *coordinates);
void free_sampler_name_map(HLSLEmitterContext* ctx);
void get_sampler_usage(const USILProgram *program, int sampler_reg,
                       bool *uses_regular, bool *uses_comparison);
typedef void* (*HLSLCallocFunction)(size_t count, size_t element_size);
bool allocate_hlsl_generation_state(HLSLEmitterContext* ctx,
                                    HLSLCallocFunction allocate_zeroed);
void free_hlsl_generation_state(HLSLEmitterContext* ctx);
bool analyze_live_ranges(HLSLEmitterContext* ctx);
int hlsl_instruction_generation(HLSLEmitterContext* ctx, bool destination,
                                int instruction, int reg);
int hlsl_register_max_generation(HLSLEmitterContext* ctx, int reg);
void detect_readable_screen_pos_pattern(HLSLEmitterContext* ctx);
void PreScanSwizzleDecomposition(HLSLEmitterContext* ctx);
void PreScanScrambledRegisters(HLSLEmitterContext* ctx);
void detect_signed_modulo_pattern(HLSLEmitterContext* ctx);
void detect_loop_patterns(HLSLEmitterContext* ctx);
void detect_cross_product_patterns(HLSLEmitterContext* ctx);
void detect_reused_multiply_expressions(HLSLEmitterContext* ctx);
void hlsl_detect_shared_fragment_products(HLSLEmitterContext *ctx);
/* Revalidate a registered product consumer against its unique bounded producer,
 * current SSA factors, dominance and packed component map. Does not mutate plans. */
bool hlsl_shared_product_consumer_matches(HLSLEmitterContext *ctx, int instruction);
void hlsl_detect_response_operand_order(HLSLEmitterContext *ctx);
/* Proves a raw scalar complement feeding a saturated accumulation. A false
 * integer identity keeps FXC from reassociating these decoded additions. */
bool hlsl_response_fences_saturated_complement(HLSLEmitterContext *ctx, int instruction);
/* Preserves a float RGB sample product before a uniform or sampled bias MAD.
 * The vector fence is false for every input bit pattern. */
bool hlsl_response_fences_sampled_color(HLSLEmitterContext *ctx, int instruction);
typedef enum {
    HLSL_LAYERED_RESPONSE_NONE,
    HLSL_LAYERED_RESPONSE_SWAP,
    HLSL_LAYERED_RESPONSE_FENCE,
    HLSL_LAYERED_RESPONSE_UNIT_MAD
} HLSLLayeredResponseAction;
/* Source-only inverses for a bounded two-layer screen blend. Requires current
 * parsed CFG/SSA, ownership and raw temporary storage; never claims instructions. */
HLSLLayeredResponseAction hlsl_response_layered_action(HLSLEmitterContext *ctx, int instruction);
/* Preserve the packed derivative interval following a proved two-layer blend.
 * Requires the complete prefix and scalar/paired SSA links in raw storage. */
bool hlsl_response_fences_layered_derivative(HLSLEmitterContext *ctx, int instruction);
void detect_surface_tangent_frame(HLSLEmitterContext* ctx);
void detect_indexed_face_basis(HLSLEmitterContext* ctx);
bool build_component_provenance(HLSLEmitterContext* ctx);
void free_component_provenance(HLSLEmitterContext* ctx);
const HLSLComponentProvenance *get_component_provenance(
    const HLSLEmitterContext *ctx, int state, int reg, int component);
bool component_value_unchanged(const HLSLEmitterContext *ctx, int reg,
                               int component, int first_state,
                               int second_state);
bool analyze_semantic_lifts(HLSLEmitterContext* ctx);
void free_semantic_lifts(HLSLEmitterContext* ctx);
bool emit_semantic_lift_before(HLSLEmitterContext* ctx, int instruction);
void emit_semantic_prelude(HLSLEmitterContext* ctx);
void emit_semantic_lift_after(HLSLEmitterContext* ctx, int instruction);
int semantic_alpha_clip_first_operand(const HLSLEmitterContext *ctx,
                                      int multiply_instruction);
bool semantic_instruction_has_flag(const HLSLEmitterContext *ctx,
                                   int instruction, unsigned int flag);
int semantic_binary_operand_order(const HLSLEmitterContext *ctx,
                                  int instruction);
bool semantic_truthiness_condition_alias(HLSLEmitterContext *ctx,
                                   int instruction, int operand,
                                   int component, char *alias,
                                   size_t alias_size);
bool is_register_decomposed(HLSLEmitterContext* ctx, int regIdx);
bool is_increment_of(const USILInstruction *inst, const DXBCOperand *loop_counter);

// Instruction Translation (hlsl_emitter_ops.c)
void hlsl_emit_instruction(HLSLEmitterContext* ctx, const USILInstruction* inst);

// Helper Query functions (hlsl_emitter_metadata.c)
uint32_t get_var_occupied_regs(uint32_t is_matrix, uint32_t rows, uint32_t matrix_array_size);
bool resolve_variable_info(const SerializedProgramParameters* params, const char* var_name, uint32_t* out_dim, uint32_t* out_byte_offset, bool* out_is_matrix_or_array);
bool resolve_variable_layout_ctx(const HLSLEmitterContext* ctx,
                                 const char* var_name,
                                 DecodedVariableLayout* out_layout);
/* Shared metadata-backed material atoms. Stage scopes retain their own operand,
 * phase and scalar-width admission; these helpers never grant stage authority. */
/* Scoped serialized-field proofs; these inspect existing layouts and allocate
 * neither source nor AST nodes. They never grant declaration-quality coverage. */
bool hlsl_packed_uint_material_supported(HLSLEmitterContext *ctx,
    const HLSLPackedUIntOutputPlan *plan);
bool hlsl_position_output_material_supported(HLSLEmitterContext *ctx,
    const HLSLPositionOutputPlan *plan);
bool hlsl_material_source_supported(const HLSLEmitterContext *ctx,
                                    const DXBCOperand *source, uint8_t lanes);
/* Adds current serialized field identity/type agreement to the prepared lookup. */
bool hlsl_material_source_metadata_matches(const HLSLEmitterContext *ctx,
    const DXBCOperand *source, uint8_t lanes);
ASTExpr *hlsl_material_source_expression(HLSLEmitterContext *ctx, int instruction,
                                         int operand, uint8_t lanes);
int resolve_variable_type(const HLSLEmitterContext* ctx, const char* var_name);
bool resolve_variable_is_matrix(const HLSLEmitterContext* ctx, const char* var_name);
bool resolve_variable_is_row_major(const HLSLEmitterContext* ctx, const char* var_name);
const char* get_cbuffer_name_from_map(const HLSLEmitterContext* ctx, int cb_reg);
const char* get_cbuffer_name(const SerializedProgramParameters* params, int cb_reg);
const char* resolve_cb_variable_ctx(const HLSLEmitterContext* ctx, int cb_reg, int float4_offset, int component_hint, int* out_var_offset);
const char* resolve_cb_variable(const SerializedProgramParameters* params, int cb_reg, int float4_offset, int component_hint, int* out_var_offset);
/* Resolves exactly one serialized SRV binding of the requested Unity kind.
 * TEXTURE and BUFFER share D3D's t-register namespace but are distinct
 * reflection records.  A missing binding is successful with *out_name NULL;
 * malformed or duplicate authority fails. */
bool resolve_srv_name(const SerializedProgramParameters* params, int reg_idx,
                      SerializedResourceType bind_type,
                      const char** out_name);
/* Applies the stage-parameters-first authority rule without allowing an
 * invalid stage record to fall through to common parameters. */
bool resolve_srv_name_ctx(const HLSLEmitterContext* ctx, int reg_idx,
                          SerializedResourceType bind_type,
                          const char** out_name);
/* Texture-only compatibility query for sampling paths and focused tests.
 * Ambiguous or malformed texture authority returns NULL. */
const char* resolve_texture_name(const SerializedProgramParameters* params,
                                 int reg_idx);
/* Resolves an exact, malloc-owned HLSL sampler identifier. Serialized inline
 * state outranks texture pairing. A successful unresolved/ambiguous texture
 * lookup returns true with *out_name == NULL; malformed inline authority
 * returns false. */
bool resolve_sampler_name(const SerializedProgramParameters* params,
                          int reg_idx, char** out_name);
const char* resolve_uav_name(const SerializedProgramParameters* params, int reg_idx);
bool is_unity_builtin_cbuffer(const char* name);
bool is_unity_builtin_variable_ex(const char* var_name,
                                  const SerializedProgramParameters* common_params);
const char* resolve_builtin_cb_name_for_reg(const SerializedProgramParameters* params, int cb_reg);

// Formatting / Printing Helpers (hlsl_emitter_format.c)
void sb_append_spaces(StringBuilder* sb, int count);
bool format_float(float f, char* buf, size_t buf_sz);
bool format_immediate_hlsl_masked(const DXBCOperand* op, bool isInt,
                                  bool isUint, int write_mask, char* buf,
                                  size_t buf_sz);
bool format_immediate_hlsl(const DXBCOperand* op, bool isInt, bool isUint,
                           char* buf, size_t buf_sz);
bool format_swizzle_hlsl(const DXBCOperand* op, int write_mask,
                         bool preserve_vector, char* buf, size_t buf_sz);
const char* get_packoffset_suffix(uint32_t byte_offset);
bool format_cb_swizzle(const DXBCOperand* op, uint32_t dim,
                       uint32_t byte_offset, int write_mask,
                       bool preserve_vector, char* buf, size_t buf_sz);
bool format_operand_hlsl_sb(HLSLEmitterContext* ctx, const DXBCOperand* op,
                            bool isInt, bool isUint, int write_mask,
                            bool preserve_vector, StringBuilder* output);
void format_operand_hlsl(HLSLEmitterContext* ctx, const DXBCOperand* op, bool isInt, bool isUint, int write_mask, bool preserve_vector, char* buf, size_t buf_sz);
bool format_dest_operand_hlsl_sb(HLSLEmitterContext* ctx,
                                 const DXBCOperand* op, bool isInt,
                                 bool isUint, int write_mask,
                                 bool preserve_vector,
                                 StringBuilder* output);
void format_dest_operand_hlsl(HLSLEmitterContext* ctx, const DXBCOperand* op, bool isInt, bool isUint, int write_mask, bool preserve_vector, char* buf, size_t buf_sz);

// Common utilities/predicates (hlsl_emitter_utils.c)
#if defined(__GNUC__) || defined(__clang__)
#define DXBC_PRINTF_FORMAT(format_index, first_argument) \
  __attribute__((format(printf, format_index, first_argument)))
#else
#define DXBC_PRINTF_FORMAT(format_index, first_argument)
#endif
bool hlsl_format_checked(HLSLEmitterContext* ctx, char* buf, size_t buf_sz,
                         const char* format, ...)
    DXBC_PRINTF_FORMAT(4, 5);
bool hlsl_copy_checked(HLSLEmitterContext* ctx, char* buf, size_t buf_sz,
                       const char* value);
const char* get_type_str(uint32_t comp_type, int components);
uint32_t hlsl_output_register_component_type(const USILProgram* program,
                                             uint32_t register_index);
/* Numeric type of the ordinary entry's local word carrier; mixed fields use
 * float, homogeneous fields retain their type, missing/invalid fields return 0. */
uint32_t hlsl_input_register_carrier_type(const USILProgram *program, uint32_t register_index);
unsigned hlsl_output_word_mask(const HLSLEmitterContext *ctx, uint32_t register_index);
bool hlsl_output_uses_word_storage(
    const HLSLEmitterContext *ctx, const DXBCOperand *operand, int write_mask);
/* Formats one written ordinary vertex signature field, preserving raw integer
 * lanes and homogeneous native backing. Failure marks the output builder. */
bool hlsl_format_vertex_output_value(HLSLEmitterContext *ctx,
    const DXBCSignatureElement *field,
    uint8_t written_mask,
    char *text,
    size_t size);
int get_mask_component_count(int mask);
bool is_mask_non_contiguous(int mask);
bool has_non_contiguous_swizzle(const DXBCOperand* op, int write_mask);
bool is_signed_int_op(USILOpcode opcode);
bool is_unsigned_int_op(USILOpcode opcode);
const char* get_cast_type_str(const char* base_type, int comps);
bool is_replicate_swizzle(const DXBCOperand* op);
bool is_operand_scalar(const DXBCOperand* op, const SerializedProgramParameters* params);
int get_operand_priority(const DXBCOperand* op);
bool is_non_canonical_add(const DXBCOperand* op0, const DXBCOperand* op1);
bool is_register_program_output(HLSLEmitterContext* ctx, int reg_idx);
bool is_scalar_integer_op(USILOpcode op);
bool is_componentwise_op(USILOpcode op);
bool is_cross_product_pattern(const USILProgram *program, int idx, int *out_op1_reg, int *out_op2_reg);
bool inst_writes_to_dest(const USILInstruction* inst);
HLSLBackingStorage hlsl_operand_backing_storage(
    const HLSLEmitterContext* ctx, const DXBCOperand* operand,
    int write_mask, bool destination);
void format_native_operand_hlsl(HLSLEmitterContext* ctx,
                                const DXBCOperand* operand, int write_mask,
                                bool preserve_vector, char* buffer,
                                size_t buffer_size);
bool format_native_operand_hlsl_sb(HLSLEmitterContext* ctx,
                                   const DXBCOperand* operand,
                                   int write_mask, bool preserve_vector,
                                   StringBuilder* output);
void format_native_dest_operand_hlsl(HLSLEmitterContext* ctx,
                                     const DXBCOperand* operand,
                                     int write_mask, bool preserve_vector,
                                     char* buffer, size_t buffer_size);
bool format_native_dest_operand_hlsl_sb(HLSLEmitterContext* ctx,
                                        const DXBCOperand* operand,
                                        int write_mask,
                                        bool preserve_vector,
                                        StringBuilder* output);
HLSLExpressionKind hlsl_instruction_expression_kind(
    const HLSLEmitterContext* ctx, const USILInstruction* instruction);
bool hlsl_retarget_expression_for_storage(
    HLSLEmitterContext* ctx, HLSLExpressionKind expression_kind,
    HLSLBackingStorage destination_storage, char* expression);
/* Independent instruction scope, with original global semantic/raw owners.
 * Out-of-scope instructions have no block or reaching temporary definition. */
bool build_control_flow_graph_range(HLSLEmitterContext *ctx, int first_instruction,
                                     int end_instruction);
bool build_control_flow_graph(HLSLEmitterContext* ctx);
bool instructions_have_unambiguous_path(const HLSLEmitterContext* ctx,
                                        int first, int second);
void free_control_flow_graph(HLSLEmitterContext* ctx);
bool analyze_lane_value_types(HLSLEmitterContext* ctx);
bool build_hlsl_use_def_graph(HLSLEmitterContext* ctx);
int hlsl_operand_definition(const HLSLEmitterContext* ctx, int instruction,
                            int operand, int component);
unsigned int hlsl_definition_use_count(const HLSLEmitterContext* ctx,
                                       int instruction, int component);
void free_hlsl_use_def_graph(HLSLEmitterContext* ctx);
unsigned int get_lane_value_facts(const HLSLEmitterContext* ctx, int state,
                                  int reg, int component);
unsigned int get_operand_value_facts(const HLSLEmitterContext* ctx,
                                     int instruction, int operand,
                                     int component);
void free_lane_value_types(HLSLEmitterContext* ctx);
bool build_hlsl_storage_plan(HLSLEmitterContext* ctx);
bool temp_register_requires_raw_storage(const HLSLEmitterContext* ctx,
                                        int reg);
void free_hlsl_storage_plan(HLSLEmitterContext* ctx);
/* Claims a bounded contiguous compiler replacement only if every instruction
 * remains unclaimed. Failure preserves claims, skips, and conflict counts. */
bool hlsl_compiler_claim_region(HLSLEmitterContext *ctx, int first, int last);
/* Same ownership check without suppressing physical instructions. */
bool hlsl_compiler_reserve_region(HLSLEmitterContext *ctx, int first, int last);
bool analyze_d3dcompiler_model(HLSLEmitterContext* ctx);
bool build_d3dcompiler_model(HLSLEmitterContext* ctx);
const LoopOptimizationInfo* hlsl_typed_loop_bound_for_instruction(
    const HLSLEmitterContext* ctx, int instruction,
    HLSLTypedLoopBoundPhase* out_phase);
bool compiler_add_uses_mad(const USILInstruction* instruction);
bool compiler_float_truthiness_comparison(
    const USILProgram *program, const USILInstruction *instruction);
bool hlsl_compiler_displacement_add_reverses_source(const HLSLEmitterContext *ctx, int index);
bool hlsl_compiler_product_reverses_source(const USILProgram *program, int instruction);
bool hlsl_compiler_threshold_derivative_product_preserves_source(
    const USILProgram *program, int instruction);
bool hlsl_compiler_shared_cbuffer_product_preserves_source(
    const USILProgram *program, int instruction);
bool compiler_model_swaps_binary_operands(const HLSLEmitterContext* ctx,
                                          int instruction);
bool compiler_model_preserves_vector_output(const HLSLEmitterContext* ctx,
                                            int instruction);
bool hlsl_compiler_tangent_frame_matches(const USILProgram* program,
                                         int instruction);
bool hlsl_compiler_screen_position_matches(const USILProgram* program,
                                           int clip_instruction,
                                           int* out_screen_instruction);
bool hlsl_compiler_lobe_response_matches(const USILProgram *program, int instruction);
bool emit_compiler_lobe_response(HLSLEmitterContext *ctx, int instruction);
bool hlsl_compiler_sampled_color_output_matches(const USILProgram *program);
bool emit_compiler_sampled_color_output(HLSLEmitterContext *ctx, int instruction);
bool hlsl_compiler_literal_vector_output_matches(const USILProgram *program, int instruction);
bool hlsl_compiler_blend_difference_preserves_product(const USILProgram *program, int instruction);
bool hlsl_compiler_half_color_boundary_matches(const USILProgram *program, int instruction);
bool hlsl_compiler_half_gradient_boundary_matches(const USILProgram *program, int instruction);
/* True only when the original scalar-temp lanes have no read before their
 * overwrite on any path from start, using a current full-program CFG. */
bool hlsl_compiler_temp_lanes_dead_in_cfg(
    const HLSLEmitterContext *ctx, int start, int reg, unsigned int lanes);
/* Exact TEMP lane masks using validated operand roles, including relative
 * indices. Outputs are cleared on entry and may be partial on failure. */
bool hlsl_compiler_temp_access_masks(const USILProgram *program,
    const USILInstruction *instruction, int reg, unsigned int *reads, unsigned int *writes);
bool hlsl_compiler_tent_filter_matches(const USILProgram *program, int instruction);
void emit_compiler_tent_helpers(HLSLEmitterContext *ctx);
bool emit_compiler_tent_filter(HLSLEmitterContext *ctx, int instruction);
bool hlsl_compiler_dot_sum_triplet_matches(const USILProgram *program, int instruction);
bool emit_compiler_dot_sum_triplet(HLSLEmitterContext *ctx, int instruction);
bool hlsl_compiler_stereo_screen_position_matches(const USILProgram *program, int instruction);
bool hlsl_compiler_scratch_stereo_screen_position_matches(const USILProgram *program, int instruction);
bool hlsl_compiler_split_stereo_screen_position_matches(const USILProgram *program, int instruction);
bool hlsl_compiler_paired_screen_position_matches(const USILProgram *program, int instruction);
/* Four-instruction projection with independent dead scratch lanes, current
 * vertex CFG/SSA, and complete ordinary recompile-mode ownership. */
bool hlsl_compiler_single_screen_position_matches(HLSLEmitterContext *ctx, int instruction);
/* On success, the optional output receives the later projection MUL index.
 * A rejected candidate leaves it unchanged. */
bool hlsl_compiler_interleaved_paired_screen_position_matches(
    const USILProgram *program, int instruction, int *projection_instruction);
bool hlsl_compiler_interleaved_stereo_screen_position_matches(
    const USILProgram *program, int instruction, int *projection_instruction);
bool hlsl_compiler_paired_stereo_screen_position_matches(const USILProgram *program, int instruction);
bool hlsl_compiler_aliased_stereo_screen_position_matches(const USILProgram *program, int instruction);
bool hlsl_compiler_split_matrix_transform_matches(
    const USILProgram* program, int clip_instruction,
    int* out_world_instruction);
bool hlsl_compiler_cross_product_mul_reverses_source(
    const USILProgram* program, int instruction);
bool emit_compiler_split_matrix_transform(HLSLEmitterContext* ctx,
                                          int instruction);
bool emit_compiler_tangent_frame_lowering(HLSLEmitterContext* ctx,
                                          int instruction);
bool emit_compiler_screen_position_lowering(HLSLEmitterContext* ctx,
                                            int instruction);
void free_d3dcompiler_model(HLSLEmitterContext* ctx);
void get_signature_swizzle(const DXBCSignatureElement* el, char* out_swizzle, size_t max_sz);
uint8_t hlsl_output_written_mask(const USILProgram* program,
                                 const DXBCSignatureElement* element);
void emit_copy_back_outputs(HLSLEmitterContext* ctx, bool first_line_already_indented);
const DXBCSignatureElement* find_matching_output_signature(const USILProgram* program, uint32_t register_id, int mask);
#endif // HLSL_EMITTER_INTERNAL_H
