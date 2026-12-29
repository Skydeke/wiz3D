/* wiz3D - IDXGISwapChain proxy implementation for DX10 */

#include "StdAfx.h"
#include "SwapChain10Proxy.h"
#include "Device10Proxy.h"
#include "Texture2D10Proxy.h"
#include "proxy_factory.h"
#include "AdapterFunctions.h"  // DDILog
#include "..\Shared\OutputModeNames.h"   // OUTMODE_* constants shared across wrappers
#include "..\S3DAPI\Zondision.h"         // ZondisionTick / ZondisionShutdown (OUTMODE_ZONDISION)
#include <d3dcompiler.h>
#include <cstdlib>                       // getenv (shutter refresh kill-switch)

#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace wiz3d
{

SwapChain10Proxy::SwapChain10Proxy(IDXGISwapChain* real, Device10Proxy* parent)
    : SwapChain10Proxy(real, nullptr, parent)
{
}

SwapChain10Proxy::SwapChain10Proxy(IDXGISwapChain* real, IDXGISwapChain1* real1, Device10Proxy* parent)
    : m_real(real)
    , m_real1(real1)
    , m_parent(parent)
    , m_refs(1)
    , m_leftBB(nullptr)
    , m_rightBB(nullptr)
    , m_wrappedBB(nullptr)
    , m_leftSRV(nullptr)
    , m_rightSRV(nullptr)
    , m_realBBRTV(nullptr)
    , m_bbWidth(0)
    , m_bbHeight(0)
    , m_bbFormat(DXGI_FORMAT_UNKNOWN)
    , m_compositeVS(nullptr)
    , m_compositePS(nullptr)
    , m_compositeSampler(nullptr)
    , m_compositeRaster(nullptr)
    , m_compositeBlend(nullptr)
    , m_compositeDepthStencil(nullptr)
{
    if (m_parent) m_parent->AddRef();
    DDILog("SwapChain10Proxy ctor: real=%p real1=%p parent=%p\n", real, real1, parent);
}

SwapChain10Proxy::~SwapChain10Proxy()
{
    ReleaseNvidia3DShutter();
    ::wiz3d::ZondisionShutdown();   // idempotent; also safe if the DX11 SwapChain already tore the session down
    ReleaseStereoBackBuffer();
    ReleaseComposite();
    if (m_real1)  { m_real1->Release();  m_real1  = nullptr; }
    if (m_real)   { m_real->Release();   m_real   = nullptr; }
    if (m_parent) { m_parent->Release(); m_parent = nullptr; }
}

ULONG STDMETHODCALLTYPE SwapChain10Proxy::Release()
{
    LONG r = InterlockedDecrement(&m_refs);
    if (r == 0) delete this;
    return (ULONG)r;
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::QueryInterface(REFIID riid, void** ppvObj)
{
    if (!ppvObj) return E_POINTER;
    if (riid == IID_IUnknown          ||
        riid == IID_IDXGIObject       ||
        riid == IID_IDXGIDeviceSubObject ||
        riid == IID_IDXGISwapChain)
    {
        *ppvObj = static_cast<IDXGISwapChain*>(this);
        AddRef();
        return S_OK;
    }
    if (riid == IID_IDXGISwapChain1 && m_real1)
    {
        *ppvObj = static_cast<IDXGISwapChain1*>(this);
        AddRef();
        return S_OK;
    }
    if (riid == IID_wiz3D_SwapChain10Proxy)
    {
        *ppvObj = static_cast<IUnknown*>(static_cast<IDXGISwapChain*>(this));
        AddRef();
        return S_OK;
    }
    return m_real->QueryInterface(riid, ppvObj);
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::GetDevice(REFIID riid, void** ppDevice)
{
    if (!ppDevice) return E_POINTER;
    if (riid == __uuidof(ID3D10Device) && m_parent)
        return m_parent->QueryInterface(riid, ppDevice);
    return m_real->GetDevice(riid, ppDevice);
}

// Identical HLSL to the DX11 composite — vs_4_0 / ps_4_0 targets work for
// both D3D10 and D3D11.
static const char* k_compositeShaderSrc10 = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    o.uv  = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

Texture2D    leftTex  : register(t0);
Texture2D    rightTex : register(t1);
SamplerState samp     : register(s0);

float4 PSMain(VSOut input) : SV_Target {
    float2 uv = input.uv;
    float  side = step(0.5, uv.x);
    float2 leftSample  = float2(uv.x * 2.0,         uv.y);
    float2 rightSample = float2((uv.x - 0.5) * 2.0, uv.y);
    float4 colL = leftTex.Sample (samp, leftSample);
    float4 colR = rightTex.Sample(samp, rightSample);
    return lerp(colL, colR, side);
}

// Nvidia3DOutput native shutter mode: blit ONE eye full-frame. The caller
// binds the chosen eye's SRV at t0 (t1 is unused); the eyes alternate each
// Present, which is what the glasses see as frame-sequential.
float4 PSMain_Eye(VSOut input) : SV_Target {
    return leftTex.Sample(samp, input.uv);
}
)";

// Pick the closest 120 Hz mode for the swap chain's output and apply it.
// Mirror of SwapChain11Proxy::ApplyShutterRefreshRate; windowed/borderless
// chains follow the compositor's refresh and can't be changed here.
void SwapChain10Proxy::ApplyShutterRefreshRate(DXGI_SWAP_CHAIN_DESC& desc)
{
    // Diagnostic kill-switch (WIZ3D_NO_SHUTTER_REFRESH=1).
    static const int s_disable = getenv("WIZ3D_NO_SHUTTER_REFRESH") ? 1 : 0;
    if (s_disable) return;
    if (!m_real || !m_parent) return;
    if (desc.Windowed)
    {
        DDILog("SwapChain10Proxy::ApplyShutterRefreshRate: windowed chain -- leaving refresh to the compositor (set the desktop to 120 Hz if the shutter tears)\n");
        return;
    }

    ID3D10Device* dev = m_parent->GetReal();
    if (!dev) return;
    IDXGIDevice* dxgiDev = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) || !dxgiDev)
        return;

    IDXGIAdapter* adapter = nullptr;
    IDXGIOutput*  output  = nullptr;
    if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter)
        adapter->EnumOutputs(0, &output);
    if (adapter) adapter->Release();
    dxgiDev->Release();
    if (!output) return;

    DXGI_MODE_DESC want = desc.BufferDesc;
    want.RefreshRate.Numerator   = 120;
    want.RefreshRate.Denominator = 1;
    want.ScanlineOrdering        = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;

    DXGI_MODE_DESC closest = {};
    HRESULT hr = output->FindClosestMatchingMode(&want, &closest, nullptr);
    output->Release();
    if (FAILED(hr)) return;

    const bool sameRate =
        closest.RefreshRate.Numerator   == desc.BufferDesc.RefreshRate.Numerator &&
        closest.RefreshRate.Denominator == desc.BufferDesc.RefreshRate.Denominator;
    if (sameRate)
    {
        DDILog("SwapChain10Proxy::ApplyShutterRefreshRate: already %u/%u Hz (wanted ~120)\n",
               desc.BufferDesc.RefreshRate.Numerator, desc.BufferDesc.RefreshRate.Denominator);
        return;
    }

    DDILog("SwapChain10Proxy::ApplyShutterRefreshRate: ResizeTarget %ux%u %u/%u Hz -> %ux%u %u/%u Hz\n",
           desc.BufferDesc.Width, desc.BufferDesc.Height,
           desc.BufferDesc.RefreshRate.Numerator, desc.BufferDesc.RefreshRate.Denominator,
           closest.Width, closest.Height,
           closest.RefreshRate.Numerator, closest.RefreshRate.Denominator);
    if (SUCCEEDED(m_real->ResizeTarget(&closest)))
    {
        // A fullscreen mode change only takes effect after a ResizeBuffers.
        HRESULT rb = m_real->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, desc.Flags);
        if (SUCCEEDED(rb))
            m_real->GetDesc(&desc);   // refresh the desc for the new mode
        else
            DDILog("SwapChain10Proxy::ApplyShutterRefreshRate: ResizeBuffers hr=0x%08lX\n", rb);
    }
}

