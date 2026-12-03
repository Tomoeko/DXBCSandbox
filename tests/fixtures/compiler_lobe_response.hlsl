// SPDX-License-Identifier: GPL-3.0-only
// Controlled mathematical fixture; no material, avatar, or project inputs.
cbuffer LobeParameters : register(b0) {
    float4 coefficients[8];
};
Texture2D<float4> primary_map : register(t0);
Texture2D<float4> secondary_map : register(t1);
SamplerState linear_sampler : register(s0);

float evaluate_response(float strength, float3 coefficient, float3 direction) {
    float energy = max(0.0f, strength);
    float3 half_vector = 0.5f * coefficient;
    float length_value = length(half_vector);
    float angle = saturate(dot(normalize(half_vector), direction) * 0.5f + 0.5f);
    float exponent = 1.0f + 2.0f * length_value / energy;
    float base_value = (1.0f - length_value / energy) / (1.0f + length_value / energy);
    return energy * (base_value + (1.0f - base_value) * (exponent + 1.0f) * pow(angle, exponent));
}

float4 main(float2 uv : TEXCOORD0) : SV_Target {
    float4 combined = coefficients[0] + coefficients[1];
    combined = coefficients[2] + combined;
    float4 direction = combined.xyzz * rsqrt(dot(combined, combined));
    float3 strength = float3(coefficients[3].z, coefficients[4].z, coefficients[5].z) / 3.0f +
                      float3(coefficients[0].w, coefficients[1].w, coefficients[2].w);
    float3 directional;
    directional.x = evaluate_response(strength.x, coefficients[0].xyz, direction.xyz);
    directional.y = evaluate_response(strength.y, coefficients[1].xyz, direction.xyz);
    directional.z = evaluate_response(strength.z, coefficients[2].xyz, direction.xyz);
    float3 neutral;
    neutral.x = evaluate_response(strength.x, coefficients[0].xyz, 0.0f);
    neutral.y = evaluate_response(strength.y, coefficients[1].xyz, 0.0f);
    neutral.z = evaluate_response(strength.z, coefficients[2].xyz, 0.0f);
    neutral = max(neutral, 0.0f) + coefficients[7].xyz;
    directional = max(directional, 0.0f);
    float quadratic = direction.x * direction.x - direction.y * direction.y;
    float4 weights = direction * direction.ywzx;
    float3 residual = float3(dot(coefficients[3], weights), dot(coefficients[4], weights),
                            dot(coefficients[5], weights));
    residual = coefficients[6].xyz * quadratic + residual;
    float3 lit = max(residual + directional, 0.0f);
    float3 luminance_weights = float3(0.21f, 0.72f, 0.07f);
    float lit_luminance = dot(lit, luminance_weights);
    float neutral_luminance = dot(neutral, luminance_weights);
    float total = lit_luminance + neutral_luminance;
    float3 blended = lit * (lit_luminance / total) + neutral * (neutral_luminance / total);
    float3 mixed = neutral + lit;
    float ratio = max(dot(blended, luminance_weights) / dot(mixed, luminance_weights), 0.001f);
    float3 color = clamp(mixed * ratio, 0.001f, 1.0f);
    color = secondary_map.Sample(linear_sampler, uv).xyz * color;
    color = color * float3(0.2f, 0.4f, 0.8f) + primary_map.Sample(linear_sampler, uv).xyz * 0.001f;
    return float4(color, 1.0f);
}
