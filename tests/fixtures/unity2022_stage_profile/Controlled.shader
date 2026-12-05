// SPDX-License-Identifier: GPL-3.0-only
Shader "Controlled/StageMaskSchema" {
    Properties {
        _ControlledTint ("Tint", Color) = (0.25, 0.5, 0.75, 1)
    }
    SubShader {
        Tags { "RenderType" = "Opaque" }
        Pass {
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma target 4.0
            #pragma multi_compile_local __ CONTROL_TINT
            #include "UnityCG.cginc"
            float4 _ControlledTint;
            float4 vert(float4 position : POSITION) : SV_POSITION {
                return UnityObjectToClipPos(position);
            }
            float4 frag() : SV_Target {
                #ifdef CONTROL_TINT
                return _ControlledTint;
                #else
                return float4(0.125, 0.25, 0.5, 1.0);
                #endif
            }
            ENDCG
        }
    }
}
