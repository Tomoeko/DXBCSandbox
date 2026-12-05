// SPDX-License-Identifier: GPL-3.0-only
cbuffer Settings : register(b1) { float4 controls; };
Texture2D<float4> height_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 shift : TEXCOORD1) : SV_Target {
    uint selection = asuint(shift.z) & 7u;
    clip(selection ? 1.0f : -1.0f);
    float3 position = float3(uv, controls.z);
    float previous_height = 0.0f;
    float current_height = 0.0f;
    uint counter = 0u;
    [loop] while (true) {
        float step_index = float(asint(counter));
        [flatten] if (step_index >= controls.x) break;
        float3 next_position = position + shift;
        float4 height = height_table.SampleLevel(table_sampler, next_position.xy, 0.0f);
        if (height.x >= next_position.z) {
            previous_height = current_height;
            current_height = height.x;
            position = next_position;
            break;
        }
        counter += 1u;
        previous_height = current_height;
        current_height = height.x;
        position = next_position;
    }
    return float4(position.xy, previous_height + current_height, position.z);
}
