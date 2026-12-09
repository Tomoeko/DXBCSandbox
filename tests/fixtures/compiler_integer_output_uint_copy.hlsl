// SPDX-License-Identifier: GPL-3.0-only
struct Outputs { float4 position : SV_POSITION; nointerpolation uint4 words : TEXCOORD7; };
Outputs main(float4 position : POSITION, uint4 words : TEXCOORD7, uint condition : TEXCOORD8) {
    Outputs output;
    output.position = position;
    output.words = words;
    return output;
}
