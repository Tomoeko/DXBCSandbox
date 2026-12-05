// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> normal_table : register(t2);
SamplerState normal_sampler : register(s1);
cbuffer NormalInputs : register(b3) { float4 settings; };
float4 main(float2 uv : TEXCOORD0, float3 basis : TEXCOORD1) : SV_Target {
    float4 packed_value = normal_table.Sample(normal_sampler, uv);
    packed_value.w *= packed_value.x;
    float2 axes = packed_value.wy * 2.0f - 1.0f;
    axes *= settings.x;
    float depth = sqrt(1.0f - min(dot(axes,axes),1.0f));
    return float4(axes,depth,1.0f);
}