HRESULT SwapChain10Proxy::RefreshRealBBRTV()
{
    if (!m_real || !m_parent) return E_FAIL;
    // Only a flip-model chain rotates its back buffers on Present; a bitblt
    // chain's buffer 0 is stable, so skip the per-frame RTV churn.
    DXGI_SWAP_CHAIN_DESC sd = {};
    if (FAILED(m_real->GetDesc(&sd))) return E_FAIL;
    if (sd.SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL &&
        sd.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD)
        return S_OK;
    ID3D10Device* dev = m_parent->GetReal();
    if (!dev) return E_FAIL;
    ID3D10Texture2D* bb = nullptr;
    HRESULT hr = m_real->GetBuffer(0, __uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&bb));
    if (FAILED(hr) || !bb) return hr;
    ID3D10RenderTargetView* rtv = nullptr;
    hr = dev->CreateRenderTargetView(bb, nullptr, &rtv);
    bb->Release();
    if (FAILED(hr)) return hr;
    if (m_realBBRTV) m_realBBRTV->Release();
    m_realBBRTV = rtv;
    return S_OK;
}

HRESULT SwapChain10Proxy::EnsureStereoBackBuffer()
{
    if (m_leftBB && m_rightBB) return S_OK;
    if (!m_real || !m_parent) return E_FAIL;

    DXGI_SWAP_CHAIN_DESC desc = {};
    HRESULT hr = m_real->GetDesc(&desc);
    if (FAILED(hr)) return hr;

    // Frame-sequential shutter: switch the display to 120 Hz before we build
    // the stereo BBs, so the double-present's two flips land on consecutive
    // vblanks (otherwise they tear / land in one scanout). May update `desc`.
    if (Nvidia3DSelected())
        ApplyShutterRefreshRate(desc);

    m_bbWidth  = desc.BufferDesc.Width;
    m_bbHeight = desc.BufferDesc.Height;
    m_bbFormat = desc.BufferDesc.Format;

    ID3D10Device* dev = m_parent->GetReal();
    if (!dev) return E_FAIL;

    D3D10_TEXTURE2D_DESC td = {};
    td.Width            = m_bbWidth;
    td.Height           = m_bbHeight;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = m_bbFormat;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D10_USAGE_DEFAULT;
    td.BindFlags        = D3D10_BIND_RENDER_TARGET | D3D10_BIND_SHADER_RESOURCE;

    HRESULT hrL = dev->CreateTexture2D(&td, nullptr, &m_leftBB);
    HRESULT hrR = dev->CreateTexture2D(&td, nullptr, &m_rightBB);
    if (FAILED(hrL) || FAILED(hrR))
    {
        DDILog("SwapChain10Proxy::EnsureStereoBackBuffer: CreateTexture2D failed hrL=0x%08lX hrR=0x%08lX\n", hrL, hrR);
        if (m_leftBB)  { m_leftBB->Release();  m_leftBB  = nullptr; }
        if (m_rightBB) { m_rightBB->Release(); m_rightBB = nullptr; }
        return FAILED(hrL) ? hrL : hrR;
    }

    HRESULT hrSL = dev->CreateShaderResourceView(m_leftBB,  nullptr, &m_leftSRV);
    HRESULT hrSR = dev->CreateShaderResourceView(m_rightBB, nullptr, &m_rightSRV);
    if (FAILED(hrSL) || FAILED(hrSR))
    {
        DDILog("SwapChain10Proxy::EnsureStereoBackBuffer: CreateSRV failed hrSL=0x%08lX hrSR=0x%08lX\n", hrSL, hrSR);
        ReleaseStereoBackBuffer();
        return FAILED(hrSL) ? hrSL : hrSR;
    }

    // Same refcount discipline as DX11: Texture2D10Proxy takes ownership of
    // refs passed in, so we AddRef once more so SwapChain keeps an
    // independent ref via m_leftBB / m_rightBB.
    m_leftBB->AddRef();
    m_rightBB->AddRef();
    m_wrappedBB = new Texture2D10Proxy(m_leftBB, m_rightBB, m_parent);

    ID3D10Texture2D* realBBTex = nullptr;
    hr = m_real->GetBuffer(0, __uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&realBBTex));
    if (FAILED(hr) || !realBBTex)
    {
        DDILog("SwapChain10Proxy::EnsureStereoBackBuffer: real GetBuffer failed 0x%08lX\n", hr);
        ReleaseStereoBackBuffer();
        return hr;
    }
    hr = dev->CreateRenderTargetView(realBBTex, nullptr, &m_realBBRTV);
    realBBTex->Release();
    if (FAILED(hr))
    {
        DDILog("SwapChain10Proxy::EnsureStereoBackBuffer: real BB RTV create failed 0x%08lX\n", hr);
        ReleaseStereoBackBuffer();
        return hr;
    }

    DDILog("SwapChain10Proxy::EnsureStereoBackBuffer: leftBB=%p rightBB=%p wrappedBB=%p (%ux%u fmt=%d)\n",
           m_leftBB, m_rightBB, m_wrappedBB, m_bbWidth, m_bbHeight, (int)m_bbFormat);
    return S_OK;
}

