float4 main(float3 input : TEXCOORD0) : SV_Target {
    float magnitude = length(input.xy);
    float first = magnitude / input.z;
    float second = (magnitude + magnitude) / input.z;
    float2 response = float2(first, second);
    return float4(response, response.x + response.y * 0.173f, 1.0f);
}
