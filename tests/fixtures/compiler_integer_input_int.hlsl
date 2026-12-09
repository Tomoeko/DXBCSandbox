// SPDX-License-Identifier: GPL-3.0-only
float4 main(nointerpolation int4 words : TEXCOORD7) : SV_Target {
    return asfloat(words);
}
