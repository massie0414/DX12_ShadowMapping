// =============================================================================
// DirectX 12 シャドウマッピング サンプル
//
//  1. シャドウパス : ライト視点から深度のみをシャドウマップ (D32) に描画
//  2. シーンパス   : カメラ視点から描画し、シャドウマップと比較して影を付ける
//                    (比較サンプラー + 3x3 PCF)
//
//  操作:
//    マウス左ドラッグ : カメラ回転
//    マウスホイール   : ズーム
//    Space            : ライト / オブジェクトのアニメーション一時停止
//    Esc              : 終了
// =============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <DirectXMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

// ビルド時に FXC でコンパイルされたシェーダーバイトコード (出力ディレクトリに生成)
#include "ShadowVS.h"
#include "SceneVS.h"
#include "ScenePS.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
// -----------------------------------------------------------------------------
// 定数
// -----------------------------------------------------------------------------
constexpr UINT        kFrameCount      = 2;
constexpr UINT        kShadowMapSize   = 2048;
constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kDepthFormat      = DXGI_FORMAT_D32_FLOAT;
constexpr const wchar_t* kWindowTitle   = L"DirectX 12 Shadow Mapping";

// -----------------------------------------------------------------------------
// エラーチェック
// -----------------------------------------------------------------------------
void ThrowIfFailed(HRESULT hr, const char* expr, int line)
{
    if (FAILED(hr))
    {
        char buf[512];
        std::snprintf(buf, sizeof(buf), "%s failed (hr=0x%08X) at line %d",
                      expr, static_cast<unsigned>(hr), line);
        throw std::runtime_error(buf);
    }
}
#define CHECK_HR(x) ThrowIfFailed((x), #x, __LINE__)

// -----------------------------------------------------------------------------
// データ構造
// -----------------------------------------------------------------------------
struct Vertex
{
    XMFLOAT3 position;
    XMFLOAT3 normal;
};

// シェーダーの FrameCB (b0) と同じレイアウト
struct FrameConstants
{
    XMFLOAT4X4 viewProj;
    XMFLOAT4X4 lightViewProj;
    XMFLOAT3   lightDir;
    float      shadowTexelSize;
    XMFLOAT3   cameraPos;
    float      shadowBias;
};
// CBV は 256 バイトアラインが必要
constexpr UINT kFrameCBSize = (sizeof(FrameConstants) + 255) & ~255u;

// シェーダーの ObjectCB (b1) と同じレイアウト (ルート定数として渡す)
struct ObjectConstants
{
    XMFLOAT4X4 world;
    XMFLOAT4   color;
};
constexpr UINT kObjectConstantCount = sizeof(ObjectConstants) / 4;

struct SubMesh
{
    UINT indexCount;
    UINT startIndex;
    INT  baseVertex;
};

struct DrawItem
{
    const SubMesh* mesh;
    XMFLOAT4X4     world;
    XMFLOAT4       color;
};

// ルートパラメータのインデックス
enum RootParam : UINT
{
    RP_FrameCB = 0,   // b0 : ルート CBV
    RP_ObjectCB,      // b1 : ルート定数
    RP_ShadowMap,     // t0 : ディスクリプタテーブル
    RP_Count
};

// -----------------------------------------------------------------------------
// メッシュ生成
// -----------------------------------------------------------------------------
class MeshBuilder
{
public:
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;

