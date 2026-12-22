#pragma once
// ============================================================================
// src/renderer_d3d11.h — Pipeline D3D11 (Lite-FSR 5-Tap + RCAS + Frame Gen)
// ============================================================================

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

using Microsoft::WRL::ComPtr;

struct LiteScaleSettings {
    UINT  hotkeyMods = MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    UINT  hotkeyVk   = 'S';
    bool  useWgc     = true;
    bool  startInTray = true;
    bool  runAtStartup = false;
    bool  hideCursorOnOverlay = false;
    bool  autoStopOnFocusLost = true;

    int   algorithm  = 1;     // 0=bilinear, 1=lite-fsr-5tap, 2=fsr1-12tap
    float scaleFactor = 0.59f;
    float rcasSharpness = 0.65f;
    bool  frameGen   = true;
    bool  hudProtect = true;
    int   searchRadius = 2;
    int   baseFpsHint = 30;
    int   pacingMode  = 2;    // 0=off, 1=sleep-lock, 2=hybrid-spin (Sleep + QPC)
    int   targetFpsLock = 60; // 0=livre, 30, 40, 45, 60, 90, 120
};

struct alignas(16) ShaderParams {
    float inputSize[2];
    float outputSize[2];
    float cropRect[4];
    float sharpness;
    float alpha;
    int   algorithm;
    int   searchRadius;
    int   hudProtect;
    float pad[3];
};

struct RenderTargetTex {
    ComPtr<ID3D11Texture2D>          tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView>   rtv;
    UINT width  = 0;
    UINT height = 0;

    void Reset() { rtv.Reset(); srv.Reset(); tex.Reset(); width = height = 0; }
};

class LiteScaleRenderer {
public:
    bool Init(ID3D11Device* device, ID3D11DeviceContext* ctx, const std::wstring& hlslPath) {
        m_dev = device;
        m_ctx = ctx;

        ComPtr<ID3DBlob> err;
        auto compile = [&](const char* entry, const char* profile, ComPtr<ID3DBlob>& out) -> bool {
            HRESULT hr = D3DCompileFromFile(
                hlslPath.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &err);
            return SUCCEEDED(hr);
        };

        ComPtr<ID3DBlob> vsBlob, psCrop, psMot, psSynth, psUp, psRcas;
        if (!compile("VS_Fullscreen",    "vs_5_0", vsBlob))  return false;
        if (!compile("PS_CropDownsample","ps_5_0", psCrop))  return false;
        if (!compile("PS_CoarseMotion",  "ps_5_0", psMot))   return false;
        if (!compile("PS_FrameSynth",    "ps_5_0", psSynth)) return false;
        if (!compile("PS_Upscale",       "ps_5_0", psUp))    return false;
        if (!compile("PS_RcasLite",      "ps_5_0", psRcas))  return false;

        m_dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vs);
        m_dev->CreatePixelShader(psCrop->GetBufferPointer(),  psCrop->GetBufferSize(),  nullptr, &m_psCrop);
        m_dev->CreatePixelShader(psMot->GetBufferPointer(),   psMot->GetBufferSize(),   nullptr, &m_psMotion);
        m_dev->CreatePixelShader(psSynth->GetBufferPointer(), psSynth->GetBufferSize(), nullptr, &m_psSynth);
        m_dev->CreatePixelShader(psUp->GetBufferPointer(),    psUp->GetBufferSize(),    nullptr, &m_psUpscale);
        m_dev->CreatePixelShader(psRcas->GetBufferPointer(),  psRcas->GetBufferSize(),  nullptr, &m_psRcas);

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(ShaderParams);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        m_dev->CreateBuffer(&cbd, nullptr, &m_cbParams);

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        m_dev->CreateSamplerState(&sd, &m_sampLinear);

