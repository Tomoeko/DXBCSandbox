// SPDX-License-Identifier: GPL-3.0-only
cbuffer Controls : register(b2) { float4 coefficients; };
float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float3 a = sin(left.xyz * coefficients.xyz + 0.217f);
    float3 b = sin(right.xyz * coefficients.zxy + 0.563f);
    float span = dot(a, float3(0.173f, 0.487f, 0.693f));
    float value = left.w * span + dot(b, float3(0.713f, 0.239f, 0.417f));
    float lower = dot(a.yzx, float3(0.613f, 0.197f, 0.349f));
    float upper = span + dot(b.zxy, float3(0.391f, 0.827f, 0.157f));
    float2 shifted = float2(value, upper) - lower;
    float fraction = saturate(shifted.x * (1.0f / shifted.y));
    float curve = fraction * fraction * (3.0f - 2.0f * fraction);
    return float4(curve * a + b, right.w);
}
