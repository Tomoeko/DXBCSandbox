// SPDX-License-Identifier: GPL-3.0-only
// Controlled GS input compiled with D3DCompiler 10.0.18362.1, compile flags
// 4096 and strip flags 7. Released container SHA-256:
// gs_4_0: b6097940ea186b9d1472a014b71adafe516e5c611b1ee52c90785611b28eee76
// gs_5_0: 2c6242a2c338ac0058a1669385c1a4088c81fc03ee2403df6c2a0f31831c7dbf
struct Vertex {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD1;
    uint layer : SV_RenderTargetArrayIndex;
    uint viewport : SV_ViewportArrayIndex;
    float2 clip : SV_ClipDistance0;
    float cull : SV_CullDistance0;
};
[maxvertexcount(1)]
void main(point Vertex input[1], inout PointStream<Vertex> stream) {
    stream.Append(input[0]);
}