    SubMesh AddCube()
    {
        SubMesh sm = Begin();
        // 6 面それぞれ: 法線, 面上の 2 軸
        const XMFLOAT3 faces[6][3] = {
            {{ 1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
            {{-1, 0, 0}, {0, 0,-1}, {0, 1, 0}},
            {{ 0, 1, 0}, {1, 0, 0}, {0, 0, 1}},
            {{ 0,-1, 0}, {1, 0, 0}, {0, 0,-1}},
            {{ 0, 0, 1}, {-1,0, 0}, {0, 1, 0}},
            {{ 0, 0,-1}, {1, 0, 0}, {0, 1, 0}},
        };
        for (const auto& f : faces)
        {
            const XMVECTOR n = XMLoadFloat3(&f[0]);
            const XMVECTOR u = XMLoadFloat3(&f[1]);
            const XMVECTOR v = XMLoadFloat3(&f[2]);
            const uint32_t base = static_cast<uint32_t>(vertices.size()) - sm.baseVertex;
            const float signs[4][2] = {{-1,-1}, {-1, 1}, {1, 1}, {1,-1}};
            for (const auto& s : signs)
            {
                XMVECTOR p = (n + u * s[0] + v * s[1]) * 0.5f;
                Vertex vtx;
                XMStoreFloat3(&vtx.position, p);
                vtx.normal = f[0];
                vertices.push_back(vtx);
            }
            AddQuadIndices(base, n, u, v);
        }
        return End(sm);
    }

    SubMesh AddPlane()
    {
        SubMesh sm = Begin();
        const XMFLOAT3 up(0, 1, 0);
        vertices.push_back({{-0.5f, 0, -0.5f}, up});
        vertices.push_back({{-0.5f, 0,  0.5f}, up});
        vertices.push_back({{ 0.5f, 0,  0.5f}, up});
        vertices.push_back({{ 0.5f, 0, -0.5f}, up});
        for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) indices.push_back(i);
        return End(sm);
    }

    SubMesh AddSphere(UINT slices, UINT stacks)
    {
        SubMesh sm = Begin();
        for (UINT y = 0; y <= stacks; ++y)
        {
            const float phi = XM_PI * y / stacks;
            for (UINT x = 0; x <= slices; ++x)
            {
                const float theta = XM_2PI * x / slices;
                XMFLOAT3 n(std::sin(phi) * std::cos(theta), std::cos(phi), std::sin(phi) * std::sin(theta));
                vertices.push_back({{n.x * 0.5f, n.y * 0.5f, n.z * 0.5f}, n});
            }
        }
        for (UINT y = 0; y < stacks; ++y)
        {
            for (UINT x = 0; x < slices; ++x)
            {
                const uint32_t a = y * (slices + 1) + x;
                const uint32_t b = a + slices + 1;
                // 時計回り (D3D の既定のフロントフェイス)
                indices.insert(indices.end(), {a, a + 1, b, b, a + 1, b + 1});
            }
        }
        return End(sm);
    }

private:
    SubMesh Begin() const
    {
        return {0, static_cast<UINT>(indices.size()), static_cast<INT>(vertices.size())};
    }
    SubMesh End(SubMesh sm) const
    {
        sm.indexCount = static_cast<UINT>(indices.size()) - sm.startIndex;
        return sm;
    }
    // 外側から見て時計回りになるようにインデックスを並べる
    // (左手座標系では cross(u, v) が -n 向きのとき、u が画面右・v が画面上になる)
    void AddQuadIndices(uint32_t base, FXMVECTOR n, FXMVECTOR u, FXMVECTOR v)
    {
        const bool uIsScreenRight = XMVectorGetX(XMVector3Dot(XMVector3Cross(u, v), n)) < 0.0f;
        if (uIsScreenRight)
            indices.insert(indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
        else
            indices.insert(indices.end(), {base, base + 2, base + 1, base, base + 3, base + 2});
    }
};

// -----------------------------------------------------------------------------
// リソースバリアのヘルパー
// -----------------------------------------------------------------------------
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = res;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter  = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}

D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES p = {};
    p.Type = type;
    return p;
}

D3D12_RESOURCE_DESC BufferDesc(UINT64 size)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width            = size;
    d.Height           = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels        = 1;
    d.SampleDesc.Count = 1;
    d.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

D3D12_RESOURCE_DESC Tex2DDesc(DXGI_FORMAT format, UINT width, UINT height, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width            = width;
    d.Height           = height;
    d.DepthOrArraySize = 1;
    d.MipLevels        = 1;
    d.Format           = format;
    d.SampleDesc.Count = 1;
    d.Flags            = flags;
    return d;
}

// =============================================================================
// アプリケーション本体
// =============================================================================
class ShadowMappingApp
{
public:
    void Initialize(HWND hwnd, UINT width, UINT height);
    void Update(float dt);
    void Render();
    void Resize(UINT width, UINT height);
    void Shutdown();

    void OnMouseDown(int x, int y) { m_dragging = true; m_lastMouse = {x, y}; }
    void OnMouseUp() { m_dragging = false; }
    void OnMouseMove(int x, int y);
    void OnMouseWheel(int delta);
    void TogglePause() { m_paused = !m_paused; }

private:
    void CreateDevice();
    void CreateSwapChain(HWND hwnd);
    void CreateDescriptorHeaps();
    void CreateRenderTargets();
    void CreateDepthBuffer();
    void CreateShadowMap();
    void CreateRootSignature();
    void CreatePipelineStates();
    void CreateGeometry();
    void CreateFrameResources();

    void BuildScene();
    void UpdateFrameConstants();
    void DrawItems(ID3D12GraphicsCommandList* cl);
    void WaitForGpu();
    void MoveToNextFrame();

    // デバイスとスワップチェーン
    ComPtr<IDXGIFactory4>             m_factory;
    ComPtr<ID3D12Device>              m_device;
    ComPtr<ID3D12CommandQueue>        m_queue;
    ComPtr<IDXGISwapChain3>           m_swapChain;
    ComPtr<ID3D12CommandAllocator>    m_allocators[kFrameCount];
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;
    ComPtr<ID3D12Resource>            m_backBuffers[kFrameCount];
    ComPtr<ID3D12Resource>            m_depthBuffer;
    bool                              m_tearingSupported = false;

