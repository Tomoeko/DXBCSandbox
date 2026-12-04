// SPDX-License-Identifier: GPL-3.0-only
// Independently authored cubic affine-transform compiler fixture.
float4 main(float4 input : TEXCOORD0) : SV_Target {
    float root0 = input.x + input.y * 0.375f;
    root0 += input.z * 0.21875f;
    float root1 = input.x - input.y * 0.109375f;
    root1 -= input.z * 0.0625f;
    float root2 = input.x - input.y * 0.09375f;
    root2 -= input.z * 1.296875f;
    float cube0 = root0 * root0 * root0;
    float cube1 = root1 * root1 * root1;
    float cube2 = root2 * root2 * root2;
    float3 result;
    result.r = cube0 * 3.625f - cube1 * 2.875f + cube2 * 0.375f;
    result.g = cube0 * -1.125f + cube1 * 2.25f - cube2 * 0.3125f;
    result.b = cube0 * -0.015625f - cube1 * 0.6875f + cube2 * 1.75f;
    return float4(result, input.w);
}
