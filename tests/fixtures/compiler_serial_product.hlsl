// SPDX-License-Identifier: GPL-3.0-only
float4 main(float3 coordinates : TEXCOORD0, float3 tint : TEXCOORD1) : SV_Target {
    float root = 1.0f - abs(coordinates.x);
    float product = root * root;
    // FXC association fence; this integer identity is false for every bit pattern.
    [branch] if ((asuint(product) ^ asuint(product)) != 0u) { product = 0.0f; }
    product = product * root;
    [branch] if ((asuint(product) ^ asuint(product)) != 0u) { product = 0.0f; }
    product = product * root;
    [branch] if ((asuint(product) ^ asuint(product)) != 0u) { product = 0.0f; }
    product = product * root;
    return float4(tint * (product * 0.73f + 0.27f), root * coordinates.y);
}
