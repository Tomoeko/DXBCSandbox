// SPDX-License-Identifier: GPL-3.0-only
// Independently authored signed two-bit sum compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T vs_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// 7ecde7c4eb8942b8d007356dd865e8d0d8a96ec1e67de7b31d95f6601e27ea9b
cbuffer Controls : register(b2) { int4 flags; };
float4 main(float4 input : POSITION) : SV_Position {
    int2 masks = asint(input.xy) ^ flags.xy;
    int packed = (masks.x & 1) + ((masks.y << 1) & 2);
    float value = (float)packed;
    return float4(input.z, value * input.w, input.w + value, 1.0f);
}
