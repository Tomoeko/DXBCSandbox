if(BUILD_TESTING)
    set(DXBCSANDBOX_REGRESSION_CORPUS ""
        CACHE FILEPATH
        "Exact pinned Unity Shader bundle used by regression-corpus tests")

    set(_dxbc_has_regression_corpus OFF)
    if(NOT "${DXBCSANDBOX_REGRESSION_CORPUS}" STREQUAL "")
        get_filename_component(_dxbc_regression_corpus
            "${DXBCSANDBOX_REGRESSION_CORPUS}" ABSOLUTE
            BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
        if(NOT EXISTS "${_dxbc_regression_corpus}" OR
           IS_DIRECTORY "${_dxbc_regression_corpus}")
            message(FATAL_ERROR
                "DXBCSANDBOX_REGRESSION_CORPUS must name the pinned "
                "regression bundle file: "
                "${_dxbc_regression_corpus}")
        endif()
        set(_dxbc_has_regression_corpus ON)
        message(STATUS
            "DXBCSandbox: regression corpus=${_dxbc_regression_corpus}")
    else()
        message(STATUS
            "DXBCSandbox: regression-corpus tests disabled; set "
            "DXBCSANDBOX_REGRESSION_CORPUS to the exact pinned fixture "
            "to enable them")
    endif()

    # Manual, argument-driven inspection utilities. They are portable but are
    # intentionally not registered with CTest because they need corpus paths.
    add_executable(test_parser tests/test_parser.c)
    target_link_libraries(test_parser PRIVATE dxbc_core dxbc_build_options)

    add_executable(test_roundtrip tests/test_roundtrip.c)
    target_link_libraries(test_roundtrip PRIVATE dxbc_core dxbc_build_options)

    add_executable(test_unity_include_scan_units
        tests/test_unity_include_scan_units.c src/compiler/unity_include_scan.c)
    target_include_directories(test_unity_include_scan_units PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(test_unity_include_scan_units PRIVATE dxbc_build_options)
    add_test(NAME unity_include_scan_units COMMAND test_unity_include_scan_units)

    add_executable(test_bundle_corpus tests/test_bundle_corpus.c)
    target_link_libraries(test_bundle_corpus PRIVATE
        dxbc_core dxbc_build_options)

    # Manual released-input dependency/source replay, with no exported source bank.
    add_executable(catalog_dependencies_probe tests/probes/catalog_dependencies_probe.c)
    target_include_directories(catalog_dependencies_probe PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(catalog_dependencies_probe PRIVATE dxbc_core dxbc_build_options)

    function(dxbc_add_core_test target source test_name)
        add_executable(${target} ${source})
        target_include_directories(${target} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(${target} PRIVATE dxbc_core dxbc_build_options)
        add_test(NAME ${test_name} COMMAND ${target})
    endfunction()

    dxbc_add_core_test(test_shader_common_units
        tests/test_shader_common_units.c shader_common_units)
    dxbc_add_core_test(test_shader_2022_profile_units
        tests/test_shader_2022_profile_units.c shader_2022_profile_units)
    target_sources(test_shader_2022_profile_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_shader_2022_profile_units PRIVATE
        DXBC_STAGE_PROFILE_SCHEMA="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/unity2022_stage_profile/controlled.schema.b64"
        DXBC_STAGE_PROFILE_OBJECT="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/unity2022_stage_profile/controlled.object.b64")
    dxbc_add_core_test(test_shader_runtime_capture_units
        tests/test_shader_runtime_capture_units.c shader_runtime_capture_units)
    target_link_libraries(test_shader_runtime_capture_units PRIVATE UnityCommon::test_support)
    dxbc_add_core_test(test_executable_resource_integration
        tests/test_executable_resource_integration.c
        executable_resource_integration)
    set(_dxbc_resource_test_bin
        "${CMAKE_CURRENT_BINARY_DIR}/resource-layout/bin")
    set_target_properties(test_executable_resource_integration PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_dxbc_resource_test_bin}")
    foreach(_dxbc_config ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER "${_dxbc_config}" _dxbc_config_upper)
        set_target_properties(test_executable_resource_integration PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY_${_dxbc_config_upper}"
            "${_dxbc_resource_test_bin}")
    endforeach()
    set(_dxbc_resource_test_share
        "${CMAKE_CURRENT_BINARY_DIR}/resource-layout/share/dxbc-sandbox/unity/Editor")
    file(MAKE_DIRECTORY "${_dxbc_resource_test_share}")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/unity/Editor/DXBCShaderImportGate.cs"
        "${_dxbc_resource_test_share}/DXBCShaderImportGate.cs" COPYONLY)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/unity/Editor/DXBCShaderBundleGate.cs"
        "${_dxbc_resource_test_share}/DXBCShaderBundleGate.cs" COPYONLY)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/unity/Editor/DXBCFiniteVisualGate.cs"
        "${_dxbc_resource_test_share}/DXBCFiniteVisualGate.cs" COPYONLY)

    dxbc_add_core_test(test_unity_player_shader_caps_units
        tests/test_unity_player_shader_caps_units.c
        unity_player_shader_caps_units)
    dxbc_add_core_test(test_compute_shader_object_units
        tests/test_compute_shader_object_units.c compute_shader_object_units)
    dxbc_add_core_test(test_unity_compute_binary_units
        tests/test_unity_compute_binary_units.c unity_compute_binary_units)
    dxbc_add_core_test(test_unity_compute_domain_units
        tests/test_unity_compute_domain_units.c unity_compute_domain_units)
    dxbc_add_core_test(test_unity_compute_verifier_units
        tests/test_unity_compute_verifier_units.c unity_compute_verifier_units)
    dxbc_add_core_test(test_compute_usil_units
        tests/test_compute_usil_units.c compute_usil_units)
    dxbc_add_core_test(test_compute_source_candidate_units
        tests/test_compute_source_candidate_units.c compute_source_candidate_units)
    dxbc_add_core_test(test_compute_candidate_publication_units
        tests/test_compute_candidate_publication_units.c compute_candidate_publication_units)
    target_link_libraries(test_compute_candidate_publication_units PRIVATE UnityCommon::test_support)
    dxbc_add_core_test(test_material_object_units
        tests/test_material_object_units.c material_object_units)
    target_compile_definitions(test_material_object_units PRIVATE
        MATERIAL_OBJECT_TEST_SCHEMA_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
    dxbc_add_core_test(test_material_yaml_units
        tests/test_material_yaml_units.c material_yaml_units)
    dxbc_add_core_test(test_unity_texture_object_units
        tests/test_unity_texture_object_units.c unity_texture_object_units)
    if(_dxbc_has_regression_corpus)
        dxbc_add_core_test(test_shader_catalog_batch_units
            tests/test_shader_catalog_batch_units.c
            shader_catalog_batch_units)
        target_link_libraries(test_shader_catalog_batch_units PRIVATE
            UnityCommon::test_support)
        target_compile_definitions(test_shader_catalog_batch_units PRIVATE
            DXBC_TEST_PLAYER_SCHEMA_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry"
            DXBC_TEST_SHADER_BUNDLE="${_dxbc_regression_corpus}")
        dxbc_add_core_test(test_shader_batch_meta_units
            tests/test_shader_batch_meta_units.c shader_batch_meta_units)
        target_compile_definitions(test_shader_batch_meta_units PRIVATE
            DXBC_TEST_PLAYER_SCHEMA_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry"
            DXBC_TEST_SHADER_BUNDLE="${_dxbc_regression_corpus}")
        dxbc_add_core_test(test_material_catalog_batch_units
            tests/test_material_catalog_batch_units.c
            material_catalog_batch_units)
        target_compile_definitions(test_material_catalog_batch_units PRIVATE
            DXBC_TEST_PLAYER_SCHEMA_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry"
            DXBC_TEST_SHADER_BUNDLE="${_dxbc_regression_corpus}")
    endif()
    dxbc_add_core_test(test_verification_scope_units
        tests/test_verification_scope_units.c verification_scope_units)
    dxbc_add_core_test(test_whole_shader_certificate_units
        tests/test_whole_shader_certificate_units.c
        whole_shader_certificate_units)
    dxbc_add_core_test(test_whole_shader_subject_evidence_units
        tests/test_whole_shader_subject_evidence_units.c
        whole_shader_subject_evidence_units)
    dxbc_add_core_test(test_release_shader_evidence_units
        tests/test_release_shader_evidence_units.c release_shader_evidence_units)
    target_link_libraries(test_release_shader_evidence_units PRIVATE UnityCommon::test_support)
    target_compile_definitions(test_release_shader_evidence_units PRIVATE
        DXBC_RELEASE_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/release_shader/empty.assets"
        DXBC_RELEASE_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
    dxbc_add_core_test(test_shader_catalog_dependencies_units
        tests/test_shader_catalog_dependencies_units.c shader_catalog_dependencies_units)
    target_link_libraries(test_shader_catalog_dependencies_units PRIVATE UnityCommon::test_support)
    target_compile_definitions(test_shader_catalog_dependencies_units PRIVATE
        DXBC_DEPENDENCIES_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/release_shader/empty.assets"
        DXBC_DEPENDENCIES_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
    if(_dxbc_has_regression_corpus)
        dxbc_add_core_test(test_release_shader_object_certificate_units
            tests/test_release_shader_object_certificate_units.c
            release_shader_object_certificate_units)
        target_compile_definitions(
            test_release_shader_object_certificate_units PRIVATE
            DXBC_TEST_PLAYER_SCHEMA_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry"
            DXBC_TEST_SHADER_BUNDLE="${_dxbc_regression_corpus}")
        dxbc_add_core_test(test_release_shader_certificate_job_units
            tests/test_release_shader_certificate_job_units.c
            release_shader_certificate_job_units)
        target_compile_definitions(
            test_release_shader_certificate_job_units PRIVATE
            DXBC_TEST_PLAYER_SCHEMA_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry"
            DXBC_TEST_SHADER_BUNDLE="${_dxbc_regression_corpus}")
    endif()

    if(DXBCSANDBOX_BUILD_ASSET_CLI)
        add_executable(test_cli_shaderlab_candidate_units
            tests/test_cli_shaderlab_candidate_units.c src/cli/shaderlab_lift_cli.c
            tests/test_shaderlab_fixture.c)
        target_include_directories(test_cli_shaderlab_candidate_units PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(test_cli_shaderlab_candidate_units PRIVATE
            CLI_CANDIDATE_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin")
        # Compile this adapter without the optional native verifier even when
        # the surrounding build enables it, so the portable route stays tested.
        target_link_libraries(test_cli_shaderlab_candidate_units PRIVATE dxbc_core dxbc_build_options)
        add_test(NAME cli_shaderlab_candidate_units COMMAND test_cli_shaderlab_candidate_units)

        add_executable(test_cli_extract_report_units
            tests/test_cli_extract_report_units.c src/cli/shaderlab_lift_cli.c)
        target_include_directories(test_cli_extract_report_units PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_cli_extract_report_units PRIVATE
            ${_dxbc_asset_cli_library} dxbc_build_options)
        add_test(NAME cli_extract_report_units COMMAND test_cli_extract_report_units)
        if(DXBCSANDBOX_BUILD_UNITY_COMPILER)
            target_compile_definitions(test_cli_extract_report_units PRIVATE DXBCSANDBOX_CLI_UNITY_COMPILER=1)
        endif()
        add_test(NAME shader_cli_help
            COMMAND dxbc_sandbox_cli --help)
        add_test(NAME player_build_settings_cli_help
            COMMAND player_build_settings_cli --help)
        if(_dxbc_has_regression_corpus)
            add_test(NAME shader_cli_list_one
                COMMAND dxbc_sandbox_cli list
                    "${_dxbc_regression_corpus}"
                    --index 1 --format json --schema-registry
                    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
            add_test(NAME shader_cli_list_table_concise
                COMMAND dxbc_sandbox_cli list
                    "${_dxbc_regression_corpus}"
                    --index 1 --format table --schema-registry
                    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
            set_tests_properties(shader_cli_list_table_concise PROPERTIES
                FAIL_REGULAR_EXPRESSION "Serialized sources:")
            add_test(NAME shader_cli_list_table_sources
                COMMAND dxbc_sandbox_cli list
                    "${_dxbc_regression_corpus}"
                    --index 1 --format table --sources --schema-registry
                    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
            set_tests_properties(shader_cli_list_table_sources PROPERTIES
                PASS_REGULAR_EXPRESSION "Serialized sources:")
            add_test(NAME shader_cli_list_graphics_kind
                COMMAND dxbc_sandbox_cli list
                    "${_dxbc_regression_corpus}"
                    --index 1 --kind graphics --format json --schema-registry
                    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
            set_tests_properties(shader_cli_list_graphics_kind PROPERTIES
                PASS_REGULAR_EXPRESSION
                    "\"selection_kind\":\"graphics\".*\"kind\":\"graphics\"")
            add_test(NAME shader_cli_rejects_invalid_kind
                COMMAND dxbc_sandbox_cli list
                    "${_dxbc_regression_corpus}"
                    --kind texture --schema-registry
                    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
            set_tests_properties(shader_cli_rejects_invalid_kind PROPERTIES
                WILL_FAIL TRUE)
            add_test(NAME shader_cli_rejects_list_output
                COMMAND dxbc_sandbox_cli list
                    "${_dxbc_regression_corpus}"
                    --out ignored --schema-registry
                    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
            set_tests_properties(shader_cli_rejects_list_output PROPERTIES
                WILL_FAIL TRUE)
        endif()
        add_test(NAME shader_cli_rejects_unrelated_extract
            COMMAND dxbc_sandbox_cli extract
                "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
                --all --out dxbc_cli_should_remain_empty
                --format json --schema-registry
                "${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
        set_tests_properties(shader_cli_rejects_unrelated_extract PROPERTIES
            WILL_FAIL TRUE)
        if(_dxbc_has_regression_corpus)
            add_test(NAME shader_cli_rejects_malformed_id
                COMMAND dxbc_sandbox_cli list
                    "${_dxbc_regression_corpus}"
                    --id not-hex:1 --schema-registry
                    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
            set_tests_properties(shader_cli_rejects_malformed_id PROPERTIES
                WILL_FAIL TRUE)
        endif()
        add_test(NAME release_shader_certificate_cli_help
            COMMAND release_shader_certificate_cli --help)
        add_test(NAME release_shader_certificate_cli_rejects_invalid_format
            COMMAND release_shader_certificate_cli compare
                --expected expected.bundle --actual actual.bundle
                --pairs pairs.tsv --schema-registry registry.tsv
                --format yaml --report report.json)
        set_tests_properties(
            release_shader_certificate_cli_rejects_invalid_format PROPERTIES
            WILL_FAIL TRUE)
    endif()
    dxbc_add_core_test(test_dxbc_units
        tests/test_dxbc_units.c dxbc_units)
    target_sources(test_dxbc_units PRIVATE tests/test_fixture.c)
    target_include_directories(test_dxbc_units PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_compile_definitions(test_dxbc_units PRIVATE
        DXBC_TEST_RASTER_INDEX_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/unused_raster_index"
        DXBC_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/unlit_color/target.bin"
        DXBC_TEST_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden"
        DXBC_COMPILER_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
        DXBC_PREVIEW3D_SLICED_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/preview3d_sliced_ps.dxbc.b64")
    dxbc_add_core_test(test_hlsl_dataflow_units
        tests/test_hlsl_dataflow_units.c hlsl_dataflow_units)
    dxbc_add_core_test(test_hlsl_sampled_discard_units
        tests/test_hlsl_sampled_discard_units.c hlsl_sampled_discard_units)
    target_sources(test_hlsl_sampled_discard_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_sampled_discard_units PRIVATE
        DXBC_SAMPLED_DISCARD_FIXTURE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/high_level/sampled_discard")
    dxbc_add_core_test(test_hlsl_material_discard_units
        tests/test_hlsl_material_discard_units.c hlsl_material_discard_units)
    target_sources(test_hlsl_material_discard_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_material_discard_units PRIVATE
        DXBC_MATERIAL_DISCARD_FIXTURE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/high_level/sampled_material_discard")
    dxbc_add_core_test(test_hlsl_ast_units
        tests/test_hlsl_ast_units.c hlsl_ast_units)
    dxbc_add_core_test(test_hlsl_vector_lift_units
        tests/test_hlsl_vector_lift_units.c hlsl_vector_lift_units)
    dxbc_add_core_test(test_hlsl_current_matrix_reads_units
        tests/test_hlsl_current_matrix_reads_units.c hlsl_current_matrix_reads_units)
    dxbc_add_core_test(test_hlsl_matrix_lift_units
        tests/test_hlsl_matrix_lift_units.c hlsl_matrix_lift_units)
    dxbc_add_core_test(test_hlsl_global_declarations_units
        tests/test_hlsl_global_declarations_units.c hlsl_global_declarations_units)
    dxbc_add_core_test(test_hlsl_cbuffer_source_quality_units
        tests/test_hlsl_cbuffer_source_quality_units.c hlsl_cbuffer_source_quality_units)
    dxbc_add_core_test(test_hlsl_texture_lift_units
        tests/test_hlsl_texture_lift_units.c hlsl_texture_lift_units)
    dxbc_add_core_test(test_hlsl_domain_source_units
        tests/test_hlsl_domain_source_units.c hlsl_domain_source_units)
    target_sources(test_hlsl_domain_source_units PRIVATE tests/test_tessellation_fixture.c)
    dxbc_add_core_test(test_hlsl_geometry_flow_units
        tests/test_hlsl_geometry_flow_units.c hlsl_geometry_flow_units)
    dxbc_add_core_test(test_hlsl_affine_expression_units
        tests/test_hlsl_affine_expression_units.c hlsl_affine_expression_units)
    dxbc_add_core_test(test_hlsl_texture_blend_units
        tests/test_hlsl_texture_blend_units.c hlsl_texture_blend_units)
    target_sources(test_hlsl_texture_blend_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_texture_blend_units PRIVATE
        DXBC_TEXTURE_BLEND_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_tent_filter_units
        tests/test_hlsl_tent_filter_units.c hlsl_tent_filter_units)
    target_sources(test_hlsl_tent_filter_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_tent_filter_units PRIVATE
        DXBC_TENT_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_threshold_derivative_units
        tests/test_hlsl_threshold_derivative_units.c hlsl_threshold_derivative_units)
    target_sources(test_hlsl_threshold_derivative_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_threshold_derivative_units PRIVATE
        DXBC_THRESHOLD_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_color_output_units
        tests/test_hlsl_color_output_units.c hlsl_color_output_units)
    target_sources(test_hlsl_color_output_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_color_output_units PRIVATE
        DXBC_COLOR_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_cross_product_units
        tests/test_hlsl_cross_product_units.c hlsl_cross_product_units)
    target_sources(test_hlsl_cross_product_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_cross_product_units PRIVATE
        DXBC_CROSS_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_color_power_units
        tests/test_hlsl_color_power_units.c hlsl_color_power_units)
    target_sources(test_hlsl_color_power_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_color_power_units PRIVATE
        DXBC_COLOR_POWER_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_loop_counter_units
        tests/test_hlsl_loop_counter_units.c hlsl_loop_counter_units)
    target_sources(test_hlsl_loop_counter_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_loop_counter_units PRIVATE
        DXBC_LOOP_COUNTER_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_color_packet_units
        tests/test_hlsl_color_packet_units.c hlsl_color_packet_units)
    target_sources(test_hlsl_color_packet_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_color_packet_units PRIVATE
        DXBC_COLOR_PACKET_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_cubic_color_units
        tests/test_hlsl_cubic_color_units.c hlsl_cubic_color_units)
    target_sources(test_hlsl_cubic_color_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_cubic_color_units PRIVATE
        DXBC_CUBIC_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_polar_units
        tests/test_hlsl_polar_units.c hlsl_polar_units)
    target_sources(test_hlsl_polar_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_polar_units PRIVATE
        DXBC_POLAR_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_dot_pair_units
        tests/test_hlsl_dot_pair_units.c hlsl_dot_pair_units)
    target_sources(test_hlsl_dot_pair_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_dot_pair_units PRIVATE
        DXBC_DOT_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_raw_predicate_units
        tests/test_hlsl_raw_predicate_units.c hlsl_raw_predicate_units)
    target_sources(test_hlsl_raw_predicate_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_raw_predicate_units PRIVATE
        DXBC_RAW_PREDICATE_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_sampled_packing_units
        tests/test_hlsl_sampled_packing_units.c hlsl_sampled_packing_units)
    target_sources(test_hlsl_sampled_packing_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_sampled_packing_units PRIVATE
        DXBC_PACKING_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_packed_division_units
        tests/test_hlsl_packed_division_units.c hlsl_packed_division_units)
    target_sources(test_hlsl_packed_division_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_packed_division_units PRIVATE
        DXBC_DIVISION_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_uv_rotation_units
        tests/test_hlsl_uv_rotation_units.c hlsl_uv_rotation_units)
    target_sources(test_hlsl_uv_rotation_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_uv_rotation_units PRIVATE
        DXBC_ROTATION_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_uv_frame_units
        tests/test_hlsl_uv_frame_units.c hlsl_uv_frame_units)
    target_sources(test_hlsl_uv_frame_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_uv_frame_units PRIVATE
        DXBC_UV_FRAME_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_lut_scale_units
        tests/test_hlsl_lut_scale_units.c hlsl_lut_scale_units)
    target_sources(test_hlsl_lut_scale_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_lut_scale_units PRIVATE
        DXBC_LUT_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_product_order_units
        tests/test_hlsl_product_order_units.c hlsl_product_order_units)
    target_sources(test_hlsl_product_order_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_product_order_units PRIVATE
        DXBC_PRODUCT_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_blend_order_units
        tests/test_hlsl_blend_order_units.c hlsl_blend_order_units)
    target_sources(test_hlsl_blend_order_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_blend_order_units PRIVATE
        DXBC_BLEND_ORDER_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_packed_complement_units
        tests/test_hlsl_packed_complement_units.c hlsl_packed_complement_units)
    target_sources(test_hlsl_packed_complement_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_packed_complement_units PRIVATE
        DXBC_COMPLEMENT_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_serial_product_units
        tests/test_hlsl_serial_product_units.c hlsl_serial_product_units)
    target_sources(test_hlsl_serial_product_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_serial_product_units PRIVATE
        DXBC_SERIAL_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_color_grouping_units
        tests/test_hlsl_color_grouping_units.c hlsl_color_grouping_units)
    target_sources(test_hlsl_color_grouping_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_color_grouping_units PRIVATE
        DXBC_COLOR_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_bitfield_sum_units
        tests/test_hlsl_bitfield_sum_units.c hlsl_bitfield_sum_units)
    target_sources(test_hlsl_bitfield_sum_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_bitfield_sum_units PRIVATE
        DXBC_BITFIELD_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_uniform_product_units
        tests/test_hlsl_uniform_product_units.c hlsl_uniform_product_units)
    dxbc_add_core_test(test_screen_projection_units
        tests/test_screen_projection_units.c screen_projection_units)
    dxbc_add_core_test(test_packed_output_units
        tests/test_packed_output_units.c packed_output_units)
    target_sources(test_packed_output_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_packed_output_units PRIVATE
        DXBC_PACKED_OUTPUT_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    target_sources(test_hlsl_uniform_product_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_uniform_product_units PRIVATE
        DXBC_UNIFORM_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_normal_scale_units
        tests/test_hlsl_normal_scale_units.c hlsl_normal_scale_units)
    target_sources(test_hlsl_normal_scale_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_normal_scale_units PRIVATE
        DXBC_NORMAL_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_threshold_mask_units
        tests/test_hlsl_threshold_mask_units.c hlsl_threshold_mask_units)
    target_sources(test_hlsl_threshold_mask_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_threshold_mask_units PRIVATE
        DXBC_THRESHOLD_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_geometry_affine_units
        tests/test_hlsl_geometry_affine_units.c hlsl_geometry_affine_units)
    target_sources(test_hlsl_geometry_affine_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_hlsl_geometry_affine_units PRIVATE
        DXBC_AFFINE_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_geometry_source_units
        tests/test_hlsl_geometry_source_units.c hlsl_geometry_source_units)
    target_sources(test_hlsl_geometry_source_units PRIVATE tests/test_geometry_fixture.c)
    dxbc_add_core_test(test_hlsl_resource_quality_units
        tests/test_hlsl_resource_quality_units.c hlsl_resource_quality_units)
    dxbc_add_core_test(test_hlsl_natural_interface_units
        tests/test_hlsl_natural_interface_units.c hlsl_natural_interface_units)
    dxbc_add_core_test(test_hlsl_signature_array_units
        tests/test_hlsl_signature_array_units.c hlsl_signature_array_units)
    target_sources(test_hlsl_signature_array_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_hlsl_signature_array_units PRIVATE
        DXBC_MIXED_INPUT_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_hlsl_source_quality_units
        tests/test_hlsl_source_quality_units.c hlsl_source_quality_units)
    add_executable(hlsl_inventory_probe tests/probes/hlsl_inventory_probe.c)
    target_link_libraries(hlsl_inventory_probe PRIVATE dxbc_core dxbc_build_options)
    add_test(NAME hlsl_inventory_probe_help COMMAND hlsl_inventory_probe --help)
    set_tests_properties(hlsl_inventory_probe_help PROPERTIES
        PASS_REGULAR_EXPRESSION "SCHEMA_REGISTRY OUTPUT_JSONL INPUT")
    dxbc_add_core_test(test_compiler_model_units
        tests/test_compiler_model_units.c compiler_model_units)
    dxbc_add_core_test(test_fragment_graph_units
        tests/test_fragment_graph_units.c fragment_graph_units)
    target_sources(test_fragment_graph_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    target_compile_definitions(test_fragment_graph_units PRIVATE
        DXBC_FRAGMENT_GRAPH_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    dxbc_add_core_test(test_layered_response_units
        tests/test_layered_response_units.c layered_response_units)
    target_sources(test_layered_response_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    dxbc_add_core_test(test_lighting_derivative_units
        tests/test_lighting_derivative_units.c lighting_derivative_units)
    target_sources(test_lighting_derivative_units PRIVATE
        tests/test_fixture.c tests/test_hlsl_analysis_fixture.c)
    dxbc_add_core_test(test_cbuffer_projection_units
        tests/test_cbuffer_projection_units.c cbuffer_projection_units)
    dxbc_add_core_test(test_usil_validation_units
        tests/test_usil_validation_units.c usil_validation_units)
    dxbc_add_core_test(test_cbuffer_emission_units
        tests/test_cbuffer_emission_units.c cbuffer_emission_units)
    target_sources(test_cbuffer_emission_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_cbuffer_emission_units PRIVATE
        DXBC_STORAGE_ALIAS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/cbuffer_storage_alias/fragment.dxbc.b64")
    dxbc_add_core_test(test_hlsl_diagnostic_units
        tests/test_hlsl_diagnostic_units.c hlsl_diagnostic_units)
    dxbc_add_core_test(test_shaderlab_state_units
        tests/test_shaderlab_state_units.c shaderlab_state_units)
    if(_dxbc_has_regression_corpus)
        dxbc_add_core_test(test_shaderlab_structural_certificate_units
            tests/test_shaderlab_structural_certificate_units.c
            shaderlab_structural_certificate_units)
        target_compile_definitions(
            test_shaderlab_structural_certificate_units PRIVATE
            DXBC_TEST_PLAYER_SCHEMA_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry"
            DXBC_TEST_SHADER_BUNDLE="${_dxbc_regression_corpus}")
    endif()
    dxbc_add_core_test(test_shaderlab_stage_units
        tests/test_shaderlab_stage_units.c shaderlab_stage_units)
    target_sources(test_shaderlab_stage_units PRIVATE tests/test_shaderlab_fixture.c)
    target_compile_definitions(test_shaderlab_stage_units PRIVATE
        SHADERLAB_STAGE_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/unlit_color/target.bin"
        SHADERLAB_EXPRESSION_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin"
        SHADERLAB_CONDITIONAL_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/conditional_shaderlab/target.bin"
        SHADERLAB_LOOP_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/counted_loop_shaderlab/target.bin"
        SHADERLAB_FUNCTION_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/function_shaderlab/target.bin"
        SHADERLAB_UNITY_UV_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/unity_uv_shaderlab/target.bin")
    dxbc_add_core_test(test_shaderlab_variant_domain_units
        tests/test_shaderlab_variant_domain_units.c
        shaderlab_variant_domain_units)
    dxbc_add_core_test(test_shaderlab_variant_plan_units
        tests/test_shaderlab_variant_plan_units.c
        shaderlab_variant_plan_units)
    dxbc_add_core_test(test_shaderlab_source_units
        tests/test_shaderlab_source_units.c shaderlab_source_units)
    dxbc_add_core_test(test_subprogram_parameters_equal_units
        tests/test_subprogram_parameters_equal_units.c subprogram_parameters_equal_units)
    dxbc_add_core_test(test_shaderlab_emitted_matrix_uses_units
        tests/test_shaderlab_emitted_matrix_uses_units.c shaderlab_emitted_matrix_uses_units)
    target_sources(test_shaderlab_emitted_matrix_uses_units PRIVATE tests/test_shaderlab_fixture.c)
    target_compile_definitions(test_shaderlab_emitted_matrix_uses_units PRIVATE
        MATRIX_USES_PIXEL_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin")
    dxbc_add_core_test(test_shaderlab_emitted_hull_coverage_units
        tests/test_shaderlab_emitted_hull_coverage_units.c shaderlab_emitted_hull_coverage_units)
    target_sources(test_shaderlab_emitted_hull_coverage_units PRIVATE
        tests/test_shaderlab_fixture.c tests/test_tessellation_fixture.c
        tests/test_geometry_fixture.c)
    target_compile_definitions(test_shaderlab_emitted_hull_coverage_units PRIVATE
        SHADERLAB_HULL_COVERAGE_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin")
    dxbc_add_core_test(test_shaderlab_source_quality_units
        tests/test_shaderlab_source_quality_units.c shaderlab_source_quality_units)
    target_sources(test_shaderlab_source_quality_units PRIVATE
        tests/test_shaderlab_fixture.c tests/test_geometry_fixture.c
        tests/test_tessellation_fixture.c)
    target_compile_definitions(test_shaderlab_source_quality_units PRIVATE
        SHADERLAB_QUALITY_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin")
    dxbc_add_core_test(test_dxbc_document_units
        tests/test_dxbc_document_units.c dxbc_document_units)
    target_compile_definitions(test_dxbc_document_units PRIVATE
        DXBC_DOCUMENT_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/unlit_color/target.bin")
    dxbc_add_core_test(test_dxbc_compare_units
        tests/test_dxbc_compare_units.c dxbc_compare_units)
    dxbc_add_core_test(test_dxbc_stage_contract_units
        tests/test_dxbc_stage_contract_units.c dxbc_stage_contract_units)
    dxbc_add_core_test(test_geometry_usil_units
        tests/test_geometry_usil_units.c geometry_usil_units)
    dxbc_add_core_test(test_geometry_signature_units
        tests/test_geometry_signature_units.c geometry_signature_units)
    target_sources(test_geometry_signature_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_geometry_signature_units PRIVATE
        DXBC_FORWARDED_GS_SM4_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/compiler_geometry_forwarded_sm4.dxbc.b64"
        DXBC_FORWARDED_GS_SM5_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/compiler_geometry_forwarded_sm5.dxbc.b64")
    target_sources(test_geometry_usil_units PRIVATE tests/test_fixture.c)
    target_compile_definitions(test_geometry_usil_units PRIVATE
        DXBC_WIREFRAME_GS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/spatial_mapping_wireframe_gs.dxbc.b64"
        DXBC_PACKED_GS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/compiler_geometry_packed.dxbc.b64"
        DXBC_SIGNED_PACKED_GS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/compiler_geometry_packed_signed.dxbc.b64"
        DXBC_LIMIT_TEST2_GS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/limit_test2_extrusion_gs.dxbc.b64")
    dxbc_add_core_test(test_hlsl_hull_source_units
        tests/test_hlsl_hull_source_units.c hlsl_hull_source_units)
    dxbc_add_core_test(test_hlsl_patch_phase_units
        tests/test_hlsl_patch_phase_units.c hlsl_patch_phase_units)
    target_sources(test_hlsl_hull_source_units PRIVATE tests/test_tessellation_fixture.c)
    dxbc_add_core_test(test_hlsl_hull_cbuffer_units
        tests/test_hlsl_hull_cbuffer_units.c hlsl_hull_cbuffer_units)
    target_sources(test_hlsl_hull_cbuffer_units PRIVATE tests/test_tessellation_fixture.c)
    dxbc_add_core_test(test_hlsl_hull_stage_coverage_units
        tests/test_hlsl_hull_stage_coverage_units.c hlsl_hull_stage_coverage_units)
    target_sources(test_hlsl_hull_stage_coverage_units PRIVATE tests/test_tessellation_fixture.c)
    dxbc_add_core_test(test_hlsl_hull_icb_units
        tests/test_hlsl_hull_icb_units.c hlsl_hull_icb_units)
    target_sources(test_hlsl_hull_icb_units PRIVATE tests/test_tessellation_fixture.c)
    dxbc_add_core_test(test_tessellation_usil_units
        tests/test_tessellation_usil_units.c tessellation_usil_units)
    target_compile_definitions(test_tessellation_usil_units PRIVATE
        DXBC_LIMIT_TEST2_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/limit_test2/target.bin")
    dxbc_add_core_test(test_precision_collision_units
        tests/test_precision_collision_units.c precision_collision_units)
    target_sources(test_precision_collision_units PRIVATE tests/test_fixture.c)
    target_include_directories(test_precision_collision_units PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_compile_definitions(test_precision_collision_units PRIVATE
        DXBC_PRECISION_HALF_D3D_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/precision_half_d3d_fragment.b64"
        DXBC_PRECISION_FLOAT_D3D_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/precision_float_d3d_fragment.b64"
        DXBC_PRECISION_HALF_GL_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/precision_half_glcore_linked.b64"
        DXBC_PRECISION_FLOAT_GL_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/precision_float_glcore_linked.b64")
    dxbc_add_core_test(test_usbd_units
        tests/test_usbd_units.c usbd_units)
    target_compile_definitions(test_usbd_units PRIVATE
        DXBC_USBD_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/unlit_color/target.bin")
    dxbc_add_core_test(test_metadata_units
        tests/test_metadata_units.c metadata_units)
    dxbc_add_core_test(test_serialized_glcore_target_units
        tests/test_serialized_glcore_target_units.c
        serialized_glcore_target_units)
    dxbc_add_core_test(test_variant_key_units
        tests/test_variant_key_units.c variant_key_units)
    dxbc_add_core_test(test_oracle_pack_units
        tests/test_oracle_pack_units.c oracle_pack_units)
    dxbc_add_core_test(test_oracle_metadata_units
        tests/test_oracle_metadata_units.c oracle_metadata_units)
    if(_dxbc_has_regression_corpus)
        dxbc_add_core_test(test_shader_schema_profile
            tests/test_shader_schema_profile.c shader_schema_profile)
        target_compile_definitions(test_shader_schema_profile PRIVATE
            SHADER_SCHEMA_PROFILE_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3.35f1-shader.registry"
            SHADER_SCHEMA_PROFILE_BUNDLE="${_dxbc_regression_corpus}")
    endif()

    add_executable(test_compile_profile_units
        tests/test_compile_profile_units.c)
    target_link_libraries(test_compile_profile_units PRIVATE
        dxbc_compile_profile dxbc_build_options)
    add_test(NAME compile_profile_units COMMAND test_compile_profile_units)
    add_executable(test_unity_player_profile_units tests/test_unity_player_profile_units.c)
    target_link_libraries(test_unity_player_profile_units PRIVATE
        dxbc_compile_profile dxbc_build_options)
    target_compile_definitions(test_unity_player_profile_units PRIVATE
        DXBC_TEST_PLAYER_PROFILE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/player_profile/metadata.assets")
    add_test(NAME unity_player_profile_units COMMAND test_unity_player_profile_units)

    if(DXBCSANDBOX_BUILD_UNITY_IMPORT_GATE)
        add_executable(test_unity_shader_import_gate_units
            tests/unity/test_unity_shader_import_gate_units.c)
        target_link_libraries(test_unity_shader_import_gate_units PRIVATE
            unity_shader_import_gate dxbc_build_options)
        add_test(NAME unity_shader_import_gate_units
            COMMAND test_unity_shader_import_gate_units)
        add_test(NAME unity_shader_import_gate_help
            COMMAND unity_shader_import_gate_cli --help)
    endif()

    if(DXBCSANDBOX_BUILD_UNITY_BUNDLE_GATE)
        add_executable(test_unity_shader_bundle_evidence_units
            tests/unity/test_unity_shader_bundle_evidence_units.c)
        target_include_directories(test_unity_shader_bundle_evidence_units PRIVATE tests)
        target_link_libraries(test_unity_shader_bundle_evidence_units PRIVATE
            unity_shader_bundle_gate dxbc_build_options)
        target_compile_definitions(test_unity_shader_bundle_evidence_units PRIVATE
            DXBC_BUNDLE_EVIDENCE_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/unity_uv_shaderlab/source.shader"
            DXBC_RELEASE_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
        add_test(NAME unity_shader_bundle_evidence_units
            COMMAND test_unity_shader_bundle_evidence_units)
        add_executable(test_unity_shader_bundle_gate_units
            tests/unity/test_unity_shader_bundle_gate_units.c)
        target_link_libraries(test_unity_shader_bundle_gate_units PRIVATE
            unity_shader_bundle_gate dxbc_build_options)
        add_test(NAME unity_shader_bundle_gate_units
            COMMAND test_unity_shader_bundle_gate_units)
        add_test(NAME unity_shader_bundle_gate_help
            COMMAND unity_shader_bundle_gate_cli --help)
    endif()

    if(DXBCSANDBOX_BUILD_UNITY_FINITE_VISUAL_GATE)
        add_executable(fake_finite_visual_unity
            tests/unity/fake_finite_visual_unity.c)
        target_link_libraries(fake_finite_visual_unity PRIVATE
            dxbc_core dxbc_build_options)
        dxbc_enable_utf8_command_line(fake_finite_visual_unity)

        add_executable(test_unity_finite_visual_gate_units
            tests/unity/test_unity_finite_visual_gate_units.c)
        target_link_libraries(test_unity_finite_visual_gate_units PRIVATE
            unity_finite_visual_gate dxbc_build_options)
        target_compile_definitions(test_unity_finite_visual_gate_units PRIVATE
            DXBC_TEST_FINITE_VISUAL_BRIDGE="${CMAKE_CURRENT_SOURCE_DIR}/resources/unity/Editor/DXBCFiniteVisualGate.cs"
            DXBC_TEST_FINITE_VISUAL_SHADER="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/unlit_color/source.shader"
            DXBC_TEST_FINITE_VISUAL_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/resources/unity/fixtures/finite_visual_propertyless.tsv")
        add_dependencies(test_unity_finite_visual_gate_units
            fake_finite_visual_unity)
        set(_dxbc_finite_visual_unit_work
            "${CMAKE_CURRENT_BINARY_DIR}/finite-visual-unit-work")
        file(MAKE_DIRECTORY "${_dxbc_finite_visual_unit_work}")
        add_test(NAME unity_finite_visual_gate_units
            COMMAND test_unity_finite_visual_gate_units
                $<TARGET_FILE:fake_finite_visual_unity>)
        set_tests_properties(unity_finite_visual_gate_units PROPERTIES
            WORKING_DIRECTORY "${_dxbc_finite_visual_unit_work}")
        add_test(NAME unity_finite_visual_gate_help
            COMMAND unity_finite_visual_gate_cli --help)
        set_tests_properties(unity_finite_visual_gate_help PROPERTIES
            PASS_REGULAR_EXPRESSION
                "never a universal visual-equivalence certificate")
    endif()

    if(DXBCSANDBOX_BUILD_UNITY_COMPILER)
        add_executable(high_level_fixture_probe tests/probes/high_level_fixture_probe.c)
        target_link_libraries(high_level_fixture_probe PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME high_level_fixture_probe_help COMMAND high_level_fixture_probe --help)
        set_tests_properties(high_level_fixture_probe_help PROPERTIES
            PASS_REGULAR_EXPRESSION "Authored reference sources are never read")
        dxbc_add_core_test(test_helpers_units
            tests/test_helpers_units.c standalone_project_discovery)
        target_compile_definitions(test_helpers_units PRIVATE
            DXBC_TEST_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
        add_executable(test_compiler_client_units
            tests/test_compiler_client_units.c)
        target_include_directories(test_compiler_client_units PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_compiler_client_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME compiler_client_units COMMAND test_compiler_client_units)
        add_executable(test_compiler_compute_request_units
            tests/test_compiler_compute_request_units.c)
        target_include_directories(test_compiler_compute_request_units PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_compiler_compute_request_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME compiler_compute_request_units COMMAND test_compiler_compute_request_units)
        add_executable(test_compiler_compute_preprocess_request_units
            tests/test_compiler_compute_preprocess_request_units.c)
        target_include_directories(test_compiler_compute_preprocess_request_units PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_compiler_compute_preprocess_request_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME compiler_compute_preprocess_request_units
            COMMAND test_compiler_compute_preprocess_request_units)


        add_executable(test_compiler_session_report_units
            tests/test_compiler_session_report_units.c)
        target_link_libraries(test_compiler_session_report_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME compiler_session_report_units
            COMMAND test_compiler_session_report_units)
        add_test(NAME compiler_session_cli_help
            COMMAND compiler_session_cli --help)
        set_tests_properties(compiler_session_cli_help PROPERTIES
            PASS_REGULAR_EXPRESSION "all 25 feature/version records")
        add_test(NAME compiler_session_cli_rejects_invalid_format
            COMMAND compiler_session_cli --format yaml)
        set_tests_properties(
            compiler_session_cli_rejects_invalid_format PROPERTIES
            WILL_FAIL TRUE)

        add_executable(test_compiler_cache_hardening_units
            tests/test_compiler_cache_hardening_units.c)
        target_include_directories(test_compiler_cache_hardening_units PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_compiler_cache_hardening_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME compiler_cache_hardening_units
            COMMAND test_compiler_cache_hardening_units)

        add_executable(test_compiler_broker_units
            tests/test_compiler_broker_units.c)
        target_include_directories(test_compiler_broker_units PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_compiler_broker_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_dependencies(test_compiler_broker_units
            test_compiler_client_units)
        add_test(NAME compiler_broker_units COMMAND test_compiler_broker_units)

        add_executable(test_unity_hlsl_expansion_units tests/test_unity_hlsl_expansion_units.c)
        target_link_libraries(test_unity_hlsl_expansion_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME unity_hlsl_expansion_units COMMAND test_unity_hlsl_expansion_units)

        add_executable(test_unity_required_declaration_quality_units
            tests/test_unity_required_declaration_quality_units.c tests/test_shaderlab_fixture.c)
        target_include_directories(test_unity_required_declaration_quality_units PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_unity_required_declaration_quality_units PRIVATE unity_compiler_support)
        target_compile_definitions(test_unity_required_declaration_quality_units PRIVATE
            REQUIRED_DECLARATION_PIXEL_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin")
        add_test(NAME unity_required_declaration_quality_units COMMAND test_unity_required_declaration_quality_units)
        add_executable(test_unity_emitted_matrix_attachment_units
            tests/test_unity_emitted_matrix_attachment_units.c tests/test_shaderlab_fixture.c)
        target_include_directories(test_unity_emitted_matrix_attachment_units PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_unity_emitted_matrix_attachment_units PRIVATE
            unity_compiler_support dxbc_build_options)
        target_compile_definitions(test_unity_emitted_matrix_attachment_units PRIVATE
            EMITTED_MATRIX_ABSENCE_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin")
        add_test(NAME unity_emitted_matrix_attachment_units COMMAND test_unity_emitted_matrix_attachment_units)

        add_executable(test_unity_hlsl_matrix_declaration_units tests/test_unity_hlsl_matrix_declaration_units.c)
        target_include_directories(test_unity_hlsl_matrix_declaration_units PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_unity_hlsl_matrix_declaration_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME unity_hlsl_matrix_declaration_units COMMAND test_unity_hlsl_matrix_declaration_units)

        add_executable(test_unity_hlsl_cbuffer_inventory_units tests/test_unity_hlsl_cbuffer_inventory_units.c)
        target_link_libraries(test_unity_hlsl_cbuffer_inventory_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME unity_hlsl_cbuffer_inventory_units COMMAND test_unity_hlsl_cbuffer_inventory_units)

        add_executable(test_unity_uv_helper_units tests/test_unity_uv_helper_units.c)
        target_link_libraries(test_unity_uv_helper_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME unity_uv_helper_units COMMAND test_unity_uv_helper_units)

        add_executable(test_compile_authority_units
            tests/test_compile_authority_units.c)
        target_link_libraries(test_compile_authority_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME compile_authority_units COMMAND
            test_compile_authority_units)

        add_executable(test_reflection_certificate_units
            tests/test_reflection_certificate_units.c)
        target_link_libraries(test_reflection_certificate_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME reflection_certificate_units COMMAND
            test_reflection_certificate_units)

        add_executable(test_shaderlab_mapping_units
            tests/test_shaderlab_mapping_units.c)
        target_link_libraries(test_shaderlab_mapping_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME shaderlab_mapping_units COMMAND test_shaderlab_mapping_units)

        add_executable(test_unity_native_runtime_units tests/test_unity_native_runtime_units.c)
        target_include_directories(test_unity_native_runtime_units PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_unity_native_runtime_units PRIVATE unity_compiler_support dxbc_build_options)
        target_compile_definitions(test_unity_native_runtime_units PRIVATE
            NATIVE_TEST_METADATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/player_profile/metadata.assets"
            NATIVE_TEST_DXBC="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/unity_uv_shaderlab/target.bin"
            NATIVE_TEST_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry")
        add_test(NAME unity_native_runtime_units COMMAND test_unity_native_runtime_units)
        if(TARGET unity_shader_contract)
            add_executable(test_unity_shader_contract_units tests/test_unity_shader_contract_units.c)
            target_link_libraries(test_unity_shader_contract_units PRIVATE unity_shader_contract dxbc_build_options)
            target_compile_definitions(test_unity_shader_contract_units PRIVATE
                CONTRACT_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry"
                CONTRACT_EMPTY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/release_shader/empty.assets"
                CONTRACT_PLAYER_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/player_profile"
                CONTRACT_BRIDGE="${CMAKE_CURRENT_SOURCE_DIR}/resources/unity/Editor/DXBCShaderBundleGate.cs")
            add_test(NAME unity_shader_contract_units COMMAND test_unity_shader_contract_units)
        endif()

        add_executable(test_shaderlab_lift_capture_units tests/test_shaderlab_lift_capture_units.c)
        target_compile_definitions(test_shaderlab_lift_capture_units PRIVATE
            CAPTURE_REGISTRY="${CMAKE_CURRENT_SOURCE_DIR}/schemas/unity-2021.3-player-shader.registry"
            CAPTURE_EMPTY_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/release_shader/empty.assets")
        target_link_libraries(test_shaderlab_lift_capture_units PRIVATE unity_compiler_support dxbc_build_options)
        add_test(NAME shaderlab_lift_capture_units COMMAND test_shaderlab_lift_capture_units)

        add_executable(test_shaderlab_lift_units
            tests/test_shaderlab_lift_units.c tests/test_shaderlab_fixture.c
            tests/test_geometry_fixture.c)
        target_include_directories(test_shaderlab_lift_units PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(test_shaderlab_lift_units PRIVATE
            SHADERLAB_EXPRESSION_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin"
            SHADERLAB_UNITY_UV_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/unity_uv_shaderlab/target.bin")
        target_link_libraries(test_shaderlab_lift_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME shaderlab_lift_units COMMAND test_shaderlab_lift_units)

        add_executable(test_shaderlab_lift_inventory_units
            tests/test_shaderlab_lift_inventory_units.c tests/test_shaderlab_fixture.c)
        target_include_directories(test_shaderlab_lift_inventory_units PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(test_shaderlab_lift_inventory_units PRIVATE
            SHADERLAB_INVENTORY_TEST_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/expression_shaderlab/target.bin")
        target_link_libraries(test_shaderlab_lift_inventory_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME shaderlab_lift_inventory_units COMMAND test_shaderlab_lift_inventory_units)

        add_executable(test_generated_domain_certifier_units
            tests/test_generated_domain_certifier_units.c)
        target_include_directories(test_generated_domain_certifier_units
            PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_generated_domain_certifier_units PRIVATE
            unity_compiler_support dxbc_build_options)
        add_test(NAME generated_domain_certifier_units COMMAND
            test_generated_domain_certifier_units)

        # Exercises the strict flags/USBD/source parsers and disassembly
        # normalizer without discovering or launching UnityShaderCompiler.
        add_test(NAME unity_golden_verifier_units COMMAND
            unity_golden_verifier --self-test)
        add_test(NAME unity_golden_baseline_accounting COMMAND
            "${CMAKE_COMMAND}"
            "-DVERIFIER=$<TARGET_FILE:unity_golden_verifier>"
            "-DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/unlit_color"
            "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_golden_baseline.cmake")

        if(DXBCSANDBOX_REGISTER_LIVE_UNITY_TESTS)
            add_test(NAME unity_copy_lift_live
                COMMAND unity_golden_verifier --self-test-lifts)
            set_tests_properties(unity_copy_lift_live PROPERTIES
                RUN_SERIAL TRUE
                LABELS "live-unity")
            add_test(NAME unity_precision_collision_live
                COMMAND unity_precision_collision_probe)
            set_tests_properties(unity_precision_collision_live PROPERTIES
                RUN_SERIAL TRUE
                LABELS "live-unity")
            add_test(NAME unity_compiler_diagnostic_live
                COMMAND unity_compiler_diagnostic_probe)
            set_tests_properties(unity_compiler_diagnostic_live PROPERTIES
                RUN_SERIAL TRUE
                LABELS "live-unity")
        endif()
    endif()
endif()
