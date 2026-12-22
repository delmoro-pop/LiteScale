#pragma once
// ============================================================================
// src/capture_d3d11.h — Captura estilo Magpie (WGC zero-copy + DXGI fallback)
// Exclui o proprio overlay da captura via WDA_EXCLUDEFROMCAPTURE (Win10 2004+)
// ============================================================================

#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <atomic>
#include <mutex>

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

struct CapturedFrame {
    ComPtr<ID3D11Texture2D>          tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    UINT width  = 0;
    UINT height = 0;
    bool isNew  = false;
};

class WindowCapturer {
public:
    bool InitDevice(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
        m_dev = dev;
        m_ctx = ctx;

        ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(m_dev.As(&dxgiDev))) return false;

        winrt::com_ptr<IInspectable> inspectable;
        if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), inspectable.put()))) {
            return false;
        }
        m_winrtDev = inspectable.as<wgd3d::IDirect3DDevice>();
        return true;
    }

    // Inicia captura da janela alvo (modo padrao: Windows.Graphics.Capture)
    bool StartForWindow(HWND targetHwnd, bool useWgc) {
        Stop();
        m_targetHwnd = targetHwnd;
        m_useWgc = useWgc;

        if (m_useWgc) {
            return StartWgc(targetHwnd);
        }
        return StartDxgiDup(targetHwnd);
    }

    // Retorna copia GPU do frame mais recente (sem trafego na CPU!)
    CapturedFrame AcquireLatestFrame() {
        CapturedFrame out{};
        if (m_useWgc) {
            std::lock_guard<std::mutex> lock(m_mtx);
            if (!m_latestSrv) return out;
            out.tex    = m_latestTex;
            out.srv    = m_latestSrv;
            out.width  = m_latestW;
            out.height = m_latestH;
            out.isNew  = m_newFrameFlag.exchange(false);
            return out;
        }
        return AcquireDxgiDup();
    }

    // Calcula UV de recorte (remove barra de titulo/bordas do jogo como o Magpie faz)
    void ComputeClientCropRect(float cropOut[4], UINT texW, UINT texH) {
        cropOut[0] = 0.0f; cropOut[1] = 0.0f; cropOut[2] = 1.0f; cropOut[3] = 1.0f;
        if (!m_targetHwnd || texW == 0 || texH == 0) return;

        RECT winBounds{};
        if (FAILED(DwmGetWindowAttribute(m_targetHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &winBounds, sizeof(winBounds)))) {
            GetWindowRect(m_targetHwnd, &winBounds);
        }
        RECT client{};
        GetClientRect(m_targetHwnd, &client);
        POINT tl{ client.left, client.top };
        POINT br{ client.right, client.bottom };
        ClientToScreen(m_targetHwnd, &tl);
        ClientToScreen(m_targetHwnd, &br);

        if (m_useWgc) {
            float l = (float)(tl.x - winBounds.left) / (float)texW;
            float t = (float)(tl.y - winBounds.top)  / (float)texH;
            float r = (float)(br.x - winBounds.left) / (float)texW;
            float b = (float)(br.y - winBounds.top)  / (float)texH;
            cropOut[0] = (l > 0.0f && l < 1.0f) ? l : 0.0f;
            cropOut[1] = (t > 0.0f && t < 1.0f) ? t : 0.0f;
            cropOut[2] = (r > cropOut[0] && r <= 1.0f) ? r : 1.0f;
            cropOut[3] = (b > cropOut[1] && b <= 1.0f) ? b : 1.0f;
        } else {
            // Na duplicacao de monitor, recorta direto para o client rect dentro do monitor
            cropOut[0] = (float)(tl.x - m_dupOriginX) / (float)texW;
            cropOut[1] = (float)(tl.y - m_dupOriginY) / (float)texH;
            cropOut[2] = (float)(br.x - m_dupOriginX) / (float)texW;
            cropOut[3] = (float)(br.y - m_dupOriginY) / (float)texH;
        }
    }

    void Stop() {
        if (m_session) { m_session.Close(); m_session = nullptr; }
        if (m_framePool) { m_framePool.Close(); m_framePool = nullptr; }
        m_item = nullptr;
        m_duplication.Reset();
        std::lock_guard<std::mutex> lock(m_mtx);
        m_latestSrv.Reset();
        m_latestTex.Reset();
        m_latestW = m_latestH = 0;
        m_newFrameFlag = false;
    }

