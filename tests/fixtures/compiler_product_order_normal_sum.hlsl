// SPDX-License-Identifier: GPL-3.0-only
cbuffer Controls : register(b2) { float4 coefficients; };

float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float3 delta = sin(left.xyz * coefficients.xyz) + cos(right.xyz);
    float inverse_length = rsqrt(dot(delta, delta));
    float3 direction = delta * inverse_length;
    float3 normal = sin(right.zxy * coefficients.yzx + dot(direction, left.xyz));
    float3 sum = delta * inverse_length + normal;
    float3 half_direction = sum * rsqrt(max(dot(sum, sum), 0.001f));
    return float4(dot(direction, half_direction), dot(normal, half_direction), direction.x, 1);
}
