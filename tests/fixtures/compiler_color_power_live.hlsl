cbuffer Settings : register(b1) { float4 tint; float4 curve; };
Texture2D<float4> color_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 detail : TEXCOORD1) : SV_Target {
    uint selection = asuint(detail.z) & 7u;
    clip(selection ? 1.0f : -1.0f);
    float4 color = color_table.Sample(table_sampler, uv);
    float3 retained_log = log2(abs(color.rgb));
    float3 powered = exp2(retained_log * curve.w);
    float3 result = powered.yzx * tint.rgb + retained_log * curve.z;
    return float4(result, color.a * powered.x);
}