    // ディスクリプタヒープ
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;   // バックバッファ x2
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;   // [0]=メイン深度, [1]=シャドウマップ
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;   // [0]=シャドウマップ SRV (シェーダー可視)
    UINT                         m_rtvStride = 0;
    UINT                         m_dsvStride = 0;

    // シャドウマップ
    ComPtr<ID3D12Resource> m_shadowMap;
    D3D12_VIEWPORT         m_shadowViewport = {};
    D3D12_RECT             m_shadowScissor  = {};

    // パイプライン
    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_shadowPSO;
    ComPtr<ID3D12PipelineState> m_scenePSO;

    // ジオメトリ
    ComPtr<ID3D12Resource>   m_vertexBuffer;
    ComPtr<ID3D12Resource>   m_indexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vbView = {};
    D3D12_INDEX_BUFFER_VIEW  m_ibView = {};
    SubMesh                  m_cube = {}, m_plane = {}, m_sphere = {};
    std::vector<DrawItem>    m_drawItems;

    // フレーム定数 (アップロードヒープに常時マップ)
    ComPtr<ID3D12Resource> m_frameCB;
    uint8_t*               m_frameCBMapped = nullptr;

    // 同期
    ComPtr<ID3D12Fence> m_fence;
    HANDLE              m_fenceEvent = nullptr;
    UINT64              m_fenceValues[kFrameCount] = {};
    UINT                m_frameIndex = 0;

    // ビューポート
    UINT           m_width = 0, m_height = 0;
    D3D12_VIEWPORT m_viewport = {};
    D3D12_RECT     m_scissor  = {};

    // カメラ / アニメーション
    float m_camYaw = -0.6f, m_camPitch = 0.45f, m_camDistance = 22.0f;
    bool  m_dragging = false;
    POINT m_lastMouse = {};
    float m_time = 0.0f;
    bool  m_paused = false;
};

// -----------------------------------------------------------------------------
// 初期化
// -----------------------------------------------------------------------------
void ShadowMappingApp::Initialize(HWND hwnd, UINT width, UINT height)
{
    m_width  = width;
    m_height = height;

    CreateDevice();
    CreateSwapChain(hwnd);
    CreateDescriptorHeaps();
    CreateRenderTargets();
    CreateDepthBuffer();
    CreateShadowMap();
    CreateRootSignature();
    CreatePipelineStates();
    CreateFrameResources();
    CreateGeometry();
    BuildScene();
}

void ShadowMappingApp::CreateDevice()
{
    UINT factoryFlags = 0;
#if defined(_DEBUG)
    // デバッグレイヤーを有効化 (Graphics Tools がインストールされている場合)
    {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
        {
            debug->EnableDebugLayer();
            factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
        }
    }
#endif
    CHECK_HR(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_factory)));

    // ハードウェアアダプタを優先度順に探す
    ComPtr<IDXGIFactory6> factory6;
    if (SUCCEEDED(m_factory.As(&factory6)))
    {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0;
             factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                  IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND;
             ++i)
        {
            DXGI_ADAPTER_DESC1 desc;
            adapter->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device))))
                break;
        }
    }
    if (!m_device)
    {
        // 見つからなければ WARP (ソフトウェアラスタライザ) にフォールバック
        ComPtr<IDXGIAdapter> warp;
        CHECK_HR(m_factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)));
        CHECK_HR(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)));
    }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(m_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&m_queue)));

    for (UINT i = 0; i < kFrameCount; ++i)
        CHECK_HR(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocators[i])));
    CHECK_HR(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocators[0].Get(), nullptr,
                                         IID_PPV_ARGS(&m_cmdList)));
    CHECK_HR(m_cmdList->Close());

    CHECK_HR(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)));
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent) CHECK_HR(HRESULT_FROM_WIN32(GetLastError()));
}

void ShadowMappingApp::CreateSwapChain(HWND hwnd)
{
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(m_factory.As(&factory5)))
    {
        BOOL allow = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
            m_tearingSupported = allow == TRUE;
    }

    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width            = m_width;
    sd.Height           = m_height;
    sd.Format           = kBackBufferFormat;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount      = kFrameCount;
    sd.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags            = m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    ComPtr<IDXGISwapChain1> sc1;
    CHECK_HR(m_factory->CreateSwapChainForHwnd(m_queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1));
    CHECK_HR(m_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER));
    CHECK_HR(sc1.As(&m_swapChain));
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
}