void SwapChain10Proxy::ReleaseStereoBackBuffer()
{
    if (m_realBBRTV) { m_realBBRTV->Release(); m_realBBRTV = nullptr; }
    if (m_leftSRV)   { m_leftSRV->Release();   m_leftSRV   = nullptr; }
    if (m_rightSRV)  { m_rightSRV->Release();  m_rightSRV  = nullptr; }
    if (m_wrappedBB) { m_wrappedBB->Release(); m_wrappedBB = nullptr; }
    if (m_leftBB)    { m_leftBB->Release();    m_leftBB    = nullptr; }
    if (m_rightBB)   { m_rightBB->Release();   m_rightBB   = nullptr; }
    m_bbWidth = m_bbHeight = 0;
    m_bbFormat = DXGI_FORMAT_UNKNOWN;
}

HRESULT SwapChain10Proxy::EnsureComposite()
{
    if (m_compositeVS && m_compositePS && m_compositePS_Eye && m_compositeSampler) return S_OK;
    if (!m_parent) return E_FAIL;
    ID3D10Device* dev = m_parent->GetReal();
    if (!dev) return E_FAIL;

    ID3DBlob* vsBlob = nullptr; ID3DBlob* psBlob = nullptr; ID3DBlob* err = nullptr;
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;

    HRESULT hrVS = D3DCompile(
        k_compositeShaderSrc10, strlen(k_compositeShaderSrc10),
        "wiz3D_composite_dx10", nullptr, nullptr,
        "VSMain", "vs_4_0", flags, 0, &vsBlob, &err);
    if (FAILED(hrVS))
    {
        DDILog("SwapChain10Proxy::EnsureComposite: VS compile failed 0x%08lX: %s\n",
               hrVS, err ? (const char*)err->GetBufferPointer() : "(no log)");
        if (err) err->Release();
        return hrVS;
    }
    if (err) { err->Release(); err = nullptr; }

    HRESULT hrPS = D3DCompile(
        k_compositeShaderSrc10, strlen(k_compositeShaderSrc10),
        "wiz3D_composite_dx10", nullptr, nullptr,
        "PSMain", "ps_4_0", flags, 0, &psBlob, &err);
    if (FAILED(hrPS))
    {
        DDILog("SwapChain10Proxy::EnsureComposite: PS compile failed 0x%08lX: %s\n",
               hrPS, err ? (const char*)err->GetBufferPointer() : "(no log)");
        if (err) err->Release();
        vsBlob->Release();
        return hrPS;
    }
    if (err) { err->Release(); err = nullptr; }

    HRESULT hr = dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                                          &m_compositeVS);
    vsBlob->Release();
    if (FAILED(hr)) { psBlob->Release(); return hr; }

    hr = dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
                                 &m_compositePS);
    psBlob->Release();
    if (FAILED(hr)) { ReleaseComposite(); return hr; }

    // Nvidia3DOutput shutter mode: single-eye full-frame blit PS.
    ID3DBlob* eyeBlob = nullptr;
    HRESULT hrEye = D3DCompile(
        k_compositeShaderSrc10, strlen(k_compositeShaderSrc10),
        "wiz3D_composite_dx10", nullptr, nullptr,
        "PSMain_Eye", "ps_4_0", flags, 0, &eyeBlob, &err);
    if (FAILED(hrEye))
    {
        DDILog("SwapChain10Proxy::EnsureComposite: Eye PS compile failed 0x%08lX: %s\n",
               hrEye, err ? (const char*)err->GetBufferPointer() : "(no log)");
        if (err) err->Release();
        ReleaseComposite();
        return hrEye;
    }
    if (err) { err->Release(); err = nullptr; }
    hr = dev->CreatePixelShader(eyeBlob->GetBufferPointer(), eyeBlob->GetBufferSize(),
                                 &m_compositePS_Eye);
    eyeBlob->Release();
    if (FAILED(hr)) { ReleaseComposite(); return hr; }

    D3D10_SAMPLER_DESC sd = {};
    sd.Filter         = D3D10_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU       = D3D10_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D10_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D10_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D10_COMPARISON_NEVER;
    sd.MinLOD         = 0.f;
    sd.MaxLOD         = D3D10_FLOAT32_MAX;
    hr = dev->CreateSamplerState(&sd, &m_compositeSampler);
    if (FAILED(hr)) { ReleaseComposite(); return hr; }

    D3D10_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D10_FILL_SOLID;
    rd.CullMode = D3D10_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    hr = dev->CreateRasterizerState(&rd, &m_compositeRaster);
    if (FAILED(hr)) { ReleaseComposite(); return hr; }

    D3D10_BLEND_DESC bd = {};
    bd.BlendEnable[0]           = FALSE;
    bd.RenderTargetWriteMask[0] = D3D10_COLOR_WRITE_ENABLE_ALL;
    hr = dev->CreateBlendState(&bd, &m_compositeBlend);
    if (FAILED(hr)) { ReleaseComposite(); return hr; }

    D3D10_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable    = FALSE;
    dsd.StencilEnable  = FALSE;
    dsd.DepthWriteMask = D3D10_DEPTH_WRITE_MASK_ZERO;
    hr = dev->CreateDepthStencilState(&dsd, &m_compositeDepthStencil);
    if (FAILED(hr)) { ReleaseComposite(); return hr; }

    DDILog("SwapChain10Proxy::EnsureComposite: VS=%p PS=%p sampler=%p\n",
           m_compositeVS, m_compositePS, m_compositeSampler);
    return S_OK;
}

