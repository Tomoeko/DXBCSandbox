// SPDX-License-Identifier: GPL-3.0-only
// Independently authored geometry compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T gs_4_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// a1ef9f641226f2e2e68b3401c9306f713ca9e9a1208f5a855ec85b67dda603b7
cbuffer Projection : register(b2) {
    row_major float4x4 projectionMatrices[3] : packoffset(c7);
};
cbuffer Controls : register(b5) {
    float4 reservedPrefix[2];
    float4 displacementScale;
    float3 reservedSpacing;
    uint pattern;
    uint viewIndex;
    float3 reservedSuffix;
    float4 reservedTail[2];
};
Texture2D<float4> displacement : register(t3);
SamplerState displacementSampler : register(s2);

struct Vertex {
    float3 position : TEXCOORD2;
    float2 uv : TEXCOORD4;
    float3 normal : TEXCOORD6;
    float fog : TEXCOORD8;
    uint code : TEXCOORD11;
    uint instance : SV_InstanceID;
    uint layer : SV_RenderTargetArrayIndex;
    int2 labels : TEXCOORD15;
};

struct Fragment {
    float4 clip : SV_POSITION;
    float2 uv : TEXCOORD4;
    float3 position : TEXCOORD2;
    float3 normal : TEXCOORD6;
    float side : TEXCOORD9;
    float fog : TEXCOORD8;
    uint instance : SV_InstanceID;
    uint layer : SV_RenderTargetArrayIndex;
    int2 labels : TEXCOORD15;
};

float3 blend(float3 a, float3 b, float3 c, float3 weights) {
    return a * weights.x + b * weights.y + c * weights.z;
}

float2 blend(float2 a, float2 b, float2 c, float3 weights) {
    return a * weights.x + b * weights.y + c * weights.z;
}

float blend(float a, float b, float c, float3 weights) {
    return a * weights.x + b * weights.y + c * weights.z;
}

float4 project(float3 position, uint matrixIndex) {
    float4 clip = projectionMatrices[matrixIndex][1] * position.y;
    clip = projectionMatrices[matrixIndex][0] * position.x + clip;
    clip = projectionMatrices[matrixIndex][2] * position.z + clip;
    return projectionMatrices[matrixIndex][3] + clip;
}

void appendPair(inout TriangleStream<Fragment> stream, inout Fragment output,
    Vertex vertices[3], float3 offsets[3], float3 weights) {
    output.uv = blend(vertices[0].uv, vertices[1].uv, vertices[2].uv, weights);
    output.normal = blend(vertices[0].normal, vertices[1].normal, vertices[2].normal, weights);
    output.fog = blend(vertices[0].fog, vertices[1].fog, vertices[2].fog, weights);
    float3 position = blend(vertices[0].position, vertices[1].position, vertices[2].position, weights);
    output.position = position;
    output.clip = project(position, viewIndex);
    output.clip.z -= 0.0002f;
    output.side = 0;
    output.instance = vertices[0].instance;
    output.layer = vertices[0].layer;
    output.labels = vertices[0].labels;
    stream.Append(output);
    position += blend(offsets[0], offsets[1], offsets[2], weights);
    output.position = position;
    output.clip = project(position, viewIndex);
    output.clip.z -= 0.0007f;
    output.side = 1;
    stream.Append(output);
}

[maxvertexcount(8)]
void main(triangle Vertex vertices[3], inout TriangleStream<Fragment> stream) {
    if (pattern == 7u) {
        uint seed = vertices[0].code * vertices[1].code;
        Fragment marker;
        marker.clip = project(vertices[0].position, viewIndex);
        marker.clip.x += (float)(seed & 255u) * 0.001f;
        marker.position = vertices[0].position;
        marker.normal = vertices[0].normal;
        marker.uv = vertices[0].uv;
        marker.fog = vertices[0].fog;
        marker.side = (float)(seed & 1u);
        marker.instance = vertices[0].instance;
        marker.layer = vertices[0].layer;
        marker.labels = vertices[0].labels;
        stream.Append(marker);
        stream.RestartStrip();
        return;
    }
    float3 offsets[3];
    offsets[0] = vertices[0].normal *
        displacement.SampleLevel(displacementSampler, vertices[0].uv, 0).x * displacementScale.x;
    offsets[1] = vertices[1].normal *
        displacement.SampleLevel(displacementSampler, vertices[1].uv, 0).x * displacementScale.x;
    offsets[2] = vertices[2].normal *
        displacement.SampleLevel(displacementSampler, vertices[2].uv, 0).x * displacementScale.x;
    Fragment output;
    if (pattern == 0) {
        appendPair(stream, output, vertices, offsets, float3(1, 0, 0));
        appendPair(stream, output, vertices, offsets, float3(0, 1, 0));
        appendPair(stream, output, vertices, offsets, float3(0, 0, 1));
    } else {
        appendPair(stream, output, vertices, offsets, float3(0.25f, 0.25f, 0.5f));
        appendPair(stream, output, vertices, offsets, float3(0.375f, 0.125f, 0.5f));
        appendPair(stream, output, vertices, offsets, float3(0.5f, 0.5f, 0));
    }
    appendPair(stream, output, vertices, offsets, float3(1, 0, 0));
    stream.RestartStrip();
}