void ShadowMappingApp::CreateDescriptorHeaps()
{
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = kFrameCount;
    CHECK_HR(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_rtvHeap)));

    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    hd.NumDescriptors = 2;
    CHECK_HR(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_dsvHeap)));

    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK_HR(m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_srvHeap)));

    m_rtvStride = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    m_dsvStride = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
}

void ShadowMappingApp::CreateRenderTargets()
{
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kFrameCount; ++i)
    {
        CHECK_HR(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i])));
        m_device->CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, rtv);
        rtv.ptr += m_rtvStride;
    }

    m_viewport = {0.0f, 0.0f, static_cast<float>(m_width), static_cast<float>(m_height), 0.0f, 1.0f};
    m_scissor  = {0, 0, static_cast<LONG>(m_width), static_cast<LONG>(m_height)};
}

void ShadowMappingApp::CreateDepthBuffer()
{
    const D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC   rd = Tex2DDesc(kDepthFormat, m_width, m_height,
                                               D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    D3D12_CLEAR_VALUE clear = {};
    clear.Format             = kDepthFormat;
    clear.DepthStencil.Depth = 1.0f;

    CHECK_HR(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                               &clear, IID_PPV_ARGS(&m_depthBuffer)));
    m_device->CreateDepthStencilView(m_depthBuffer.Get(), nullptr, m_dsvHeap->GetCPUDescriptorHandleForHeapStart());
}

void ShadowMappingApp::CreateShadowMap()
{
    // 深度として書き込み、SRV として読むため TYPELESS で作成する
    const D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC   rd = Tex2DDesc(DXGI_FORMAT_R32_TYPELESS, kShadowMapSize, kShadowMapSize,
                                               D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    D3D12_CLEAR_VALUE clear = {};
    clear.Format             = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 1.0f;

    CHECK_HR(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                               &clear, IID_PPV_ARGS(&m_shadowMap)));
    m_shadowMap->SetName(L"ShadowMap");

    // DSV (書き込み用)
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
    dsv.Format        = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    dsvHandle.ptr += m_dsvStride;
    m_device->CreateDepthStencilView(m_shadowMap.Get(), &dsv, dsvHandle);

    // SRV (読み取り用)
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format                  = DXGI_FORMAT_R32_FLOAT;
    srv.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels     = 1;
    m_device->CreateShaderResourceView(m_shadowMap.Get(), &srv, m_srvHeap->GetCPUDescriptorHandleForHeapStart());

    m_shadowViewport = {0.0f, 0.0f, static_cast<float>(kShadowMapSize), static_cast<float>(kShadowMapSize), 0.0f, 1.0f};
    m_shadowScissor  = {0, 0, static_cast<LONG>(kShadowMapSize), static_cast<LONG>(kShadowMapSize)};
}

void ShadowMappingApp::CreateRootSignature()
{
    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors                    = 1;
    srvRange.BaseShaderRegister                = 0;
    srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[RP_Count] = {};
    params[RP_FrameCB].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[RP_FrameCB].Descriptor.ShaderRegister = 0;
    params[RP_FrameCB].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    params[RP_ObjectCB].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[RP_ObjectCB].Constants.ShaderRegister = 1;
    params[RP_ObjectCB].Constants.Num32BitValues = kObjectConstantCount;
    params[RP_ObjectCB].ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;

    params[RP_ShadowMap].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[RP_ShadowMap].DescriptorTable.NumDescriptorRanges = 1;
    params[RP_ShadowMap].DescriptorTable.pDescriptorRanges   = &srvRange;
    params[RP_ShadowMap].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;

    // シャドウマップ用の比較サンプラー: (参照深度 <= シャドウマップ深度) なら 1 (光が当たる)
    // 範囲外は白 (=1.0) のボーダーで「影なし」にする
    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter           = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    sampler.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    sampler.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    sampler.ComparisonFunc   = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    sampler.BorderColor      = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
    sampler.MaxLOD           = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister   = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters     = RP_Count;
    rsd.pParameters       = params;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers   = &sampler;
    rsd.Flags             = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> blob, error;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
    if (FAILED(hr) && error)
        OutputDebugStringA(static_cast<const char*>(error->GetBufferPointer()));
    CHECK_HR(hr);
    CHECK_HR(m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                           IID_PPV_ARGS(&m_rootSignature)));
}

