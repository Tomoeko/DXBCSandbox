// SPDX-License-Identifier: GPL-3.0-only
// Independently authored sample-info compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T ps_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// 1b235ac68ff96929fb8fd7e1581d7c36e4ded618ec9e458771ea30ed7305a7e2
Texture2DMS<float4> image : register(t2);
float4 main(float4 input : TEXCOORD3) : SV_Target {
    uint width, height, samples;
    image.GetDimensions(width, height, samples);
    uint4 bits = asuint((uint4)samples);
    return asfloat(bits ^ asuint(input.y));
}
