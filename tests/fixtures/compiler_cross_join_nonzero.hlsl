// SPDX-License-Identifier: GPL-3.0-only
cbuffer Settings : register(b1) { uint enabled; float3 controls; };
Texture2D<float4> direction_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 direction : TEXCOORD1) : SV_Target {
    uint selector = asuint(direction.z) & 7u;
    clip(selector ? 1.0f : -1.0f);
    float3 normal = normalize(direction);
    float3 tangent;
    if (enabled) {
        float3 sampled = direction_table.Sample(table_sampler, uv).xyz * 2.0f - 1.0f;
        tangent = cross(normal, sampled);
    } else {
        tangent = float3(0.0f, 1.0f, 0.0f);
    }
    float3 result = tangent + normal * controls.x;
    if (controls.y > 0.0f) {
        result *= direction_table.Sample(table_sampler, uv + controls.yz).rgb;
    }
    return float4(result, dot(tangent, normal));
}