void ShadowMappingApp::CreatePipelineStates()
{
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, position), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, normal),   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    D3D12_RASTERIZER_DESC rast = {};
    rast.FillMode              = D3D12_FILL_MODE_SOLID;
    rast.CullMode              = D3D12_CULL_MODE_BACK;
    rast.FrontCounterClockwise = FALSE;
    rast.DepthBias             = D3D12_DEFAULT_DEPTH_BIAS;
    rast.DepthBiasClamp        = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    rast.SlopeScaledDepthBias  = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    rast.DepthClipEnable       = TRUE;

    D3D12_BLEND_DESC blend = {};
    blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    blend.RenderTarget[0].SrcBlend       = D3D12_BLEND_ONE;
    blend.RenderTarget[0].DestBlend      = D3D12_BLEND_ZERO;
    blend.RenderTarget[0].BlendOp        = D3D12_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha  = D3D12_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.RenderTarget[0].BlendOpAlpha   = D3D12_BLEND_OP_ADD;
    blend.RenderTarget[0].LogicOp        = D3D12_LOGIC_OP_NOOP;

    D3D12_DEPTH_STENCIL_DESC ds = {};
    ds.DepthEnable    = TRUE;
    ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc      = D3D12_COMPARISON_FUNC_LESS;

    // --- シーン描画用 PSO ---
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature        = m_rootSignature.Get();
    pd.VS                    = {g_SceneVS, sizeof(g_SceneVS)};
    pd.PS                    = {g_ScenePS, sizeof(g_ScenePS)};
    pd.BlendState            = blend;
    pd.SampleMask            = UINT_MAX;
    pd.RasterizerState       = rast;
    pd.DepthStencilState     = ds;
    pd.InputLayout           = {layout, _countof(layout)};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets      = 1;
    pd.RTVFormats[0]         = kBackBufferFormat;
    pd.DSVFormat             = kDepthFormat;
    pd.SampleDesc.Count      = 1;
    CHECK_HR(m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_scenePSO)));

    // --- シャドウマップ描画用 PSO (深度のみ, ピクセルシェーダーなし) ---
    // シャドウアクネ対策としてスロープスケールの深度バイアスを掛ける
    pd.VS                              = {g_ShadowVS, sizeof(g_ShadowVS)};
    pd.PS                              = {};
    pd.NumRenderTargets                = 0;
    pd.RTVFormats[0]                   = DXGI_FORMAT_UNKNOWN;
    pd.DSVFormat                       = DXGI_FORMAT_D32_FLOAT;
    pd.RasterizerState.DepthBias            = 0;
    pd.RasterizerState.SlopeScaledDepthBias = 1.5f;
    pd.RasterizerState.DepthBiasClamp       = 0.01f;
    CHECK_HR(m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_shadowPSO)));
}

void ShadowMappingApp::CreateFrameResources()
{
    const D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    const D3D12_RESOURCE_DESC   rd = BufferDesc(static_cast<UINT64>(kFrameCBSize) * kFrameCount);
    CHECK_HR(m_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&m_frameCB)));
    D3D12_RANGE readRange = {0, 0};
    CHECK_HR(m_frameCB->Map(0, &readRange, reinterpret_cast<void**>(&m_frameCBMapped)));
}

void ShadowMappingApp::CreateGeometry()
{
    MeshBuilder mb;
    m_cube   = mb.AddCube();
    m_plane  = mb.AddPlane();
    m_sphere = mb.AddSphere(48, 24);

    const UINT vbSize = static_cast<UINT>(mb.vertices.size() * sizeof(Vertex));
    const UINT ibSize = static_cast<UINT>(mb.indices.size() * sizeof(uint32_t));

    // デフォルトヒープに置き、アップロードヒープ経由でコピーする
    const D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_HEAP_PROPERTIES uploadHeap  = HeapProps(D3D12_HEAP_TYPE_UPLOAD);

    D3D12_RESOURCE_DESC rd = BufferDesc(vbSize);
    CHECK_HR(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                                               nullptr, IID_PPV_ARGS(&m_vertexBuffer)));
    rd = BufferDesc(ibSize);
    CHECK_HR(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                                               nullptr, IID_PPV_ARGS(&m_indexBuffer)));

    ComPtr<ID3D12Resource> staging;
    rd = BufferDesc(static_cast<UINT64>(vbSize) + ibSize);
    CHECK_HR(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &rd,
                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging)));
    uint8_t* mapped = nullptr;
    D3D12_RANGE readRange = {0, 0};
    CHECK_HR(staging->Map(0, &readRange, reinterpret_cast<void**>(&mapped)));
    std::memcpy(mapped, mb.vertices.data(), vbSize);
    std::memcpy(mapped + vbSize, mb.indices.data(), ibSize);
    staging->Unmap(0, nullptr);

    CHECK_HR(m_allocators[m_frameIndex]->Reset());
    CHECK_HR(m_cmdList->Reset(m_allocators[m_frameIndex].Get(), nullptr));
    m_cmdList->CopyBufferRegion(m_vertexBuffer.Get(), 0, staging.Get(), 0, vbSize);
    m_cmdList->CopyBufferRegion(m_indexBuffer.Get(), 0, staging.Get(), vbSize, ibSize);
    D3D12_RESOURCE_BARRIER barriers[] = {
        Transition(m_vertexBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER),
        Transition(m_indexBuffer.Get(),  D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER),
    };
    m_cmdList->ResourceBarrier(_countof(barriers), barriers);
    CHECK_HR(m_cmdList->Close());
    ID3D12CommandList* lists[] = {m_cmdList.Get()};
    m_queue->ExecuteCommandLists(1, lists);
    WaitForGpu(); // staging が解放される前にコピー完了を待つ

    m_vbView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
    m_vbView.SizeInBytes    = vbSize;
    m_vbView.StrideInBytes  = sizeof(Vertex);
    m_ibView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
    m_ibView.SizeInBytes    = ibSize;
    m_ibView.Format         = DXGI_FORMAT_R32_UINT;
}

