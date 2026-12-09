// SPDX-License-Identifier: GPL-3.0-only
struct SampleInput {
    nointerpolation uint token : TEXCOORD2;
    nointerpolation float3 channels : TEXCOORD3;
};
float4 main(SampleInput sample) : SV_Target {
    return float4(sample.channels, asfloat(sample.token));
}
