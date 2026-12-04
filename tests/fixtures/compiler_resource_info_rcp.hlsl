// SPDX-License-Identifier: GPL-3.0-only
// Independently authored resource-info compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T ps_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// 9489a2c93a48431391f05d7aa7dd0f503dc83fa395de8c578cfffe7d980e8484
Texture2DArray<float4> image : register(t2);
float4 main(float4 input : TEXCOORD3) : SV_Target {
    float width, height, layers, levels;
    image.GetDimensions(asuint(input.x), width, height, layers, levels);
    uint4 bits = asuint(float4(1.0f / width, 1.0f / height, layers, levels));
    return asfloat(bits ^ asuint(input.y));
}