        return true;
    }

    void EnsureTargets(UINT inW, UINT inH, UINT outW, UINT outH) {
        if (m_inW == inW && m_inH == inH && m_outW == outW && m_outH == outH) return;
        m_inW = inW; m_inH = inH; m_outW = outW; m_outH = outH;

        CreateRT(m_prevLow,   inW,  inH);
        CreateRT(m_currLow,   inW,  inH);
        CreateRT(m_synthLow,  inW,  inH);
        CreateRT(m_motion,    (std::max)(24u, inW / 8), (std::max)(16u, inH / 8));
        CreateRT(m_upscaled,  outW, outH);
        m_hasHistory = false;
    }

    // Atualiza o ring-buffer quando um novo quadro real chega da captura
    void PushNewCapturedFrame(ID3D11ShaderResourceView* srcSrv, const float crop[4], const LiteScaleSettings& cfg) {
        std::swap(m_prevLow, m_currLow);

        ShaderParams p{};
        p.inputSize[0]  = (float)m_inW;
        p.inputSize[1]  = (float)m_inH;
        p.outputSize[0] = (float)m_outW;
        p.outputSize[1] = (float)m_outH;
        memcpy(p.cropRect, crop, sizeof(p.cropRect));
        p.sharpness    = cfg.rcasSharpness;
        p.algorithm    = cfg.algorithm;
        p.searchRadius = cfg.searchRadius;
        p.hudProtect   = cfg.hudProtect ? 1 : 0;

        ID3D11ShaderResourceView* srvs0[3] = { srcSrv, nullptr, nullptr };
        RunPass(m_currLow.rtv.Get(), m_inW, m_inH, m_psCrop.Get(), srvs0, p);

        if (m_hasHistory && cfg.frameGen) {
            ID3D11ShaderResourceView* motSrvs[3] = { m_prevLow.srv.Get(), m_currLow.srv.Get(), nullptr };
            RunPass(m_motion.rtv.Get(), m_motion.width, m_motion.height, m_psMotion.Get(), motSrvs, p);
        }
        m_hasHistory = true;
    }

    // Renderiza quadro real (useSynth = false) ou quadro interpolado (useSynth = true, alpha = 0.5)
    void RenderToBackBuffer(ID3D11RenderTargetView* backBufferRtv, const LiteScaleSettings& cfg, bool useSynth, float alpha) {
        ShaderParams p{};
        p.inputSize[0]  = (float)m_inW;
        p.inputSize[1]  = (float)m_inH;
        p.outputSize[0] = (float)m_outW;
        p.outputSize[1] = (float)m_outH;
        p.sharpness     = cfg.rcasSharpness;
        p.alpha         = alpha;
        p.algorithm     = cfg.algorithm;
        p.searchRadius  = cfg.searchRadius;
        p.hudProtect    = cfg.hudProtect ? 1 : 0;

        ID3D11ShaderResourceView* upscaleIn = m_currLow.srv.Get();
        if (useSynth && m_hasHistory && cfg.frameGen) {
            ID3D11ShaderResourceView* fgSrvs[3] = { m_prevLow.srv.Get(), m_currLow.srv.Get(), m_motion.srv.Get() };
            RunPass(m_synthLow.rtv.Get(), m_inW, m_inH, m_psSynth.Get(), fgSrvs, p);
            upscaleIn = m_synthLow.srv.Get();
        }

        // Upscale espacial -> m_upscaled
        ID3D11ShaderResourceView* upSrvs[3] = { upscaleIn, nullptr, nullptr };
        RunPass(m_upscaled.rtv.Get(), m_outW, m_outH, m_psUpscale.Get(), upSrvs, p);

        // RCAS-Lite -> SwapChain do Overlay Click-Through
        ID3D11ShaderResourceView* rcasSrvs[3] = { m_upscaled.srv.Get(), nullptr, nullptr };
        RunPass(backBufferRtv, m_outW, m_outH, m_psRcas.Get(), rcasSrvs, p);
    }

    bool HasHistory() const { return m_hasHistory; }

private:
    void CreateRT(RenderTargetTex& rt, UINT w, UINT h) {
        rt.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        m_dev->CreateTexture2D(&td, nullptr, &rt.tex);
        m_dev->CreateShaderResourceView(rt.tex.Get(), nullptr, &rt.srv);
        m_dev->CreateRenderTargetView(rt.tex.Get(), nullptr, &rt.rtv);
        rt.width = w;
        rt.height = h;
    }

    void RunPass(ID3D11RenderTargetView* target, UINT w, UINT h,
                 ID3D11PixelShader* ps, ID3D11ShaderResourceView* srvs[3],
                 const ShaderParams& params) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_ctx->Map(m_cbParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, &params, sizeof(ShaderParams));
            m_ctx->Unmap(m_cbParams.Get(), 0);
        }

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
        m_ctx->RSSetViewports(1, &vp);
        m_ctx->OMSetRenderTargets(1, &target, nullptr);
        m_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_ctx->IASetInputLayout(nullptr);
        m_ctx->VSSetShader(m_vs.Get(), nullptr, 0);
        m_ctx->PSSetShader(ps, nullptr, 0);
        m_ctx->PSSetConstantBuffers(0, 1, m_cbParams.GetAddressOf());
        m_ctx->PSSetSamplers(0, 1, m_sampLinear.GetAddressOf());
        m_ctx->PSSetShaderResources(0, 3, srvs);
        m_ctx->Draw(3, 0);

        // Desvincula SRVs para evitar hazard de leitura/escrita simultanea no proximo pass
        ID3D11ShaderResourceView* nullSrvs[3] = { nullptr, nullptr, nullptr };
        m_ctx->PSSetShaderResources(0, 3, nullSrvs);
    }

    ComPtr<ID3D11Device>             m_dev;
    ComPtr<ID3D11DeviceContext>      m_ctx;
    ComPtr<ID3D11VertexShader>       m_vs;
    ComPtr<ID3D11PixelShader>        m_psCrop, m_psMotion, m_psSynth, m_psUpscale, m_psRcas;
    ComPtr<ID3D11Buffer>             m_cbParams;
    ComPtr<ID3D11SamplerState>       m_sampLinear;

    RenderTargetTex m_prevLow, m_currLow, m_synthLow, m_motion, m_upscaled;
    UINT m_inW = 0, m_inH = 0, m_outW = 0, m_outH = 0;
    bool m_hasHistory = false;
};
