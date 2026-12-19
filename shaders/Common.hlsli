// 全シェーダー共通の定数バッファ定義

// b0: フレーム単位の定数（ルートCBV）
cbuffer FrameCB : register(b0)
{
    float4x4 g_viewProj;        // カメラのビュー射影行列
    float4x4 g_lightViewProj;   // ライト視点のビュー射影行列（シャドウマップ用）
    float3   g_lightDir;        // ライトの進行方向（ワールド空間、正規化済み）
    float    g_shadowTexelSize; // 1 / シャドウマップ解像度
    float3   g_cameraPos;       // カメラ位置（ワールド空間）
    float    g_shadowBias;      // 深度比較時のバイアス
};

// b1: オブジェクト単位の定数（ルート定数）
cbuffer ObjectCB : register(b1)
{
    float4x4 g_world;           // ワールド行列
    float4   g_color;           // rgb: 基本色, a: 1ならチェッカー模様
};

struct VSInput
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
};
