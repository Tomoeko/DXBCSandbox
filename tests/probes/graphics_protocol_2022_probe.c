// SPDX-License-Identifier: GPL-3.0-only

#include "compiler/unity_compiler_client.h"
#include "common/file_io.h"
#include "common/sha256.h"
#include "dxbc/dxbc_compare.h"
#include "dxbc/dxbc_parser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Selected-native protocol probe. A fresh persistent cache is required so
 * every first request is live. Output containers remain standalone evidence;
 * this does not construct or certify a recovered whole shader. */
static const char fixture_body[] =
    "cbuffer FixtureValues : register(b0) { float4 Tint; };\n"
    "struct Varyings { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "Varyings Vert(float4 position : POSITION, float2 uv : TEXCOORD0) {\n"
    " Varyings result; result.position=position; result.uv=uv; return result; }\n"
    "float4 Frag(Varyings input) : SV_Target {\n"
    " float offset=0.125;\n"
    "#if defined(GLOBAL_TEST)\n offset+=0.25;\n#endif\n"
    "#if defined(LOCAL_TEST)\n offset+=0.5;\n#endif\n"
    " return input.uv.x * Tint + offset; }\n";

typedef enum { FIXTURE_HLSL, FIXTURE_DYNAMIC_HLSL, FIXTURE_CG } FixtureMode;

static bool save_new(const char *directory, const char *name, const void *bytes, size_t size) {
    char path[4096];
    const int count = snprintf(path, sizeof(path), "%s/%s", directory, name);
    return count > 0 && (size_t)count < sizeof(path) &&
           common_file_write_new_atomic(path, bytes, size) == COMMON_FILE_OK;
}

static bool clean_compile(UnityCompilerChannel *channel,
    const UnityCompilerSnippetCompileRequest *request,
    bool cached,
    UnityCompilerBinaryResponse *response,
    DXBCContainerView *container) {
    const bool complete = unity_compiler_compile_contract_response(channel, request, response);
    const bool success = complete &&
                         unity_compiler_response_status_is_clean_success(&response->status) &&
                         response->has_request_identity &&
                         dxbc_container_view_first(response->data, response->size, container);
    if (!success) {
        char *error = unity_compiler_response_status_format(&response->status, "compile failed");
        fprintf(stderr, "%s\n", error ? error : "compile failed");
        free(error);
        return false;
    }
    if (response->status.from_cache != cached) {
        fputs("Unexpected cache disposition; use a fresh DXBC_USC_CACHE_DIR.\n", stderr);
        return false;
    }
    return true;
}

static bool compile_repeated(UnityCompilerChannel *channel,
    const UnityCompilerSnippetCompileRequest *request,
    const char *output,
    const char *prefix,
    unsigned variant,
    uint8_t digest[32]) {
    UnityCompilerBinaryResponse live;
    UnityCompilerBinaryResponse cached;
    unity_compiler_binary_response_init(&live);
    unity_compiler_binary_response_init(&cached);
    DXBCContainerView live_container;
    DXBCContainerView cached_container;
    bool success = clean_compile(channel, request, false, &live, &live_container) &&
                   clean_compile(channel, request, true, &cached, &cached_container);
    if (success) {
        DXBCCompareResult comparison;
        success = dxbc_compare_exact(live_container.data,
                      live_container.size,
                      cached_container.data,
                      cached_container.size,
                      &comparison) == DXBC_COMPARE_EQUAL &&
                  memcmp(live.request_digest, cached.request_digest, 32) == 0;
    }
    if (success) {
        char name[64];
        const int count = snprintf(name,
            sizeof(name),
            "%svariant%u-%s.dxbc",
            prefix,
            variant,
            request->shader_type ? "frag" : "vert");
        success = count > 0 && (size_t)count < sizeof(name) &&
                  save_new(output, name, live_container.data, live_container.size);
        if (success) {
            char hex[65];
            common_sha256(live_container.data, live_container.size, digest);
            common_sha256_digest_to_hex(digest, hex);
            printf("variant=%u stage=%d bytes=%zu sha256=%s\n",
                variant,
                request->shader_type,
                live_container.size,
                hex);
        }
    }
    unity_compiler_binary_response_free(&cached);
    unity_compiler_binary_response_free(&live);
    return success;
}

static bool preprocess_fixture(UnityCompilerChannel *channel,
    const char *source_root,
    uint32_t valid_apis,
    FixtureMode mode,
    UnityCompilerPreprocessResponse *response) {
    char shader[8192];
    const bool dynamic = mode == FIXTURE_DYNAMIC_HLSL;
    const char *language = mode == FIXTURE_CG ? "CG" : "HLSL";
    const int count = snprintf(shader,
        sizeof(shader),
        "Shader \"Hidden/ProtocolGraphicsFixture\" {\nSubShader {\nPass {\n%sPROGRAM\n"
        "#pragma target 5.0\n#pragma vertex Vert\n#pragma fragment Frag\n"
        "#pragma multi_compile __ GLOBAL_TEST\n#pragma multi_compile_local __ LOCAL_TEST\n"
        "%s%sEND%s\n}}}\n",
        language,
        dynamic ? "#pragma dynamic_branch DYNAMIC_TEST\n" : "",
        fixture_body,
        language);
    if (count < 0 || (size_t)count >= sizeof(shader)) {
        return false;
    }
    const UnityCompilerShaderPreprocessRequest request = {
        .source = shader,
        .source_directory = source_root,
        .shader_name = dynamic ? "DynamicFixture.shader" : "Fixture.shader",
        .caching_preprocessor = true,
        .build_platform = 19,
        .valid_apis = valid_apis,
    };
    if (!unity_compiler_preprocess_contract_response(channel, &request, response) ||
        !unity_compiler_response_status_is_clean_success(&response->status) ||
        response->result.protocol != UNITY_COMPILER_PROTOCOL_2022_3 ||
        response->result.snippet_count != 1) {
        return false;
    }
    const SnippetCompileContract *contract = &response->result.snippets[0].contract;
    return contract->protocol == UNITY_COMPILER_PROTOCOL_2022_3 &&
           contract->language == (mode == FIXTURE_CG ? 0 : 3) &&
           contract->non_stripped_user_keyword_count == (dynamic ? 3 : 2) &&
           strcmp(contract->non_stripped_user_keywords[0], "GLOBAL_TEST") == 0 &&
           strcmp(contract->non_stripped_user_keywords[1], "LOCAL_TEST") == 0 &&
           contract->dynamic_keyword_count == (dynamic ? 1 : 0) &&
           (!dynamic || (strcmp(contract->non_stripped_user_keywords[2], "DYNAMIC_TEST") == 0 &&
                            strcmp(contract->dynamic_keywords[0], "DYNAMIC_TEST") == 0));
}

static bool compile_variants(UnityCompilerChannel *channel,
    const PreprocessedSnippet *snippet,
    const char *source_root,
    const char *output,
    const char *prefix) {
    uint8_t fragment_digests[4][32];
    for (unsigned variant = 0; variant < 4; ++variant) {
        char *active[2];
        char *disabled[2];
        int active_count = 0;
        int disabled_count = 0;
        const char *names[] = {"GLOBAL_TEST", "LOCAL_TEST"};
        for (unsigned keyword = 0; keyword < 2; ++keyword) {
            if (variant & (1U << keyword)) {
                active[active_count++] = (char *)names[keyword];
            } else {
                disabled[disabled_count++] = (char *)names[keyword];
            }
        }
        for (int stage = 0; stage < 2; ++stage) {
            const UnityCompilerSnippetCompileRequest request = {
                .snippet_source = snippet->source,
                .source_directory = source_root,
                .source_basename = "Fixture.shader",
                .pass_name = "",
                .caching_preprocessor = true,
                .build_platform = 19,
                .user_keywords = active,
                .user_keyword_count = active_count,
                .disabled_keywords = disabled,
                .disabled_keyword_count = disabled_count,
                .compiler_flags = snippet->contract.compilation_flags,
                .shader_type = stage,
                .platform = 4,
                .requirements = unity_compiler_variant_requirements(snippet, active, active_count),
                .program_mask = (int32_t)snippet->contract.program_types_mask,
                .program_start = snippet->contract.start_line,
                .contract = &snippet->contract,
            };
            uint8_t digest[32];
            if (!compile_repeated(channel, &request, output, prefix, variant, digest)) {
                return false;
            }
            if (stage == 1) {
                memcpy(fragment_digests[variant], digest, sizeof(digest));
                for (unsigned previous = 0; previous < variant; ++previous) {
                    if (memcmp(fragment_digests[previous], digest, sizeof(digest)) == 0) {
                        fputs("Selected keyword variants did not change the fragment program.\n",
                            stderr);
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

int main(int argc, char **argv) {
    const char *cache = getenv("DXBC_USC_CACHE_DIR");
    if (argc != 3 || !cache || !cache[0]) {
        fprintf(stderr,
            "Usage: %s SOURCE_DIRECTORY EMPTY_OUTPUT_DIRECTORY\n"
            "Set DXBC_UNITY_CONTENTS_PATH to the selected 2022.3.22f1 Contents\n"
            "and DXBC_USC_CACHE_DIR to a fresh cache outside SOURCE_DIRECTORY.\n",
            argv[0]);
        return 2;
    }
    UnityCompilerChannel channel = {.socket_fd = -1};
    UnityCompilerPreprocessResponse regular;
    UnityCompilerPreprocessResponse dynamic;
    UnityCompilerPreprocessResponse cg;
    unity_compiler_preprocess_response_init(&regular);
    unity_compiler_preprocess_response_init(&dynamic);
    unity_compiler_preprocess_response_init(&cg);
    int result = 1;
    if (!unity_compiler_start_profiled(
            &channel, argv[1], "", UNITY_COMPILER_PROTOCOL_2022_3, true)) {
        goto cleanup;
    }
    UnityCompilerSessionCapabilities session;
    uint32_t valid_apis = 0;
    if (unity_compiler_capture_session_capabilities(&channel, &session) &&
        unity_compiler_session_capabilities_valid_apis(&session, &valid_apis) &&
        preprocess_fixture(&channel, argv[1], valid_apis, FIXTURE_HLSL, &regular) &&
        preprocess_fixture(&channel, argv[1], valid_apis, FIXTURE_DYNAMIC_HLSL, &dynamic) &&
        preprocess_fixture(&channel, argv[1], valid_apis, FIXTURE_CG, &cg) &&
        save_new(argv[2], "controlled.hlsl", fixture_body, sizeof(fixture_body) - 1) &&
        compile_variants(&channel, &regular.result.snippets[0], argv[1], argv[2], "") &&
        compile_variants(&channel, &cg.result.snippets[0], argv[1], argv[2], "cg-")) {
        puts("native_2022_graphics_cases=16 cache_replay=exact dynamic_keyword_capture=verified "
             "implicit_cg_includes=captured");
        result = 0;
    }
cleanup:
    unity_compiler_preprocess_response_free(&cg);
    unity_compiler_preprocess_response_free(&dynamic);
    unity_compiler_preprocess_response_free(&regular);
    unity_compiler_shutdown(&channel);
    return result;
}