// -----------------------------------------------------------------------------
// シーン / 更新
// -----------------------------------------------------------------------------
void ShadowMappingApp::BuildScene()
{
    m_drawItems.clear();
    auto add = [&](const SubMesh& mesh, const XMFLOAT4& color) {
        DrawItem item = {&mesh, {}, color};
        XMStoreFloat4x4(&item.world, XMMatrixIdentity());
        m_drawItems.push_back(item);
    };
    add(m_plane,  {0.85f, 0.85f, 0.85f, 1.0f}); // 0: 床 (チェッカー)
    add(m_cube,   {0.90f, 0.30f, 0.25f, 0.0f}); // 1: 回転するキューブ
    add(m_sphere, {0.25f, 0.55f, 0.90f, 0.0f}); // 2: 上下する球
    add(m_cube,   {0.30f, 0.80f, 0.40f, 0.0f}); // 3: 柱
    add(m_cube,   {0.95f, 0.80f, 0.30f, 0.0f}); // 4: 柱
    add(m_sphere, {0.80f, 0.40f, 0.85f, 0.0f}); // 5: 球
    add(m_cube,   {0.60f, 0.60f, 0.65f, 0.0f}); // 6: 浮いた板
}

void ShadowMappingApp::Update(float dt)
{
    if (!m_paused) m_time += dt;
    const float t = m_time;

    auto setWorld = [&](size_t i, FXMMATRIX m) { XMStoreFloat4x4(&m_drawItems[i].world, m); };
    setWorld(0, XMMatrixScaling(30.0f, 1.0f, 30.0f));
    setWorld(1, XMMatrixScaling(2.5f, 2.5f, 2.5f) * XMMatrixRotationRollPitchYaw(t * 0.7f, t, 0.0f) *
                    XMMatrixTranslation(0.0f, 3.0f, 0.0f));
    setWorld(2, XMMatrixScaling(2.0f, 2.0f, 2.0f) *
                    XMMatrixTranslation(4.5f, 1.0f + std::abs(std::sin(t * 2.0f)) * 3.0f, 2.0f));
    setWorld(3, XMMatrixScaling(1.0f, 5.0f, 1.0f) * XMMatrixTranslation(-5.0f, 2.5f, -3.0f));
    setWorld(4, XMMatrixScaling(1.5f, 3.0f, 1.5f) * XMMatrixRotationY(0.6f) * XMMatrixTranslation(3.0f, 1.5f, -5.0f));
    setWorld(5, XMMatrixScaling(3.0f, 3.0f, 3.0f) * XMMatrixTranslation(-4.0f, 1.5f, 4.5f));
    setWorld(6, XMMatrixScaling(4.0f, 0.3f, 2.0f) * XMMatrixRotationY(t * 0.5f) * XMMatrixTranslation(0.0f, 7.0f, 0.0f));

    UpdateFrameConstants();
}

