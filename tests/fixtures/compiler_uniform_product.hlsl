// SPDX-License-Identifier: GPL-3.0-only
cbuffer ControlledInputs : register(b2) {
    float4 padding[3];
    float coefficient;
    float offset;
    float2 padding3;
    float4 tail[2];
};
float4 main(float4 position : POSITION, float3 normal : NORMAL, float scale : TEXCOORD0)
    : SV_Position {
    float4 local;
    local.x = offset * scale + 1.0f;
    static const float product = coefficient * 0.037f;
    local.y = product;
    local.x = local.x * local.y;
    return float4(normal * local.x + position.xyz, position.w);
}
