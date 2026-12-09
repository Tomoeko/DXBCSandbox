// SPDX-License-Identifier: GPL-3.0-only
cbuffer ControlledInputs : register(b2) {
    float4 padding0;
    float4 tint;
    float4 padding2;
    float3 padding3;
    int selection;
    float4 padding4[2];
};
Texture2D<float4> controlledTexture : register(t1);
SamplerState controlledSampler : register(s2);
float4 main(float2 uv : TEXCOORD0) : SV_Target {
    float4 sampled = controlledTexture.Sample(controlledSampler, uv);
    bool4 selected = selection.xxxx == int4(5, 7, 11, 13);
    return selected ? sampled : tint;
}