void SwapChain10Proxy::ReleaseComposite()
{
    if (m_compositeDepthStencil) { m_compositeDepthStencil->Release(); m_compositeDepthStencil = nullptr; }
    if (m_compositeBlend)        { m_compositeBlend->Release();        m_compositeBlend        = nullptr; }
    if (m_compositeRaster)       { m_compositeRaster->Release();       m_compositeRaster       = nullptr; }
    if (m_compositeSampler)      { m_compositeSampler->Release();      m_compositeSampler      = nullptr; }
    if (m_compositePS_Eye)       { m_compositePS_Eye->Release();       m_compositePS_Eye       = nullptr; }
    if (m_compositePS)           { m_compositePS->Release();           m_compositePS           = nullptr; }
    if (m_compositeVS)           { m_compositeVS->Release();           m_compositeVS           = nullptr; }
}

void SwapChain10Proxy::DoComposite()
{
    if (!m_parent || !m_realBBRTV || !m_leftSRV || !m_rightSRV) return;
    if (FAILED(EnsureComposite())) return;

    ID3D10Device* dev = m_parent->GetReal();
    if (!dev) return;

    ID3D10ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
    dev->PSSetShaderResources(0, 2, nullSRVs);

    dev->OMSetRenderTargets(1, &m_realBBRTV, nullptr);

    // D3D10_VIEWPORT uses INT/UINT for pos/size (D3D11 uses FLOAT).
    D3D10_VIEWPORT vp = {};
    vp.TopLeftX = 0;
    vp.TopLeftY = 0;
    vp.Width    = m_bbWidth;
    vp.Height   = m_bbHeight;
    vp.MinDepth = 0.f;
    vp.MaxDepth = 1.f;
    dev->RSSetViewports(1, &vp);
    dev->RSSetState(m_compositeRaster);

    const FLOAT blendFactor[4] = { 1.f, 1.f, 1.f, 1.f };
    dev->OMSetBlendState(m_compositeBlend, blendFactor, 0xFFFFFFFF);
    dev->OMSetDepthStencilState(m_compositeDepthStencil, 0);

    ID3D10ShaderResourceView* srvs[2] = { m_leftSRV, m_rightSRV };
    dev->PSSetShaderResources(0, 2, srvs);
    dev->PSSetSamplers(0, 1, &m_compositeSampler);

    dev->VSSetShader(m_compositeVS);
    dev->PSSetShader(m_compositePS);
    dev->GSSetShader(nullptr);

    dev->IASetInputLayout(nullptr);
    dev->IASetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dev->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
    dev->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);

    dev->Draw(3, 0);

    dev->PSSetShaderResources(0, 2, nullSRVs);
}

