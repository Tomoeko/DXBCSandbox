// SPDX-License-Identifier: GPL-3.0-only
cbuffer Frame : register(b4) { float4 rows[3]; float4 controls; };
Texture2D<float4> color_table : register(t1);
SamplerState color_sampler : register(s3);
float4 main(float2 uv : TEXCOORD0, float3 detail : TEXCOORD1) : SV_Target {
    uint selector = asuint(detail.z) & 7u;
    clip(selector ? 1.0f : -1.0f);
    float3 color = color_table.Sample(color_sampler, uv).rgb;
    float3 column = float3(rows[0].z, rows[1].z, rows[2].z);
    bool choose_color = detail.x > controls.x;
    float3 selected = choose_color ? color.zxy : column.zxy;
    return float4(normalize(selected), dot(color, detail) + dot(column.zxy, detail) + (choose_color ? controls.z : controls.w));
}
