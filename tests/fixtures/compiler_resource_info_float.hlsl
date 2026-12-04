// SPDX-License-Identifier: GPL-3.0-only
// Independently authored resource-info compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T ps_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// 5a2842ebf669ad7ef779f84ab0068756205c86d9bec2f30622a07161c9ab07db
Texture2DArray<float4> image : register(t2);
float4 main(float4 input : TEXCOORD3) : SV_Target {
    float width, height, layers, levels;
    image.GetDimensions(asuint(input.x), width, height, layers, levels);
    uint4 bits = asuint(float4(width, height, layers, levels));
    return asfloat(bits ^ asuint(input.y));
}
