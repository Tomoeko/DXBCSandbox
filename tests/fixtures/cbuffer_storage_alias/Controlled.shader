Shader "Controlled/StorageAliases" {
Properties { First ("First", Float) = 0.25 Last ("Last", Float) = 0.75 }
SubShader { Pass { HLSLPROGRAM
#pragma target 5.0
#pragma vertex vert
#pragma fragment frag
cbuffer ControlledStorage {
    float Slots[4] : packoffset(c0);
    float First : packoffset(c0);
    float Last : packoffset(c3);
};
float4 vert(float4 position : POSITION) : SV_Position { return position; }
float4 frag(float4 position : SV_Position) : SV_Target {
    return (Slots[(uint)position.x & 3] + First * Last).xxxx;
}
ENDHLSL } } }