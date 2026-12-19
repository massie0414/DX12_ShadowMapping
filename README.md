# DX12 Shadow Mapping

DirectX 12 で実装したシャドウマッピングのサンプルです。
ディレクショナルライトの視点から深度をシャドウマップに書き出し、カメラ視点の描画時にそれを参照して影を付けます。

![screenshot](docs/screenshot.png)

## 特徴

- **2 パス描画**
  1. **シャドウパス**: ライト視点（正射影）から深度のみを 2048×2048 の `D32_FLOAT` シャドウマップに描画
  2. **シーンパス**: カメラ視点から描画し、シャドウマップと比較して影を判定
- **比較サンプラー + 3×3 PCF** (Percentage Closer Filtering) で影の輪郭を柔らかく表示
- **シャドウアクネ対策**: ラスタライザのスロープスケール深度バイアスとシェーダー側の定数バイアスを併用
- シャドウマップは `R32_TYPELESS` で作成し、DSV (`D32_FLOAT`) と SRV (`R32_FLOAT`) の 2 つのビューで使用
- シェーダーはビルド時に FXC (Shader Model 5.1) でバイトコードのヘッダーへコンパイルし、実行ファイルに埋め込み（実行時に `.hlsl` ファイルは不要）
- ライトの回転、オブジェクトのアニメーション、マウスによるカメラ操作、ウィンドウのリサイズに対応
- Debug ビルドでは D3D12 デバッグレイヤーを有効化

## 動作環境

- Windows 10 / 11 (x64)
- DirectX 12 対応 GPU (Feature Level 11_0 以上。見つからない場合は WARP にフォールバック)
- **Visual Studio 2026**
  - ワークロード「C++ によるデスクトップ開発」
  - プラットフォームツールセット **v145**
  - Windows 10/11 SDK (最新版)

## ビルド方法

### Visual Studio から

1. `DX12_ShadowMapping.sln` を Visual Studio 2026 で開く
2. 構成 (`Debug` / `Release`) とプラットフォーム `x64` を選択
3. **F5** でビルドして実行

### コマンドラインから

「Developer PowerShell for VS 2026」などで以下を実行します。

```powershell
msbuild DX12_ShadowMapping.sln /p:Configuration=Release /p:Platform=x64
```

実行ファイルは `bin\x64\<構成>\DX12_ShadowMapping.exe` に出力されます。

## 操作方法

| 操作 | 内容 |
| --- | --- |
| マウス左ドラッグ | カメラの回転 |
| マウスホイール | ズームイン / アウト |
| Space | アニメーションの一時停止 / 再開 |
| Esc | 終了 |

## ファイル構成

```
DX12_ShadowMapping/
├── DX12_ShadowMapping.sln            ソリューションファイル
├── DX12_ShadowMapping.vcxproj        プロジェクトファイル (v145 / x64)
├── DX12_ShadowMapping.vcxproj.filters
├── src/
│   └── main.cpp                      Win32 ウィンドウ / D3D12 初期化 / 描画ループ
├── shaders/
│   ├── Common.hlsli                  定数バッファ・頂点入力の共通定義
│   ├── ShadowVS.hlsl                 シャドウパス用頂点シェーダー (深度のみ)
│   ├── SceneVS.hlsl                  シーンパス用頂点シェーダー
│   └── ScenePS.hlsl                  シーンパス用ピクセルシェーダー (ライティング + PCF)
└── docs/
    └── screenshot.png
```

## 仕組み

### ルートシグネチャ

| スロット | 種類 | レジスタ | 内容 |
| --- | --- | --- | --- |
| 0 | ルート CBV | `b0` | フレーム定数 (カメラ / ライトのビュー射影行列, ライト方向など) |
| 1 | ルート定数 (20 DWORD) | `b1` | オブジェクト定数 (ワールド行列, 色) |
| 2 | ディスクリプタテーブル | `t0` | シャドウマップ SRV |
| - | 静的サンプラー | `s0` | 比較サンプラー (`LESS_EQUAL`, ボーダー白) |

### 1 フレームの流れ

1. シャドウマップ (`DEPTH_WRITE` 状態) をクリアし、シャドウ用 PSO で全オブジェクトを描画
2. バリアでシャドウマップを `PIXEL_SHADER_RESOURCE` に遷移
3. バックバッファに対してシーン用 PSO で全オブジェクトを描画
   - 頂点シェーダーでワールド座標をライトのクリップ空間へ変換
   - ピクセルシェーダーでシャドウマップの UV と深度を求め、`SampleCmpLevelZero` で 3×3 サンプルを比較
4. シャドウマップを `DEPTH_WRITE` に戻し、バックバッファを `PRESENT` に遷移して表示

### ライトの射影

シーン全体 (半径約 22) を覆う正射影をライト方向から作成しています。
`src/main.cpp` の `UpdateFrameConstants()` で範囲やバイアス (`shadowBias`) を調整できます。
