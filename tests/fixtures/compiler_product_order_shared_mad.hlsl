cbuffer Settings : register(b1) { float4 controls; };
Texture2D<float4> color_table : register(t2);
Texture2D<float4> light_table : register(t4);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 extra : TEXCOORD1) : SV_Target {
    float4 color = color_table.Sample(table_sampler, uv);
    float3 light = light_table.Sample(table_sampler, uv).rgb;
    float3 retained = light * color.rgb;
    float3 combined = color.rgb * light + extra;
    float3 result = controls.w ? combined : retained * controls.rgb;
    return float4(result, color.a);
}
