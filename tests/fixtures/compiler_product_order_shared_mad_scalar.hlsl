cbuffer Settings : register(b1) { float4 controls; };
Texture2D<float4> color_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 extra : TEXCOORD1) : SV_Target {
    float4 color = color_table.Sample(table_sampler, uv);
    float retained = color.r * controls.x;
    float combined = color.r * controls.x - extra.x;
    float result = controls.w ? combined : retained * controls.y;
    return float4(result, color.gba);
}
