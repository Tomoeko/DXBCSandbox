// SPDX-License-Identifier: GPL-3.0-only
float4 main(float4 input : TEXCOORD0, float4 other : TEXCOORD1) : SV_Target {
    float3 tint = sin(input.xyz * other.w) + other.xyz;
    float basis = max(1.0f-abs(dot(tint, other.xyz)),0.0f);
    float squared = basis * basis;
    float cube = basis * squared;
    float threshold = basis * squared - 0.21875f;
    float width = abs(ddx_coarse(cube)) + abs(ddy_coarse(cube));
    float alpha = saturate(threshold / min(width + 0.046875f, 1.0f));
    return float4(tint * alpha + input.xyz * 0.0023f, 1.0f);
}
