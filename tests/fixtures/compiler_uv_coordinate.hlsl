cbuffer TransformInputs : register(b2) {
    float4 transform;
    float4 motion;
    int copy_coordinate;
    int flip_coordinate;
    int mirror_coordinate;
    int hide_coordinate;
};
cbuffer FrameInputs : register(b0) {
    float4 frame;
};
Texture2D<float4> color_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float angle : TEXCOORD1, float4 tint : TEXCOORD2) : SV_Target {
    [branch] if (tint.w > 0.0f) {
        float4 mapping = transform + float4(0.0f, 0.0f, motion.xy) * frame.y;
        float2 coordinate = uv;
        if (copy_coordinate) coordinate.x = abs(coordinate.x - 0.5f) + 0.5f;
        coordinate = coordinate * mapping.xy + mapping.zw;
        if (flip_coordinate && uv.x < 0.5f) coordinate.x = 1.0f - coordinate.x;
        if (mirror_coordinate) coordinate.x = 1.0f - coordinate.x;
        if (hide_coordinate) coordinate.x = -1.0f;
        coordinate = (coordinate - mapping.zw) / mapping.xy;
        float sine_value, cosine_value;
        sincos(angle, sine_value, cosine_value);
        coordinate -= 0.5f;
        coordinate = float2(coordinate.x * cosine_value - coordinate.y * sine_value,
                       coordinate.x * sine_value + coordinate.y * cosine_value);
        coordinate += 0.5f;
        return color_table.SampleLevel(table_sampler, coordinate * mapping.xy + mapping.zw, 0.0f);
    }
    return tint;
}
