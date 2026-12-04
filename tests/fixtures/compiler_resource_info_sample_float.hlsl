// SPDX-License-Identifier: GPL-3.0-only
// Independently authored sample-info compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T ps_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// bf8ddbea1813d1868e3eb3f8597948f84b8546a211f428f161d9c997ed9d4b92
Texture2DMS<float4> image : register(t2);
float4 main(float4 input : TEXCOORD3) : SV_Target {
    float width, height, samples;
    image.GetDimensions(width, height, samples);
    uint4 bits = asuint((float4)samples);
    return asfloat(bits ^ asuint(input.y));
}
