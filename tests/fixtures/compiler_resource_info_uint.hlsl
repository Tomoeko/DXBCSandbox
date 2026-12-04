// SPDX-License-Identifier: GPL-3.0-only
// Independently authored resource-info compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T ps_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// 8d7e2ee625b1d0422d0655bb158c923d75dc222c0ba48d501f56e3a7fb776a1e
Texture2DArray<float4> image : register(t2);
float4 main(float4 input : TEXCOORD3) : SV_Target {
    uint width, height, layers, levels;
    image.GetDimensions(asuint(input.x), width, height, layers, levels);
    uint4 bits = asuint(uint4(width, height, layers, levels));
    return asfloat(bits ^ asuint(input.y));
}
