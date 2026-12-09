// SPDX-License-Identifier: GPL-3.0-only
struct Outputs { float4 position : SV_POSITION; uint word : SV_RenderTargetArrayIndex; nointerpolation float3 direction : TEXCOORD5; };
Outputs main(float4 position : POSITION, float3 direction : NORMAL, uint instance : SV_InstanceID) {
    Outputs output;
    output.position = position;
    output.direction = direction;
    output.word = instance & 1u;
    return output;
}
