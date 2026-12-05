cbuffer Settings : register(b1) { float4 controls; };
Texture2D<float4> sample_table : register(t2);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 shift : TEXCOORD1) : SV_Target {
    float3 result = shift;
    uint counter = 0u;
    float bound = min(max(controls.x, 1.0f), 16.0f);
    // The sample count makes FXC prefer a branch without the flatten attribute.
    [loop] while (true) {
        float step_index = float(asint(counter));
        [flatten] if (step_index >= bound) break;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.017000f, 0.062000f), 0).rgb * 0.023000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.034000f, 0.093000f), 0).rgb * 0.046000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.051000f, 0.124000f), 0).rgb * 0.069000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.068000f, 0.155000f), 0).rgb * 0.092000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.085000f, 0.186000f), 0).rgb * 0.115000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.102000f, 0.217000f), 0).rgb * 0.138000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.119000f, 0.248000f), 0).rgb * 0.161000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.136000f, 0.279000f), 0).rgb * 0.184000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.153000f, 0.310000f), 0).rgb * 0.207000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.170000f, 0.341000f), 0).rgb * 0.230000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.187000f, 0.372000f), 0).rgb * 0.253000f;
        result += sample_table.SampleLevel(table_sampler, uv + shift.xy * step_index + float2(0.204000f, 0.403000f), 0).rgb * 0.276000f;
        counter = asuint(asint(counter) + 1);
    }
    return float4(result, 1.0f);
}
