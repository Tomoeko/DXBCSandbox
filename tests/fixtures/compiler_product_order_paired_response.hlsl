// SPDX-License-Identifier: GPL-3.0-only
cbuffer Controls : register(b2) { float4 coefficients; };

float4 main(float4 left : TEXCOORD0, float4 right : TEXCOORD1) : SV_Target {
    float3 first = 0;
    float3 second = 0;
    float3 factors = sin(right.xyz * coefficients.zxy + 0.29f);
    [unroll] for (int lane = 0; lane < 3; ++lane) {
        float3 normal = normalize(left.xyz + coefficients.xyz * (0.37f + lane));
        float angle = dot(normal, right.xyz);
        float phase = angle + 1.0f;
        float secondary = angle + 2.0f;
        float base = (1.0f - angle) / (1.0f + angle);
        float weight = secondary * (1.0f - base);
        float a = exp2(-phase);
        float b = exp2(coefficients.w * phase);
        weight *= sin(b);
        float a_out = mad(weight, a, base);
        float b_out = mad(weight, b, base);
        first[lane] = factors[lane] * b_out;
        second[lane] = factors[lane] * a_out;
    }
    float3 a = max(first, 0.0f);
    float3 b = max(second, 0.0f);
    return float4(a + b * coefficients.xyz, 1);
}
