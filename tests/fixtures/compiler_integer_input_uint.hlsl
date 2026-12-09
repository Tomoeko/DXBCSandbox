// SPDX-License-Identifier: GPL-3.0-only
float4 main(nointerpolation uint4 words : TEXCOORD7) : SV_Target {
    return asfloat(words);
}
