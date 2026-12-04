// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> image : register(t0);
SamplerState image_sampler : register(s0);

struct FragmentInput {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

float4 main(FragmentInput input) : SV_Target {
    float3 color = image.Sample(image_sampler, input.uv).rgb;
    return float4(color * float3(0.2f, 0.3f, 0.4f), 1.0f) + float4(color * float3(0.0002f, 0.0003f, 0.0004f), 0.0f);
}
