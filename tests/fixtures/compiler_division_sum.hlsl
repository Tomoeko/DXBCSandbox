float4 main(float3 axis : TEXCOORD0, float3 direction : TEXCOORD1) : SV_Target {
    float first = dot(axis, float3(0.263f, 0.619f, 0.118f));
    float second = dot(direction, float3(0.263f, 0.619f, 0.118f));
    float total = second + first;
    float2 response = float2(first / total, second / total);
    return float4(response, response.x + response.y * 0.427f, 1.0f);
}
