// SPDX-License-Identifier: GPL-3.0-only
cbuffer Material : register(b0) { float4 first_color; float4 second_color; };
float4 main(float3 direction : TEXCOORD0, float3 normal : TEXCOORD1, float3 surface : TEXCOORD2) : SV_Target {
    float alignment = max(0.000030517578125f, dot(direction, normal));
    float3 reflected = second_color.xyz * surface;
    float3 result = max(reflected, 0.0f);
    result = mad(normal, float3(0.23f, 0.41f, 0.67f), result);
    result = mad(reflected, float3(0.71f, 0.53f, 0.37f), result);
    return float4(result * alignment, alignment * first_color.w);
}
