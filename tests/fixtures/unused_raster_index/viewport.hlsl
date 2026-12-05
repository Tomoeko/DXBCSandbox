// SPDX-License-Identifier: GPL-3.0-only
struct Input {
    float4 position : POSITION;
    uint unusedRasterIndex : SV_ViewportArrayIndex;
};
struct Output {
    float4 position : SV_Position;
    uint rasterIndex : SV_ViewportArrayIndex;
};
Output main(Input input) {
    Output output;
    output.position = input.position;
    output.rasterIndex = 0;
    return output;
}
