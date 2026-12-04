// SPDX-License-Identifier: GPL-3.0-only
// Independently authored sampled normal-scale compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T vs_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// d5e468a529e5d65199c8ae81f380ba187516a68c81e7950bfe17aac102d5bf22
cbuffer Controls : register(b4) { float4 coefficients; };
Texture2D<float4> normalTexture : register(t2);
SamplerState normalSampler : register(s3);
struct VertexInput {
    float4 position : POSITION;
    float2 uv : TEXCOORD0;
    float3 base : TEXCOORD1;
    float3 basis0 : TEXCOORD2;
    float3 basis1 : TEXCOORD3;
    float3 basis2 : TEXCOORD4;
    uint index : SV_VertexID;
};
float4 main(VertexInput input) : SV_Position {
    float3 base = sin(input.base) * coefficients.xyz;
    float4 packed = normalTexture.SampleLevel(normalSampler, input.uv + base.xy, 0);
    packed.w *= packed.x;
    float3 normal;
    normal.xy = packed.wy * 2.0 - 1.0;
    normal.xy *= coefficients.w;
    normal.z = sqrt(1.0 - saturate(dot(normal.xy, normal.xy)));
    normal.xy += base.xy;
    normal.z = base.z * normal.z;
    normal = normalize(normal);
    float3 world = normal.y * input.basis1 + normal.x * input.basis0 + normal.z * input.basis2;
    float4 output = float4(world, input.position.w);
    output.x = asfloat(asuint(output.x) ^ input.index);
    return output;
}