// ---------------------------------------------------------------------------
// Nvidia3DOutput native shutter mode (DX10 COM-wrap). Mirror of the DX11
// path in SwapChain11Proxy: each Present blits ONE eye full-frame into the
// real BB and pushes the matching eye into the NVSTUSB shared-memory ring.
// ---------------------------------------------------------------------------
bool SwapChain10Proxy::Nvidia3DSelected() const
{
    return Nvidia3DOutputSelected();
}

bool SwapChain10Proxy::RunNvidia3DShutter()
{
    // Stereo off: only the left eye is rendered, so do not open the shutter.
    if (!gInfo.Input.StereoActive) return false;
    if (!m_parent || !m_realBBRTV || !m_leftSRV || !m_rightSRV) return false;
    if (!m_compositePS_Eye) return false;   // EnsureComposite ran in DoComposite

    if (!m_nvstusbInited)
    {
        m_nvstusb.Init();
        m_nvstusbInited = true;
    }

    // Frame-sequential double-present: the starting eye is FIXED (static
    // <SwapEyes> XOR the host's runtime FLAG_INVERT_EYES); Present flips this
    // eye, then the opposite one.
    bool right = false;
    if (gInfo.Input.SwapEyes)         right = !right;
    if (m_nvstusb.ShouldInvertEyes()) right = !right;
    m_nvstusbEyeRight = right;

    // Pin this eye to a real scanout boundary before drawing it (see DX11's
    // RunNvidia3DShutter); false = no helper anchor, so don't wait.
    m_nvstusb.WaitForDisplayVBlank();

    // Flip-model swap chains rotate the back buffer each Present; point at the
    // current one before drawing this frame's first eye.
    RefreshRealBBRTV();

    if (!BlitNvidia3DShutterEye(right)) return false;
    m_nvstusbActiveFrame = true;

    static bool s_nvstusbModeLogged = false;
    if (!s_nvstusbModeLogged)
    {
        s_nvstusbModeLogged = true;
        DWORD hz = 0;
        DEVMODEA dm = {};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm))
            hz = dm.dmDisplayFrequency;
        DDILog("SwapChain10Proxy::RunNvidia3DShutter: frame-sequential double-present active (display=%lu Hz; needs >=120 for 60 Hz/eye)\n",
               (unsigned long)hz);
    }

    {
        RECT dest = {};
        DXGI_SWAP_CHAIN_DESC sd = {};
        if (m_real && SUCCEEDED(m_real->GetDesc(&sd)) && sd.OutputWindow)
        {
            RECT client = {};
            if (GetClientRect(sd.OutputWindow, &client))
            {
                POINT origin = { client.left, client.top };
                ClientToScreen(sd.OutputWindow, &origin);
                dest.left   = origin.x;
                dest.top    = origin.y;
                dest.right  = origin.x + (client.right  - client.left);
                dest.bottom = origin.y + (client.bottom - client.top);
            }
        }
        m_nvstusbMonitor.Refresh(&dest, &m_nvstusb);
    }
    return true;
}

