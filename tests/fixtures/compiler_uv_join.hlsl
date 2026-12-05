cbuffer Settings : register(b1) { float4 controls; };
Texture2D<float4> depth_table : register(t2);
Texture2D<float4> color_table : register(t4);
Texture2D<float4> layer_table : register(t5);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 shift : TEXCOORD1) : SV_Target {
    float2 gradient_x = ddx(uv);
    float2 gradient_y = ddy(uv);
    float2 primary_uv = uv;
    float2 layer_uv = uv.yx;
    [branch] if (controls.x) {
        float3 sample_position = float3(uv, 1.0f);
        uint counter = 0u;
        float bound = min(max(controls.y, 1.0f), 16.0f);
        [loop] while (true) {
            float step_index = float(asint(counter));
            [flatten] if (step_index >= bound) break;
            float height = depth_table.SampleLevel(table_sampler, sample_position.xy, 0).r;
            [branch] if (height >= sample_position.z) break;
            sample_position += float3(shift.xy * height, -0.013f);
            counter = asuint(asint(counter) + 1);
        }
        primary_uv = sample_position.xy;
        layer_uv = uv.yx + sample_position.xy - uv;
    } else {
        float height = depth_table.SampleLevel(table_sampler, uv, 0).r;
        primary_uv += shift.xy * height;
        layer_uv = uv.yx + controls.zw;
    }
    float4 color = color_table.SampleGrad(table_sampler, primary_uv, gradient_x, gradient_y);
    float4 layer = layer_table.Sample(table_sampler, layer_uv);
    uint alpha_bits = asuint(color.a) ^ asuint(shift.z);
    return float4(color.rgb + layer.rgb, asfloat(alpha_bits));
}
