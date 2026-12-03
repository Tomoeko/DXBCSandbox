// SPDX-License-Identifier: GPL-3.0-only
cbuffer Probe : register(b0) { float4 control; };
float4 main(float4 value : TEXCOORD0) : SV_Target {
    float attenuation = dot(value, control.wxyz);
    float scale = (half)((dot(value, control) + attenuation + 1.0f) * 0.5f);
    float product = attenuation * scale;
    float width = abs(ddx_coarse(product)) + abs(ddy_coarse(product));
    return float4(width * width, width + 1.0f, 0.0f, 1.0f);
}
