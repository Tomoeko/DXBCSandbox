Texture2D<float4> lookup_table : register(t3);
SamplerState lookup_sampler : register(s2);
float4 main(float4 input : TEXCOORD0) : SV_Target {
    const float resolution = 32.0f;
    const float inverse_resolution = 1.0f / resolution;
    float4 bounded = saturate(input * 1.173f - 0.091f);
    float4 atlas = (bounded - bounded * inverse_resolution) +
        float4(0.5f * inverse_resolution, 0.5f * inverse_resolution, 0.0f, inverse_resolution);
    float4 slices = saturate(atlas.zzww) * float4(resolution, 1.0f, resolution, 1.0f);
    float4 cells = floor(slices);
    float4 coordinates = (atlas.xyxy + cells) *
        float4(inverse_resolution, -1.0f, inverse_resolution, -1.0f) + float4(0, 1, 0, 1);
    float factor = abs(slices.x - cells.x);
    float4 first = lookup_table.SampleLevel(lookup_sampler, coordinates.xy, 0.0f);
    float4 second = lookup_table.SampleLevel(lookup_sampler, coordinates.zw, 0.0f);
    return lerp(first, second, factor);
}
