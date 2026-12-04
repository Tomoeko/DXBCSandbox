// SPDX-License-Identifier: GPL-3.0-only
// Controlled GS input compiled with D3DCompiler 10.0.18362.1, gs_4_0,
// compile flags 4096 and strip flags 7. Released container SHA-256:
// b14ae809fb54c283c6f0badfd5ce64204efaf98031cf7ebbceeb8fdb3e5e85f0
// With SIGNED_TAG=1:
// c599cf7c4ac80514c9bef3cfc0f7d5314b13b300804a6cbfeec0dad8bcebad32
struct Vertex {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD1;
    float fog : TEXCOORD5;
#if defined(SIGNED_TAG)
    int tag : TEXCOORD9;
#else
    uint tag : TEXCOORD9;
#endif
};

struct Fragment {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD1;
    float fog : TEXCOORD5;
    float tagBits : TEXCOORD9;
};

[maxvertexcount(1)]
void main(point Vertex input[1], inout PointStream<Fragment> stream) {
    Fragment output;
    output.position = input[0].position;
    output.uv = input[0].uv;
    output.fog = input[0].fog;
    output.tagBits = asfloat(input[0].tag);
    stream.Append(output);
}
