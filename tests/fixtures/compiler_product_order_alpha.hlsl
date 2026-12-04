cbuffer Settings : register(b1) { float4 tuning; };
Texture2D<float4> color_table : register(t2);
Texture2D<float4> overlay_table : register(t4);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float2 direction : TEXCOORD1) : SV_Target {
    float4 color = color_table.Sample(table_sampler, uv);
    float scale = dot(direction, float2(0.392f, 0.817f)) + 0.063f;
    float retained_alpha = color.a * scale;
    [branch] if (retained_alpha > tuning.z) {
        color.rgb += overlay_table.Sample(table_sampler, uv).rgb;
    }
    clip(color.a * scale - tuning.y);
    return float4(color.rgb * (retained_alpha * retained_alpha + 0.137f), retained_alpha);
}
