cbuffer Settings : register(b1) { float4 tuning; };
Texture2D<float4> color_table : register(t2);
Texture2D<float4> overlay_table : register(t4);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 direction : TEXCOORD1) : SV_Target {
    float4 color = color_table.Sample(table_sampler, uv);
    float scale = dot(direction.xy, float2(0.431f, 0.683f)) + 0.117f;
    float3 retained = color.rgb * scale;
    float4 overlay;
    [branch] if (retained.x > tuning.w) {
        overlay = overlay_table.Sample(table_sampler, uv);
    } else {
        overlay = tuning;
    }
    float3 difference = mad(-color.rgb, scale, overlay.rgb);
    float3 mixed = overlay.a * difference + retained;
    float3 result = lerp(mixed, color.rgb * scale, direction.z);
    return float4(result * 0.739f + retained * 0.173f, color.a);
}
