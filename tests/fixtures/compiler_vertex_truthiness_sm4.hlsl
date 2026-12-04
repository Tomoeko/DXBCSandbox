// SPDX-License-Identifier: GPL-3.0-only
// Independently authored float-to-boolean compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T vs_4_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// bfeee017e5181f7bf87d256f6ece13fb0b1799d885f628e32737a9c162545305
cbuffer Controls : register(b2) { float4 coefficients; };
float4 main(float4 input : POSITION) : SV_Position {
    uint uniformMask = coefficients.w ? 0xFFFFFFFFu : 0u;
    uint inputMask = input.x ? 0xFFFFFFFFu : 0u;
    float value = input.y * input.z + coefficients.x;
    uint computedMask = value ? 0xFFFFFFFFu : 0u;
    return asfloat(uint4(uniformMask, inputMask, computedMask, asuint(input.w)));
}
