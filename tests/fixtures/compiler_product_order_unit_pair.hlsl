// SPDX-License-Identifier: GPL-3.0-only
cbuffer Settings : register(b1) { int alpha_mode; float lighting; float2 shift; };
Texture2D<float4> color_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 detail : TEXCOORD1) : SV_Target {
    uint selector = asuint(detail.z) & 7u;
    clip(selector ? 1.0f : -1.0f);
    float4 base_color = color_table.Sample(table_sampler, uv);
    float4 layer_color = color_table.Sample(table_sampler, uv + shift);
    float4 result = base_color;
    if (detail.x > 0.0f) {
        float alpha = alpha_mode == 1 ? layer_color.a : base_color.a;
        alpha = alpha_mode == 2 ? alpha * layer_color.a : alpha;
        alpha = alpha_mode == 3 ? saturate(alpha + layer_color.a) : alpha;
        alpha = alpha_mode == 4 ? saturate(alpha - layer_color.a) : alpha;
        float2 packet = alpha_mode ? float2(alpha, 1.0f) : float2(base_color.a, layer_color.a);
        float3 color = lerp(base_color.rgb, layer_color.rgb, packet.y * lighting);
        result = float4(color, packet.x);
    }
    return result;
}
