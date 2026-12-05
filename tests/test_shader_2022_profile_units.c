// SPDX-License-Identifier: GPL-3.0-only

#include "io/serialized_shader.h"
#include "test_fixture.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #condition); return false; \
} } while (0)

static TypeTreeValue *child(TypeTreeValue *value, const char *name) {
    return (TypeTreeValue *)typetree_find_child(value, name);
}

static bool check_native_projection(void) {
    uint8_t *schema_bytes = NULL;
    size_t schema_size = 0;
    uint8_t *object_bytes = NULL;
    size_t object_size = 0;
    CHECK(test_fixture_decode_base64(DXBC_STAGE_PROFILE_SCHEMA, &schema_bytes, &schema_size));
    CHECK(test_fixture_decode_base64(DXBC_STAGE_PROFILE_OBJECT, &object_bytes, &object_size));
    ByteStream stream;
    stream_init(&stream, schema_bytes, schema_size);
    TypeTreeType schema = {0};
    CHECK(typetree_read_type(&schema, &stream, 22, true, false));
    CHECK(schema.type_id == 48 && stream.position == schema_size);
    stream_init(&stream, object_bytes, object_size);
    TypeTreeValue value = {0};
    int node = 0;
    CHECK(typetree_parse_value_ex(
        &schema, &node, &stream, &value, TYPETREE_PARSE_BORROW_BYTE_ARRAYS));
    CHECK(node == schema.node_count && stream.position == object_size);
    SerializedShaderSchemaProfile profile = 0;
    CHECK(serialized_shader_profile_from_unity_version("2022.3.22f1", &profile));
    CHECK(profile == SERIALIZED_SHADER_PROFILE_UNITY_2022_3_22F1);
    CHECK(!serialized_shader_profile_from_unity_version("2022.3.22f2", &profile));
    CHECK(!serialized_shader_profile_from_unity_version("2022.3.22f1-DWR", &profile));
    CHECK(!serialized_shader_profile_from_unity_version("2022.3.22f1-DWRL", &profile));
    CHECK(profile == SERIALIZED_SHADER_PROFILE_UNITY_2022_3_22F1);

    SerializedShader shader;
    serialized_shader_init(&shader);
    CHECK(serialized_shader_parse_with_profile(&shader, &value, profile));
    CHECK(strcmp(shader.name, "Controlled/StageMaskSchema") == 0);
    CHECK(shader.property_count == 1 && strcmp(shader.properties[0].name, "_ControlledTint") == 0);
    CHECK(shader.properties[0].def_value[0] == 0.25f && shader.properties[0].def_value[1] == 0.5f &&
          shader.properties[0].def_value[2] == 0.75f && shader.properties[0].def_value[3] == 1.0f);
    CHECK(shader.subshader_count == 1 && shader.subshaders[0].pass_count == 1);
    const SerializedPass *pass = shader.subshaders[0].passes;
    CHECK(pass->has_stage_keyword_state_masks && pass->serialized_keyword_state_mask_count == 0);
    CHECK(pass->subprogram_count[0] == 2 && pass->subprogram_count[1] == 2);
    for (int stage = 2; stage < 6; ++stage)
        CHECK(pass->subprogram_count[stage] == 0);

    const char *original_name = shader.name;
    TypeTreeValue *subshaders = child(child(&value, "m_ParsedForm"), "m_SubShaders");
    TypeTreeValue *passes = child(subshaders->array_val.elements, "m_Passes");
    TypeTreeValue *fragment = child(passes->array_val.elements, "progFragment");
    TypeTreeValue *mask = child(fragment, "m_SerializedKeywordStateMask");
    CHECK(mask && fragment->struct_val.count == 5);
    const ValueType original_type = mask->type;
    mask->type = VAL_TYPE_INT;
    CHECK(!serialized_shader_parse_with_profile(&shader, &value, profile));
    CHECK(shader.name == original_name);
    mask->type = original_type;
    fragment->struct_val.count = 4;
    CHECK(!serialized_shader_parse_with_profile(&shader, &value, profile));
    CHECK(shader.name == original_name);
    fragment->struct_val.count = 5;
    CHECK(!serialized_shader_parse_with_profile(
        &shader, &value, SERIALIZED_SHADER_PROFILE_UNITY_2021_3_35F1));
    CHECK(shader.name == original_name);
    CHECK(serialized_shader_parse_with_profile(&shader, &value, profile));

    serialized_shader_free(&shader);
    typetree_free_value(&value);
    typetree_free_type(&schema);
    mem_free(object_bytes, object_size);
    mem_free(schema_bytes, schema_size);
    return true;
}

int main(void) {
    if (!check_native_projection())
        return 1;
    if (g_allocations_count != 0 || g_allocated_bytes != 0)
        return 1;
    puts("Controlled native Unity 2022.3.22f1 shader projection passed.");
    return 0;
}
