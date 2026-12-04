// SPDX-License-Identifier: GPL-3.0-only
// Independently authored polar compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T ps_4_0 or ps_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; fixture hashes recorded in the unit test.
cbuffer Controls : register(b2) { float4 affine; };
float4 main(float4 input : SV_Position) : SV_Target {
    float2 coordinates = input.xy * affine.xy + affine.zw;
    float angle = atan2(coordinates.y, coordinates.x);
    float radius = length(coordinates);
    float sine, cosine;
    sincos(angle, sine, cosine);
    return float4(radius * cosine, radius * sine, input.z + coordinates.x, input.w);
}