bool SwapChain10Proxy::BlitNvidia3DShutterEye(bool right, bool enqueue)
{
    if (!m_parent || !m_realBBRTV || !m_leftSRV) return false;
    if (right && !m_rightSRV) return false;
    if (!m_compositePS_Eye) return false;

    const bool queued = enqueue && m_nvstusb.EnqueueSwap(right);

    static int s_nvstusbLogN = 0;
    if (s_nvstusbLogN++ < 4)
        DDILog("SwapChain10Proxy::BlitNvidia3DShutterEye: eye=%s queued=%d\n",
               right ? "R" : "L", (int)queued);

    ID3D10Device* dev = m_parent->GetReal();
    if (!dev) return false;

    ID3D10ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
    dev->PSSetShaderResources(0, 2, nullSRVs);

    dev->OMSetRenderTargets(1, &m_realBBRTV, nullptr);
    D3D10_VIEWPORT vp = {};
    vp.TopLeftX = 0;
    vp.TopLeftY = 0;
    vp.Width    = m_bbWidth;
    vp.Height   = m_bbHeight;
    vp.MinDepth = 0.f;
    vp.MaxDepth = 1.f;
    dev->RSSetViewports(1, &vp);
    dev->RSSetState(m_compositeRaster);

    const FLOAT blendFactor[4] = { 1.f, 1.f, 1.f, 1.f };
    dev->OMSetBlendState(m_compositeBlend, blendFactor, 0xFFFFFFFF);
    dev->OMSetDepthStencilState(m_compositeDepthStencil, 0);

    ID3D10ShaderResourceView* eye = right ? m_rightSRV : m_leftSRV;
    dev->PSSetShaderResources(0, 1, &eye);
    dev->PSSetSamplers(0, 1, &m_compositeSampler);

    dev->VSSetShader(m_compositeVS);
    dev->PSSetShader(m_compositePS_Eye);
    dev->GSSetShader(nullptr);

    dev->IASetInputLayout(nullptr);
    dev->IASetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dev->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
    dev->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);

    dev->Draw(3, 0);

    dev->PSSetShaderResources(0, 2, nullSRVs);
    return true;
}

