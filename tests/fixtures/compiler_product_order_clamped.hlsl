cbuffer Settings : register(b1) { float4 tuning; };
Texture2D<float4> base_table : register(t2);
Texture2D<float4> light_table : register(t4);
Texture2D<float4> shade_table : register(t6);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0) : SV_Target {
    float4 base = base_table.Sample(table_sampler, uv);
    float4 light = light_table.Sample(table_sampler, uv);
    float4 shade = shade_table.Sample(table_sampler, uv);
    float3 direct = base.rgb * light.rgb;
    float3 indirect = shade.rgb * light.rgb;
    indirect = min(direct, indirect);
    float3 border = light.a * tuning.rgb;
    indirect = lerp(indirect, direct, border);
    indirect = lerp(indirect, direct, shade.a);
    return float4(indirect * 0.739f + tuning.w, base.a);
}
