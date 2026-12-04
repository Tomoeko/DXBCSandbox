// SPDX-License-Identifier: GPL-3.0-only
cbuffer Transforms : register(b3) { float4 coefficients; };
float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float4 a = sin(left * coefficients + 0.193f);
    float4 b = sin(right * coefficients.zwxy + 0.367f);
    float gate = dot(a, b);
    float tag = gate + dot(a.wxyz, b);
    [branch] if (gate > coefficients.w) b = sin(b + coefficients.x);
    float3 normal = normalize(cross(a.xyz, b.xyz));
    return float4(tag * normal.x, normal * a.w + b.xyz + a.xyz * b.w);
}
