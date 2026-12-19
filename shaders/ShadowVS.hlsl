// シャドウパス: ライト視点で深度のみを書き込む頂点シェーダー
#include "Common.hlsli"

float4 main(VSInput input) : SV_Position
{
    float4 worldPos = mul(float4(input.position, 1.0f), g_world);
    return mul(worldPos, g_lightViewProj);
}
