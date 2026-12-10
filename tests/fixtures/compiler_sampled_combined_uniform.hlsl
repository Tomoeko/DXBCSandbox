// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> first_sample : register(t0);
Texture2D<float4> second_sample : register(t1);
SamplerState sample_state : register(s0);
cbuffer Uniforms : register(b0) {
    float3 base_color : packoffset(c0);
}
float4 main(float2 uv : TEXCOORD0, float3 weight : TEXCOORD1) : SV_Target {
    float3 first = first_sample.Sample(sample_state, uv).xyz;
    float3 second = second_sample.Sample(sample_state, uv).xyz;
    float3 color = first * second;
    color = color * float3(0.25f, 0.5f, 0.75f);
    [branch] if (any((asuint(color) & ~asuint(color)) != 0u)) {
        color = color + 1.0f;
    }
    float3 mixed = color * weight - base_color;
    return float4(mixed * weight, 1.0f);
}
