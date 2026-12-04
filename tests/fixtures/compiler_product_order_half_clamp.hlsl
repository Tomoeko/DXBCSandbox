// SPDX-License-Identifier: GPL-3.0-only
cbuffer Controls : register(b2) { float4 coefficients; };
float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float4 color = sin(left * coefficients + 0.219f);
    float3 lower = cos(right.xyz * coefficients.zxy + 0.573f);
    float factor = sin(right.w * 0.417f + 0.263f);
    float3 product = factor * color.xyz;
    float3 attenuated = mad(product, -0.5f, color.xyz);
    float3 result = max(attenuated, lower);
    return float4(result * color.w + lower * 0.317f, factor);
}
