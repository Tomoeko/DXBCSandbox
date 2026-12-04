// SPDX-License-Identifier: GPL-3.0-only
cbuffer Controls : register(b3) { float4 affine; };
float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float3 a = sin(left.xyz * affine.xyz + affine.w);
    float3 b = sin(right.xyz * affine.zxy + affine.x);
    float3 normal = normalize(cross(a, b));
    return float4(normal * left.w + a + b + right.xyz, 1.0f);
}
