// シーンパス: カメラ視点で描画する頂点シェーダー
#include "Common.hlsli"

struct VSOutput
{
    float4 position  : SV_Position;
    float3 worldPos  : WORLDPOS;
    float3 normal    : NORMAL;
    float4 shadowPos : SHADOWPOS; // ライトのクリップ空間座標
};

VSOutput main(VSInput input)
{
    VSOutput output;
    float4 worldPos  = mul(float4(input.position, 1.0f), g_world);
    output.position  = mul(worldPos, g_viewProj);
    output.worldPos  = worldPos.xyz;
    output.normal    = mul(input.normal, (float3x3)g_world);
    output.shadowPos = mul(worldPos, g_lightViewProj);
    return output;
}
