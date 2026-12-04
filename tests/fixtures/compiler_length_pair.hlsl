cbuffer Metrics : register(b2) { float4 coefficients[7]; };
float4 main(float2 uv : TEXCOORD0) : SV_Target {
    float2 magnitude = float2(length(coefficients[1]), length(coefficients[4]));
    float2 result = magnitude * uv + float2(0.137f, 0.823f);
    return float4(result, result.x + result.y * 0.463f, 1.0f);
}
