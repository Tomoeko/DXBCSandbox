Texture2D<float4> color_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float angle : TEXCOORD1) : SV_Target {
    float sine_value, cosine_value;
    sincos(angle, sine_value, cosine_value);
    float2 centered = uv - 0.5f;
    float2 rotated = float2(
        centered.x * cosine_value - centered.y * sine_value,
        centered.x * sine_value + centered.y * cosine_value);
    return color_table.SampleLevel(table_sampler, rotated + 0.5f, 0.0f);
}
