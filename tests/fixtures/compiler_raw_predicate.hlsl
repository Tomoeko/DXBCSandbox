// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> test_texture : register(t0);
SamplerState test_sampler : register(s0);

float4 main(float4 coordinate : TEXCOORD0) : SV_Target {
    int flags = (int)round(coordinate.w);
    float4 color = coordinate;
    [branch] if (flags & 1) {
        color += test_texture.Sample(test_sampler, coordinate.xy);
    }
    clip((flags & 2) ? -1.0f : 1.0f);
    return color;
}
