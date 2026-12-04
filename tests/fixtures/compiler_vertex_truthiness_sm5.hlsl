// SPDX-License-Identifier: GPL-3.0-only
// Independently authored float-to-boolean compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T vs_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// 7ff2d42ee3888023ffa1f16da1fc84a615e79b53de16d21390e82fefc8fcf253
cbuffer Controls : register(b2) { float4 coefficients; };
float4 main(float4 input : POSITION) : SV_Position {
    uint uniformMask = coefficients.w ? 0xFFFFFFFFu : 0u;
    uint inputMask = input.x ? 0xFFFFFFFFu : 0u;
    float value = input.y * input.z + coefficients.x;
    uint computedMask = value ? 0xFFFFFFFFu : 0u;
    return asfloat(uint4(uniformMask, inputMask, computedMask, asuint(input.w)));
}
