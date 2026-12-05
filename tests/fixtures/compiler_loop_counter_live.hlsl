cbuffer Settings : register(b1) { float4 controls; };
Texture2D<float4> height_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 shift : TEXCOORD1) : SV_Target {
    uint selection = asuint(shift.z) & 7u;
    clip(selection ? 1.0f : -1.0f);
    float3 position = float3(uv, controls.z);
    uint counter = 0u;
    [loop] while (true) {
        float step_index = float(asint(counter));
        [flatten] if (step_index >= controls.x) break;
        float3 next_position = position + shift;
        float4 height = height_table.SampleLevel(table_sampler, next_position.xy, 0.0f);
        if (height.x >= next_position.z) {
            position = next_position;
            break;
        }
        counter += 1u;
        position = next_position;
    }
    return float4(position, controls.y + float(asint(counter)));
}
