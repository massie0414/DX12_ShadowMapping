// シーンパス: シャドウマップを参照してライティングするピクセルシェーダー
#include "Common.hlsli"

Texture2D<float>       g_shadowMap     : register(t0);
SamplerComparisonState g_shadowSampler : register(s0);

struct PSInput
{
    float4 position  : SV_Position;
    float3 worldPos  : WORLDPOS;
    float3 normal    : NORMAL;
    float4 shadowPos : SHADOWPOS;
};

// 3x3 PCF (Percentage Closer Filtering) で影の輪郭を柔らかくする
float CalcShadowFactor(float4 shadowPos)
{
    // ライトのクリップ空間 -> NDC
    float3 ndc = shadowPos.xyz / shadowPos.w;

    // NDC -> テクスチャ座標 (Yは反転)
    float2 uv = ndc.xy * float2(0.5f, -0.5f) + 0.5f;
    float depth = ndc.z - g_shadowBias;

    float lit = 0.0f;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            float2 offset = float2(x, y) * g_shadowTexelSize;
            lit += g_shadowMap.SampleCmpLevelZero(g_shadowSampler, uv + offset, depth);
        }
    }
    lit /= 9.0f;

    // シャドウマップの範囲外は影なし扱い
    bool outside = any(uv < 0.0f) || any(uv > 1.0f) || depth > 1.0f;
    return outside ? 1.0f : lit;
}

float4 main(PSInput input) : SV_Target
{
    float3 N = normalize(input.normal);
    float3 L = -g_lightDir;
    float3 V = normalize(g_cameraPos - input.worldPos);
    float3 H = normalize(L + V);

    float3 albedo = g_color.rgb;
    if (g_color.a > 0.5f)
    {
        // 床用のチェッカー模様
        int2 cell = (int2)floor(input.worldPos.xz);
        float checker = ((cell.x + cell.y) & 1) ? 1.0f : 0.75f;
        albedo *= checker;
    }

    float shadow   = CalcShadowFactor(input.shadowPos);
    float NdotL    = saturate(dot(N, L));
    float specular = (NdotL > 0.0f) ? pow(saturate(dot(N, H)), 64.0f) * 0.4f : 0.0f;

    float3 ambient = albedo * 0.25f;
    float3 diffuse = albedo * NdotL;
    float3 color   = ambient + (diffuse + specular) * shadow;

    // 簡易ガンマ補正
    color = pow(saturate(color), 1.0f / 2.2f);
    return float4(color, 1.0f);
}