void ShadowMappingApp::UpdateFrameConstants()
{
    FrameConstants fc = {};

    // カメラ (原点を中心に周回)
    const XMVECTOR target = XMVectorSet(0.0f, 1.5f, 0.0f, 1.0f);
    const XMVECTOR eye = target + XMVectorSet(std::cos(m_camPitch) * std::sin(m_camYaw),
                                              std::sin(m_camPitch),
                                              -std::cos(m_camPitch) * std::cos(m_camYaw), 0.0f) * m_camDistance;
    const float aspect = static_cast<float>(m_width) / static_cast<float>(std::max(m_height, 1u));
    const XMMATRIX view = XMMatrixLookAtLH(eye, target, XMVectorSet(0, 1, 0, 0));
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(XMConvertToRadians(55.0f), aspect, 0.1f, 200.0f);
    XMStoreFloat4x4(&fc.viewProj, XMMatrixTranspose(view * proj));
    XMStoreFloat3(&fc.cameraPos, eye);

    // ディレクショナルライト (シーンの周りを回る)
    const float lightAngle = m_time * 0.3f;
    const XMVECTOR lightDir = XMVector3Normalize(XMVectorSet(std::cos(lightAngle), -1.6f, std::sin(lightAngle), 0.0f));
    XMStoreFloat3(&fc.lightDir, lightDir);

    // ライト視点の正射影: シーン全体 (半径 ~22) を覆うように設定
    const float    sceneRadius = 22.0f;
    const XMVECTOR sceneCenter = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);
    const XMVECTOR lightPos    = sceneCenter - lightDir * (sceneRadius * 2.0f);
    const XMMATRIX lightView   = XMMatrixLookAtLH(lightPos, sceneCenter, XMVectorSet(0, 1, 0, 0));
    const XMMATRIX lightProj   = XMMatrixOrthographicLH(sceneRadius * 2.0f, sceneRadius * 2.0f,
                                                        sceneRadius, sceneRadius * 3.0f);
    XMStoreFloat4x4(&fc.lightViewProj, XMMatrixTranspose(lightView * lightProj));

    fc.shadowTexelSize = 1.0f / static_cast<float>(kShadowMapSize);
    fc.shadowBias      = 0.0005f;

    std::memcpy(m_frameCBMapped + static_cast<size_t>(kFrameCBSize) * m_frameIndex, &fc, sizeof(fc));
}

// -----------------------------------------------------------------------------
// 描画
// -----------------------------------------------------------------------------
void ShadowMappingApp::DrawItems(ID3D12GraphicsCommandList* cl)
{
    for (const DrawItem& item : m_drawItems)
    {
        ObjectConstants oc;
        XMStoreFloat4x4(&oc.world, XMMatrixTranspose(XMLoadFloat4x4(&item.world)));
        oc.color = item.color;
        cl->SetGraphicsRoot32BitConstants(RP_ObjectCB, kObjectConstantCount, &oc, 0);
        cl->DrawIndexedInstanced(item.mesh->indexCount, 1, item.mesh->startIndex, item.mesh->baseVertex, 0);
    }
}

