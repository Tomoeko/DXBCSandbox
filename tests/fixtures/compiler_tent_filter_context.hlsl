// SPDX-License-Identifier: GPL-3.0-only
cbuffer Parameters : register(b0) {
    float4 dimensions;
    float4 rows[4];
    float4 control;
};
Texture2D<float4> depth_texture : register(t0);
SamplerComparisonState depth_sampler : register(s0);
float4 FilterWeights(float offset) {
    float square = (offset + 0.5f) * (offset + 0.5f);
    float4 weights;
    weights.x = 0.5f * square - offset;
    weights.w = 0.5f * square;
    weights.y = 1.0f - offset;
    float left = min(offset, 0.0f);
    weights.y -= left * left;
    weights.z = 1.0f + offset;
    float right = max(offset, 0.0f);
    weights.z -= right * right;
    return weights * 0.44444f;
}
float ShadowFilter(float3 coordinate) {
    float2 texel = coordinate.xy * dimensions.zw;
    float2 center = floor(texel + 0.5f);
    float2 offset = texel - center;
    float4 horizontal = FilterWeights(offset.x);
    float4 vertical = FilterWeights(offset.y);
    float2 horizontal_sum = horizontal.xz + horizontal.yw;
    float2 vertical_sum = vertical.xz + vertical.yw;
    float2 horizontal_offset = horizontal.yw / horizontal_sum + float2(-1.5f, 0.5f);
    float2 vertical_offset = vertical.yw / vertical_sum + float2(-1.5f, 0.5f);
    horizontal_offset *= dimensions.xx;
    vertical_offset *= dimensions.yy;
    float2 origin = center * dimensions.xy;
    float result =
        horizontal_sum.x * vertical_sum.x *
        depth_texture.SampleCmpLevelZero(
            depth_sampler, origin + float2(horizontal_offset.x, vertical_offset.x), coordinate.z);
    result +=
        horizontal_sum.y * vertical_sum.x *
        depth_texture.SampleCmpLevelZero(
            depth_sampler, origin + float2(horizontal_offset.y, vertical_offset.x), coordinate.z);
    result +=
        horizontal_sum.x * vertical_sum.y *
        depth_texture.SampleCmpLevelZero(
            depth_sampler, origin + float2(horizontal_offset.x, vertical_offset.y), coordinate.z);
    result +=
        horizontal_sum.y * vertical_sum.y *
        depth_texture.SampleCmpLevelZero(
            depth_sampler, origin + float2(horizontal_offset.y, vertical_offset.y), coordinate.z);
    return result;
}

float4 main(float4 coordinate : TEXCOORD2, float4 color : TEXCOORD4) : SV_Target {
    float3 projected = (coordinate.xyz + control.xyz * coordinate.w) / color.w;
    float visible = color.z;
    if (color.x > control.y) { visible = ShadowFilter(projected); }
    float3 tint = sin(color.xyz * control.w);
    return float4(tint * visible + color.xyz * 0.0073f, 1.0f);
}
