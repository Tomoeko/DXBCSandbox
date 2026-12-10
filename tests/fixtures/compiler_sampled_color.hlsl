// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> first_sample : register(t0);
Texture2D<float4> second_sample : register(t1);
SamplerState sample_state : register(s0);

float4 main(float2 uv : TEXCOORD0, float3 weight : TEXCOORD1) : SV_Target {
    float3 color = first_sample.Sample(sample_state, uv).xyz * float3(0.25f, 0.5f, 0.75f);
    [branch] if (any((asuint(color) & ~asuint(color)) != 0u)) {
        color = color + 1.0f;
    }
    float3 bias = second_sample.Sample(sample_state, uv).xyz * 0.125f;
    return float4(color * weight + bias, 1.0f);
}
