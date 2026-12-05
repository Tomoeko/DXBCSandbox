Texture2D<float4> color_table : register(t2);
Texture2D<float4> overlay_table : register(t4);
SamplerState table_sampler : register(s1);
float4 main(float2 uv : TEXCOORD0, float3 extra : TEXCOORD1) : SV_Target {
    uint4 color = asuint(color_table.Sample(table_sampler, uv));
    uint4 overlay = asuint(overlay_table.Sample(table_sampler, uv));
    uint predicate = asuint(extra.x);
    uint3 selected = predicate ? color.xxz : overlay.yzw;
    uint folded = selected.y ^ (asuint(extra.y) & 0x003fffffu);
    return asfloat(uint4(selected.x, folded, selected.z, color.w));
}
