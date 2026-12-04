float4 main(float3 axis : TEXCOORD0, float3 direction : TEXCOORD1, float3 view : TEXCOORD2) : SV_Target {
    float alignment = dot(axis, direction);
    float view_alignment = max(dot(axis, view), 0.00017f);
    float light_alignment = max(dot(direction, view), 0.00029f);
    float3 result = float3(alignment, view_alignment, light_alignment);
    float combined = dot(result, float3(0.223f, 0.736f, 0.519f));
    return float4(combined.xxx, 1.0f);
}