private:
    bool StartWgc(HWND hwnd) {
        try {
            auto factory = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            if (FAILED(factory->CreateForWindow(hwnd, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(m_item)))) {
                return false;
            }
            auto size = m_item.Size();
            m_framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                m_winrtDev, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);

            m_framePool.FrameArrived([this](auto&& sender, auto&&) {
                auto frame = sender.TryGetNextFrame();
                if (!frame) return;

                auto access = frame.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                ComPtr<ID3D11Texture2D> surfaceTex;
                if (FAILED(access->GetInterface(IID_PPV_ARGS(&surfaceTex)))) return;

                D3D11_TEXTURE2D_DESC desc{};
                surfaceTex->GetDesc(&desc);

                std::lock_guard<std::mutex> lock(m_mtx);
                if (!m_latestTex || m_latestW != desc.Width || m_latestH != desc.Height) {
                    m_latestSrv.Reset();
                    m_latestTex.Reset();
                    D3D11_TEXTURE2D_DESC copyDesc = desc;
                    copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    copyDesc.MiscFlags = 0;
                    copyDesc.Usage = D3D11_USAGE_DEFAULT;
                    if (FAILED(m_dev->CreateTexture2D(&copyDesc, nullptr, &m_latestTex))) return;
                    if (FAILED(m_dev->CreateShaderResourceView(m_latestTex.Get(), nullptr, &m_latestSrv))) return;
                    m_latestW = desc.Width;
                    m_latestH = desc.Height;
                }
                m_ctx->CopyResource(m_latestTex.Get(), surfaceTex.Get());
                m_newFrameFlag = true;
            });

            m_session = m_framePool.CreateCaptureSession(m_item);
            m_session.IsCursorCaptureEnabled(true);
            m_session.StartCapture();
            return true;
        } catch (...) {
            return false;
        }
    }

    bool StartDxgiDup(HWND hwnd) {
        HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(m_dev.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter))) return false;

        for (UINT i = 0; ; ++i) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(i, &output))) break;
            DXGI_OUTPUT_DESC od{};
            output->GetDesc(&od);
            if (od.Monitor == hMon) {
                ComPtr<IDXGIOutput1> out1;
                if (FAILED(output.As(&out1))) return false;
                if (FAILED(out1->DuplicateOutput(m_dev.Get(), &m_duplication))) return false;
                m_dupOriginX = od.DesktopCoordinates.left;
                m_dupOriginY = od.DesktopCoordinates.top;
                m_latestW = od.DesktopCoordinates.right - od.DesktopCoordinates.left;
                m_latestH = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
                return true;
            }
        }
        return false;
    }

    CapturedFrame AcquireDxgiDup() {
        CapturedFrame out{};
        if (!m_duplication) return out;

        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = m_duplication->AcquireNextFrame(0, &fi, &res);
        if (hr == S_OK && res) {
            ComPtr<ID3D11Texture2D> deskTex;
            if (SUCCEEDED(res.As(&deskTex))) {
                D3D11_TEXTURE2D_DESC desc{};
                deskTex->GetDesc(&desc);
                if (!m_latestTex || m_latestW != desc.Width || m_latestH != desc.Height) {
                    m_latestSrv.Reset(); m_latestTex.Reset();
                    D3D11_TEXTURE2D_DESC cd = desc;
                    cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    cd.MiscFlags = 0;
                    cd.Usage = D3D11_USAGE_DEFAULT;
                    m_dev->CreateTexture2D(&cd, nullptr, &m_latestTex);
                    m_dev->CreateShaderResourceView(m_latestTex.Get(), nullptr, &m_latestSrv);
                    m_latestW = desc.Width; m_latestH = desc.Height;
                }
                m_ctx->CopyResource(m_latestTex.Get(), deskTex.Get());
                out.isNew = true;
            }
            m_duplication->ReleaseFrame();
        }
        out.tex = m_latestTex;
        out.srv = m_latestSrv;
        out.width = m_latestW;
        out.height = m_latestH;
        return out;
    }

    ComPtr<ID3D11Device>        m_dev;
    ComPtr<ID3D11DeviceContext> m_ctx;
    wgd3d::IDirect3DDevice      m_winrtDev{ nullptr };
    wgc::GraphicsCaptureItem    m_item{ nullptr };
    wgc::Direct3D11CaptureFramePool m_framePool{ nullptr };
    wgc::GraphicsCaptureSession m_session{ nullptr };
    ComPtr<IDXGIOutputDuplication> m_duplication;

    HWND m_targetHwnd = nullptr;
    bool m_useWgc = true;
    LONG m_dupOriginX = 0, m_dupOriginY = 0;

    std::mutex m_mtx;
    ComPtr<ID3D11Texture2D>          m_latestTex;
    ComPtr<ID3D11ShaderResourceView> m_latestSrv;
    UINT m_latestW = 0, m_latestH = 0;
    std::atomic<bool> m_newFrameFlag{ false };
};