void ShadowMappingApp::Render()
{
    ID3D12CommandAllocator* alloc = m_allocators[m_frameIndex].Get();
    CHECK_HR(alloc->Reset());
    CHECK_HR(m_cmdList->Reset(alloc, m_shadowPSO.Get()));
    ID3D12GraphicsCommandList* cl = m_cmdList.Get();

    cl->SetGraphicsRootSignature(m_rootSignature.Get());
    ID3D12DescriptorHeap* heaps[] = {m_srvHeap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootConstantBufferView(
        RP_FrameCB, m_frameCB->GetGPUVirtualAddress() + static_cast<UINT64>(kFrameCBSize) * m_frameIndex);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->IASetVertexBuffers(0, 1, &m_vbView);
    cl->IASetIndexBuffer(&m_ibView);

    // ===== パス 1: シャドウマップ生成 (ライト視点の深度) =====
    D3D12_CPU_DESCRIPTOR_HANDLE shadowDsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    shadowDsv.ptr += m_dsvStride;
    cl->RSSetViewports(1, &m_shadowViewport);
    cl->RSSetScissorRects(1, &m_shadowScissor);
    cl->OMSetRenderTargets(0, nullptr, FALSE, &shadowDsv);
    cl->ClearDepthStencilView(shadowDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    DrawItems(cl);

    // シャドウマップを深度書き込み -> シェーダーリソースへ
    D3D12_RESOURCE_BARRIER toSrv[] = {
        Transition(m_shadowMap.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        Transition(m_backBuffers[m_frameIndex].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET),
    };
    cl->ResourceBarrier(_countof(toSrv), toSrv);

    // ===== パス 2: シーン描画 (カメラ視点 + シャドウマップ参照) =====
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(m_rtvStride) * m_frameIndex;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();

    cl->SetPipelineState(m_scenePSO.Get());
    cl->SetGraphicsRootDescriptorTable(RP_ShadowMap, m_srvHeap->GetGPUDescriptorHandleForHeapStart());
    cl->RSSetViewports(1, &m_viewport);
    cl->RSSetScissorRects(1, &m_scissor);
    cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    const float clearColor[] = {0.45f, 0.62f, 0.85f, 1.0f};
    cl->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
    cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    DrawItems(cl);

    D3D12_RESOURCE_BARRIER toPresent[] = {
        Transition(m_shadowMap.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE),
        Transition(m_backBuffers[m_frameIndex].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT),
    };
    cl->ResourceBarrier(_countof(toPresent), toPresent);
    CHECK_HR(cl->Close());

    ID3D12CommandList* lists[] = {cl};
    m_queue->ExecuteCommandLists(1, lists);
    CHECK_HR(m_swapChain->Present(1, 0));

    MoveToNextFrame();
}

// -----------------------------------------------------------------------------
// 同期 / リサイズ / 終了
// -----------------------------------------------------------------------------
void ShadowMappingApp::WaitForGpu()
{
    const UINT64 value = ++m_fenceValues[m_frameIndex];
    CHECK_HR(m_queue->Signal(m_fence.Get(), value));
    CHECK_HR(m_fence->SetEventOnCompletion(value, m_fenceEvent));
    WaitForSingleObject(m_fenceEvent, INFINITE);
}

void ShadowMappingApp::MoveToNextFrame()
{
    const UINT64 currentValue = m_fenceValues[m_frameIndex];
    CHECK_HR(m_queue->Signal(m_fence.Get(), currentValue));

    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
    // 次に使うフレームのリソースが GPU で使用中なら待つ
    if (m_fence->GetCompletedValue() < m_fenceValues[m_frameIndex])
    {
        CHECK_HR(m_fence->SetEventOnCompletion(m_fenceValues[m_frameIndex], m_fenceEvent));
        WaitForSingleObject(m_fenceEvent, INFINITE);
    }
    m_fenceValues[m_frameIndex] = currentValue + 1;
}

void ShadowMappingApp::Resize(UINT width, UINT height)
{
    if (!m_device || width == 0 || height == 0) return;
    if (width == m_width && height == m_height) return;

    WaitForGpu();
    for (UINT i = 0; i < kFrameCount; ++i)
    {
        m_backBuffers[i].Reset();
        m_fenceValues[i] = m_fenceValues[m_frameIndex];
    }
    m_depthBuffer.Reset();

    m_width  = width;
    m_height = height;
    CHECK_HR(m_swapChain->ResizeBuffers(kFrameCount, width, height, kBackBufferFormat,
                                        m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
    CreateRenderTargets();
    CreateDepthBuffer();
}

void ShadowMappingApp::Shutdown()
{
    if (m_queue && m_fence) WaitForGpu();
    if (m_fenceEvent)
    {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
}

// -----------------------------------------------------------------------------
// 入力
// -----------------------------------------------------------------------------
void ShadowMappingApp::OnMouseMove(int x, int y)
{
    if (!m_dragging) return;
    m_camYaw   -= (x - m_lastMouse.x) * 0.008f;
    m_camPitch += (y - m_lastMouse.y) * 0.008f;
    m_camPitch  = std::clamp(m_camPitch, 0.05f, 1.5f);
    m_lastMouse = {x, y};
}

void ShadowMappingApp::OnMouseWheel(int delta)
{
    m_camDistance = std::clamp(m_camDistance - delta * 0.01f, 5.0f, 60.0f);
}

// =============================================================================
// Win32
// =============================================================================
ShadowMappingApp* g_app = nullptr;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_SIZE:
        if (g_app && wp != SIZE_MINIMIZED)
            g_app->Resize(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_LBUTTONDOWN:
        if (g_app) g_app->OnMouseDown(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        SetCapture(hwnd);
        return 0;
    case WM_LBUTTONUP:
        if (g_app) g_app->OnMouseUp();
        ReleaseCapture();
        return 0;
    case WM_MOUSEMOVE:
        if (g_app) g_app->OnMouseMove(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_MOUSEWHEEL:
        if (g_app) g_app->OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) DestroyWindow(hwnd);
        else if (wp == VK_SPACE && g_app) g_app->TogglePause();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}
} // namespace

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DX12ShadowMappingWindow";
    RegisterClassExW(&wc);

    const UINT width = 1280, height = 720;
    RECT rc = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, kWindowTitle, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, hInstance, nullptr);
    if (!hwnd) return 1;

    ShadowMappingApp app;
    int exitCode = 0;
    try
    {
        app.Initialize(hwnd, width, height);
        g_app = &app;
        ShowWindow(hwnd, nCmdShow);

        LARGE_INTEGER freq, prev, now;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&prev);

        MSG msg = {};
        while (msg.message != WM_QUIT)
        {
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                continue;
            }
            QueryPerformanceCounter(&now);
            const float dt = static_cast<float>(now.QuadPart - prev.QuadPart) / static_cast<float>(freq.QuadPart);
            prev = now;

            app.Update(dt);
            app.Render();
        }
        exitCode = static_cast<int>(msg.wParam);
    }
    catch (const std::exception& e)
    {
        g_app = nullptr;
        MessageBoxA(nullptr, e.what(), "DX12 Shadow Mapping - Error", MB_OK | MB_ICONERROR);
        exitCode = 1;
    }

    g_app = nullptr;
    try { app.Shutdown(); } catch (...) {}
    return exitCode;
}
