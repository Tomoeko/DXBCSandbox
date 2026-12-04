// SPDX-License-Identifier: GPL-3.0-only
cbuffer Controls : register(b3) { float4 coefficients; };
float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float value = saturate(dot(left.xyz, coefficients.xyz) + coefficients.w);
    float polynomial = mad(value, -2.0f, 3.0f);
    float square = value * value;
    float inverse = mad(-polynomial, square, 1.0f);
    float weight = max(0.0f, inverse);
    float3 color = sin(right.xyz * coefficients.zxy + 0.319f);
    return float4(max(color, 0.0f) * weight + left.xyz * 0.217f, right.w);
}
