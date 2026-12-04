// SPDX-License-Identifier: GPL-3.0-only
cbuffer Controls : register(b2) { float4 coefficients; };

float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float3 first = sin(left.xyz * coefficients.xyz);
    float3 second = cos(right.zxy * coefficients.zxy);
    float alignment = dot(first, second);
    float luminance = dot(first, float3(0.271f, 0.617f, 0.112f));
    float incidence = dot(first, sin(right.xyz));
    float strength = saturate(incidence);
    float3 gated = strength * cos(left.xyz);
    float shifted = incidence * 0.5f + 0.5f;
    float2 complements = float2(1.0f - alignment, 1.0f - shifted);
    float2 curve = saturate(complements + complements);
    curve = curve * curve * (3.0f - 2.0f * curve);
    return float4(gated * curve.x + luminance * curve.y * first, luminance);
}
