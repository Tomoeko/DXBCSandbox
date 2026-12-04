// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> BaseImage : register(t0);
Texture2D<float4> FilterImage : register(t2);
Texture2D<float4> GlowImage : register(t3);
SamplerState Filtering : register(s0);
cbuffer Controls : register(b3) { float4 filter_transform; float4 glow_transform; };
float4 main(float4 input : TEXCOORD0, float4 shade : TEXCOORD1) : SV_Target {
    float gain = sqrt(abs(input.w));
    float2 coordinates = input.zw * gain;
    float3 base = BaseImage.Sample(Filtering, input.xy).rgb;
    float3 color = base;
    float4 filtered = FilterImage.Sample(Filtering, coordinates * filter_transform.xy + filter_transform.zw);
    color *= lerp(1.0f, filtered.rgb, filtered.a);
    float4 glow = GlowImage.Sample(Filtering, coordinates * glow_transform.xy + glow_transform.zw) * float4(1.0f, 1.0f, 1.0f, 0.4375f);
    color += glow.rgb * glow.a;
    return float4(max(sin(color * gain) * shade.xyz, 0.0f) + base * 0.0017f, 1.0f);
}
