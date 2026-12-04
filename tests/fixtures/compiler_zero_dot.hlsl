// SPDX-License-Identifier: GPL-3.0-only
cbuffer Controls : register(b3) { float4 coefficients; };
float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float3 a = sin(left.xyz * coefficients.xyz + 0.281f);
    float3 b = sin(right.xyz * coefficients.zxy + 0.619f);
    [branch] if (left.w > right.w) {
        a = sin(a + b);
        b = cos(b - a);
    } else {
        a = cos(a - b);
        b = sin(b + a);
    }
    bool empty = (dot(a, a) == 0.0f) && (dot(b, b) == 0.0f);
    float3 selected = empty ? float3(0.173f, 0.487f, 0.693f) : a + b;
    return float4(selected, left.w);
}
