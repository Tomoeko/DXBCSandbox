// SPDX-License-Identifier: GPL-3.0-only
cbuffer FrameSettings : register(b0) {
    float4 settings[10];
};
Texture2D<float4> albedo_table : register(t0);
Texture2D<float4> height_table : register(t1);
Texture2D<float4> pigment_table : register(t2);
Texture2D<float4> coverage_table : register(t3);
SamplerState frame_sampler : register(s0);

struct Input {
    float4 uv01 : TEXCOORD0;
    float4 uv23 : TEXCOORD1;
    float3 direction : TEXCOORD2;
    float3 direct : TEXCOORD3;
    float3 ambient : TEXCOORD4;
    float sign : TEXCOORD5;
};

float4 main(Input input) : SV_Target {
    float4 color = albedo_table.SampleGrad(frame_sampler, input.uv01.xy,
        ddx(input.uv01.xy), ddy(input.uv01.xy));
    color += height_table.SampleLevel(frame_sampler, input.uv01.zw, 0);
    color += pigment_table.Sample(frame_sampler, input.uv23.xy);
    color += coverage_table.Sample(frame_sampler, input.uv23.zw);
    color *= float4(input.direct + input.ambient + input.direction, input.sign);
    return color * settings[0] + settings[9];
}
