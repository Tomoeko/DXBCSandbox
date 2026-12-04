// SPDX-License-Identifier: GPL-3.0-only
// Independently authored clamped threshold compiler fixture.
// D3DCompiler_47.dll 10.0.18362.1; main /T vs_5_0 /O1 (flags 4096).
// D3DStripShader flags 7; released SHA-256:
// 6c36d0df728df6284e36b184648c14f2ee61b5c30d1444a32755c8b5efdd3893
cbuffer Thresholds : register(b3) {
    float2 reservedPrefix;
    int cutoff0, cutoff1, cutoff2, cutoff3, cutoff4, cutoff5, cutoff6, cutoff7;
    float reservedMiddle;
    float level0, level1, level2, level3, level4, level5, level6, level7;
};
bool dxbc_threshold_mask(uint index, int cutoffs[8], float levels[8]) {
    float difference0 = (int)index - cutoffs[0];
    float difference1 = (int)index - cutoffs[1];
    float difference2 = (int)index - cutoffs[2];
    float difference3 = (int)index - cutoffs[3];
    float difference4 = (int)index - cutoffs[4];
    float difference5 = (int)index - cutoffs[5];
    float difference6 = (int)index - cutoffs[6];
    float difference7 = (int)index - cutoffs[7];
    float4 lower = float4(saturate(difference0 + 1), saturate(difference1 + 1), saturate(difference2 + 1), saturate(difference3 + 1)) *
        float4(saturate(-difference1), saturate(-difference2), saturate(-difference3), saturate(-difference4));
    float4 upper = float4(saturate(difference4 + 1), saturate(difference5 + 1), saturate(difference6 + 1), saturate(difference7 + 1)) *
        float4(saturate(-difference5), saturate(-difference6), saturate(-difference7), 1);
    return dot(lower, float4(levels[0], levels[1], levels[2], levels[3])) +
        dot(upper, float4(levels[4], levels[5], levels[6], levels[7]));
}
float4 main(uint index : SV_VertexID) : SV_Position {
    int cutoffs[8] = {cutoff0, cutoff1, cutoff2, cutoff3, cutoff4, cutoff5, cutoff6, cutoff7};
    float levels[8] = {level0, level1, level2, level3, level4, level5, level6, level7};
    uint mask;
    [branch] if (reservedPrefix.x) {
        uint bits = dot(round(float4(level0, level1, level2, level3)), float4(1, 2, 4, 8)) +
            dot(round(float4(level4, level5, level6, level7)), float4(16, 32, 64, 128));
        mask = ((index & bits) == index && index != 0) ? 0xFFFFFFFFu : 0u;
    } else {
        mask = dxbc_threshold_mask(index, cutoffs, levels) ? 0xFFFFFFFFu : 0u;
    }
    return asfloat(uint4(mask ^ index, index, 0u, 0u));
}
