// SPDX-License-Identifier: GPL-3.0-only
struct Outputs { float4 position : SV_POSITION; nointerpolation float3 direction : TEXCOORD5; int word : TEXCOORD6; };
Outputs main(float4 position : POSITION, float3 direction : NORMAL, uint instance : SV_InstanceID) {
    Outputs output;
    output.position = position;
    output.direction = direction;
    output.word = asint(instance & 1u);
    return output;
}
