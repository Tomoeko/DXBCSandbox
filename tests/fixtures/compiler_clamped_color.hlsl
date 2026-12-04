// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> Image : register(t2);
SamplerState Filtering : register(s2);
cbuffer Controls : register(b3) { float4 scale; };
float4 main(float4 input : TEXCOORD0, float4 other : TEXCOORD1) : SV_Target {
    float3 sampled = Image.Sample(Filtering, input.xy).rgb;
    float3 value = max(other.xyz * scale.xyz + sampled, 0.0f);
    return float4(sampled * 0.0017f + value, 1.0f);
}