void SwapChain10Proxy::ReleaseNvidia3DShutter()
{
    m_nvstusb.Shutdown();
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    if (Buffer != 0 || !ppSurface)
        return m_real->GetBuffer(Buffer, riid, ppSurface);

    if (FAILED(EnsureStereoBackBuffer()))
        return m_real->GetBuffer(Buffer, riid, ppSurface);

    if (!m_wrappedBB)
        return m_real->GetBuffer(Buffer, riid, ppSurface);

    HRESULT hr = m_wrappedBB->QueryInterface(riid, ppSurface);
    if (SUCCEEDED(hr))
    {
        DDILog("SwapChain10Proxy::GetBuffer(0): returned wrapped BB=%p\n", m_wrappedBB);
        return hr;
    }
    return m_real->GetBuffer(Buffer, riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::ResizeBuffers(
    UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    DDILog("SwapChain10Proxy::ResizeBuffers: count=%u %ux%u fmt=%d flags=0x%X\n",
           BufferCount, Width, Height, (int)NewFormat, SwapChainFlags);
    // Clear recording — BB-derived handles in the closures would dangle.
    if (m_parent) m_parent->ClearFrameCommands();
    ReleaseStereoBackBuffer();
    HRESULT hr = m_real->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
    DDILog("SwapChain10Proxy::ResizeBuffers -> hr=0x%08lX\n", hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    // Parity with SwapChain11Proxy::SetFullscreenState: fullscreen transitions
    // can implicitly resize the swap chain and invalidate BB-derived closures.
    // Clear the frame-replay queue so right-eye replay can't re-issue stale
    // state (the game will re-record the frame after the transition settles).
    DDILog("SwapChain10Proxy::SetFullscreenState: fullscreen=%d target=%p emu=%d\n",
           (int)Fullscreen, pTarget, (int)m_emulateFullscreen);
    if (m_parent) m_parent->ClearFrameCommands();

    // Emulated chain never enters fullscreen on the real swap chain, but
    // leaving it always reaches DXGI: Alt+Enter can switch the real chain
    // behind us, and a fullscreen chain must go windowed before it's released.
    if (m_emulateFullscreen)
    {
        m_gameFullscreen = Fullscreen;
        if (Fullscreen) return S_OK;  // fake the fullscreen entry
    }

    HRESULT hr = m_real->SetFullscreenState(Fullscreen, pTarget);
    DDILog("SwapChain10Proxy::SetFullscreenState -> hr=0x%08lX\n", hr);
    return hr;
}

// GetDesc / GetDesc1 overrides — when emulating fullscreen, patch the
// returned Windowed flag so the game still sees "fullscreen" even though the
// real chain stays windowed. Mirrors SwapChain11Proxy::GetDesc at line 1577.
HRESULT STDMETHODCALLTYPE SwapChain10Proxy::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
    HRESULT hr = m_real->GetDesc(pDesc);
    if (SUCCEEDED(hr) && pDesc && m_emulateFullscreen)
        pDesc->Windowed = !m_gameFullscreen;
    return hr;
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    if (!m_real1) return E_NOINTERFACE;
    // DXGI_SWAP_CHAIN_DESC1 has no Windowed field; fullscreen is reported via
    // the separate GetFullscreenDesc below. GetDesc1 passes through unchanged.
    return m_real1->GetDesc1(pDesc);
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    if (!m_real1) return E_NOINTERFACE;
    HRESULT hr = m_real1->GetFullscreenDesc(pDesc);
    if (SUCCEEDED(hr) && pDesc && m_emulateFullscreen)
        pDesc->Windowed = !m_gameFullscreen;
    return hr;
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    if (!m_emulateFullscreen) return m_real->GetFullscreenState(pFullscreen, ppTarget);
    // Emulated path: hand the game whatever fullscreen state it last asked for.
    if (pFullscreen) *pFullscreen = m_gameFullscreen;
    if (ppTarget)
    {
        *ppTarget = nullptr;
        if (m_gameFullscreen) m_real->GetContainingOutput(ppTarget);
    }
    return S_OK;
}

void SwapChain10Proxy::OnPresentBoundaryPre()
{
    // Zondision glasses-free display (Zimo M1 etc.) keeps its 3D state in sync with
    // StereoActive each present. Fires regardless of UseCOMWrapReplay -- the DX10
    // composite stays whatever it was, Zondision just adds a Set3D call out-of-band.
    ::wiz3d::ZondisionTick();
    if (!gInfo.UseCOMWrapReplay) return;
    if (!m_parent) return;
    if (m_parent->IsPresentHookActive())
        m_parent->ReplayFrameCommands(Device10Proxy::Eye::Right);

    // 0.5.0: output-mode dispatch at Present boundary. DX10 currently has
    // only the SBS composite implemented -- SR Weave, 3DVisionGlasses, and
    // Katanga are DX11 Stereo-Injector features whose DX10 ports are
    // pending (each needs a DX10->DX11 shared-handle bridge since the SR
    // weaver and NV3D-Lib both take ID3D11Device inputs). This dispatch
    // layer is the hook point where those ports will land as drop-in
    // methods, and the diagnostic logging below answers the recurring
    // "DX10 is still the same" test observation -- it reports which output
    // mode was selected and what the composite inputs looked like at the
    // first few Present calls, so a user can confirm whether DX10 is even
    // reaching this path on a given game.
    static int   s_logN  = 0;
    static DWORD s_lastMode = 0xFFFFFFFF;
    const DWORD mode = gInfo.OutputMode;
    if (s_logN < 5 || mode != s_lastMode)
    {
        if (s_logN < 5) ++s_logN;
        s_lastMode = mode;
        DDILog("SwapChain10Proxy::OnPresentBoundaryPre: OutputMode=%u (%s) "
               "leftSRV=%p rightSRV=%p realBBRTV=%p BB=%ux%u\n",
               mode,
               (mode == wiz3d::OUTMODE_HALF_SIDE_BY_SIDE)    ? "HalfSBS" :
               (mode == wiz3d::OUTMODE_FULL_SIDE_BY_SIDE)    ? "FullSBS" :
               (mode == wiz3d::OUTMODE_HALF_TOP_AND_BOTTOM)  ? "HalfTAB" :
               (mode == wiz3d::OUTMODE_FULL_TOP_AND_BOTTOM)  ? "FullTAB" :
               (mode == wiz3d::OUTMODE_ANAGLYPH)             ? "Anaglyph" :
               (mode == wiz3d::OUTMODE_ROW_INTERLEAVED)      ? "RowIL" :
               (mode == wiz3d::OUTMODE_COLUMN_INTERLEAVED)   ? "ColumnIL" :
               (mode == wiz3d::OUTMODE_CHECKERBOARD)         ? "Checker" :
               (mode == wiz3d::OUTMODE_SR_WEAVE)             ? "SRWeave" :
               (mode == wiz3d::OUTMODE_STEREO_MIRROR)        ? "Mirror" :
               (mode == wiz3d::OUTMODE_3DVISION_GLASSES)     ? "3DVisionGlasses" :
               (mode == wiz3d::OUTMODE_KATANGA)              ? "Katanga" :
               (mode == wiz3d::OUTMODE_NVIDIA3D)             ? "Nvidia3DOutput" :
               "Unknown",
               (void*)m_leftSRV, (void*)m_rightSRV, (void*)m_realBBRTV,
               m_bbWidth, m_bbHeight);

        if (mode == wiz3d::OUTMODE_SR_WEAVE)
            DDILog("  -> SR Weave DX10 output not yet implemented; falling back to SBS composite.\n");
        else if (mode == wiz3d::OUTMODE_3DVISION_GLASSES)
            DDILog("  -> 3DVisionGlasses DX10 output not yet implemented; falling back to SBS composite.\n");
        else if (mode == wiz3d::OUTMODE_KATANGA)
            DDILog("  -> Katanga DX10 output not yet implemented; falling back to SBS composite.\n");
    }

    // Native Nvidia3DOutput shutter (pinned via <OutputMethodDll>): per-eye
    // page-flip into the real BB + NVSTUSB shared-memory emitter. Selected by
    // the plugin name, independent of the numeric OutputMode. With stereo off
    // the game only fills the left eye: draw that eye once, full-frame, and
    // let Present run a normal single-flip frame (no shutter, no double
    // Present of a stale right eye).
    if (Nvidia3DSelected())
    {
        if (gInfo.Input.StereoActive)
        {
            if (RunNvidia3DShutter()) return;
        }
        else
        {
            RefreshRealBBRTV();
            if (BlitNvidia3DShutterEye(false, false)) return;
        }
    }

    // Remaining paths fall through to the SBS composite. Future output ports
    // (SR Weave, NV3D-Lib shutter, Katanga) add their own invocations here and
    // skip DoComposite when they succeed, mirroring SwapChain11Proxy's
    // RunKatanga / RunNV3DGlasses / RunSRWeave dispatch (SwapChain11Proxy.cpp:791-793).
    DoComposite();
}

void SwapChain10Proxy::OnPresentBoundaryPost()
{
    if (!m_parent) return;
    m_parent->ClearFrameCommands();
    m_parent->SetPresentHookActive(true);
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::Present(UINT SyncInterval, UINT Flags)
{
    m_nvstusbActiveFrame = false;   // set by RunNvidia3DShutter if the shutter ran
    OnPresentBoundaryPre();
    // Nvidia3DOutput shutter: force vsync so each eye-Present blocks to its own
    // vblank boundary (parity with the DX9 plugin's INTERVAL_ONE). Stereo off
    // is a single mono flip per frame, so the game's vsync choice stays.
    if (!gInfo.ForceVSyncOff && Nvidia3DSelected() && gInfo.Input.StereoActive) SyncInterval = 1;
    // DXGI forbids ALLOW_TEARING with a non-zero SyncInterval, and DO_NOT_WAIT
    // with a blocking interval makes Present return DXGI_ERROR_WAS_STILL_DRAWING
    // (a retrying game spins). Strip both on the shutter path (see
    // SwapChain11Proxy::PresentFrame). The stereo-off mono blit also rewrites
    // the whole real BB, so it keeps the full-buffer Present too.
    const UINT presentFlags = Nvidia3DSelected()
        ? (Flags & ~(DXGI_PRESENT_ALLOW_TEARING | DXGI_PRESENT_DO_NOT_WAIT)) : Flags;
    HRESULT hr = m_real->Present(SyncInterval, presentFlags);
    // Frame-sequential double-present: flip the paired eye so both land on
    // consecutive vblanks (60 Hz/eye for a 60 fps-capped game).
    // Diagnostic escape hatch: WIZ3D_NVSTUSB_SINGLE_PRESENT=1 falls back to one
    // eye per game frame to isolate double-present cost when diagnosing drops.
    static const int s_nvstusbSinglePresent = getenv("WIZ3D_NVSTUSB_SINGLE_PRESENT") ? 1 : 0;
    if (m_nvstusbActiveFrame && gInfo.Input.StereoActive && !gInfo.ForceVSyncOff && !s_nvstusbSinglePresent && SUCCEEDED(hr))
    {
        // The first Present may have rotated a flip-model back buffer.  Pin the
        // paired eye to the next display vblank so it lands one refresh after
        // the first instead of coalescing with it.
        m_nvstusb.WaitForDisplayVBlank();
        RefreshRealBBRTV();
        if (BlitNvidia3DShutterEye(!m_nvstusbEyeRight))
        {
            HRESULT hr2 = m_real->Present(SyncInterval, 0);
            if (FAILED(hr2)) hr = hr2;
        }
    }
    OnPresentBoundaryPost();
    return hr;
}

HRESULT STDMETHODCALLTYPE SwapChain10Proxy::Present1(UINT SyncInterval, UINT PresentFlags,
    const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    if (!m_real1) return E_NOINTERFACE;
    m_nvstusbActiveFrame = false;
    OnPresentBoundaryPre();
    // Nvidia3DOutput shutter: force vsync only while stereo is on (see Present above).
    if (!gInfo.ForceVSyncOff && Nvidia3DSelected() && gInfo.Input.StereoActive) SyncInterval = 1;
    // Shutter path: full-buffer Present with ALLOW_TEARING stripped (invalid
    // with SyncInterval!=0, and dirty rects would leave the re-composited eye
    // stale). Non-shutter path keeps the game's Present1 + params.
    HRESULT hr;
    if (Nvidia3DSelected())
        hr = m_real->Present(SyncInterval, PresentFlags & ~(DXGI_PRESENT_ALLOW_TEARING | DXGI_PRESENT_DO_NOT_WAIT));
    else
        hr = m_real1->Present1(SyncInterval, PresentFlags, pPresentParameters);
    // Diagnostic escape hatch: WIZ3D_NVSTUSB_SINGLE_PRESENT=1 falls back to one
    // eye per game frame to isolate double-present cost when diagnosing drops.
    static const int s_nvstusbSinglePresent = getenv("WIZ3D_NVSTUSB_SINGLE_PRESENT") ? 1 : 0;
    if (m_nvstusbActiveFrame && gInfo.Input.StereoActive && !gInfo.ForceVSyncOff && !s_nvstusbSinglePresent && SUCCEEDED(hr))
    {
        // The first Present may have rotated a flip-model back buffer.  Pin the
        // paired eye to the next display vblank so it lands one refresh after
        // the first instead of coalescing with it.
        m_nvstusb.WaitForDisplayVBlank();
        RefreshRealBBRTV();
        if (BlitNvidia3DShutterEye(!m_nvstusbEyeRight))
        {
            HRESULT hr2 = m_real->Present(SyncInterval, 0);
            if (FAILED(hr2)) hr = hr2;
        }
    }
    OnPresentBoundaryPost();
    return hr;
}

} // namespace wiz3d
