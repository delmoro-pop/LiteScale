// ============================================================================
// src/main.cpp — LiteScaleWin (Estilo Magpie: 2o plano + Bandeja + Hotkey)
// Compilado com /SUBSYSTEM:WINDOWS — ZERO janela de console, 0% GPU em idle.
// ============================================================================

#include <windows.h>
#include <shellapi.h>
#include <timeapi.h>
#include <immintrin.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include <winrt/base.h>
#include <algorithm>
#include <chrono>
#include <string>

#include "renderer_d3d11.h"
#include "capture_d3d11.h"

using Microsoft::WRL::ComPtr;

static constexpr UINT WM_TRAYICON      = WM_USER + 101;
static constexpr int  HOTKEY_TOGGLE_ID = 1;
static constexpr UINT IDM_TOGGLE       = 1001;
static constexpr UINT IDM_FRAMEGEN     = 1002;
static constexpr UINT IDM_LOCK_OFF     = 1010;
static constexpr UINT IDM_LOCK_30      = 1011;
static constexpr UINT IDM_LOCK_60      = 1012;
static constexpr UINT IDM_RELOAD       = 1003;
static constexpr UINT IDM_OPEN_CFG     = 1004;
static constexpr UINT IDM_STARTUP      = 1005;
static constexpr UINT IDM_EXIT         = 1006;

// Limitador de precisao estilo RTSS / Special K (Sleep + Spin QPC ~0.05ms)
class HighPrecisionPacer {
public:
    HighPrecisionPacer() {
        QueryPerformanceFrequency(&m_freq);
        Reset();
    }
    void Reset() {
        QueryPerformanceCounter(&m_nextDeadline);
    }
    void WaitForNextFrame(int targetFps, int mode) {
        if (mode == 0 || targetFps <= 0) {
            QueryPerformanceCounter(&m_nextDeadline);
            return;
        }
        const LONGLONG intervalTicks = m_freq.QuadPart / targetFps;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);

        if (m_nextDeadline.QuadPart == 0 || now.QuadPart - m_nextDeadline.QuadPart > intervalTicks * 2) {
            m_nextDeadline.QuadPart = now.QuadPart + intervalTicks;
        } else {
            m_nextDeadline.QuadPart += intervalTicks;
        }

        // Enquanto faltar mais de 2 ms, dorme para manter CPU baixa
        while (true) {
            QueryPerformanceCounter(&now);
            double remainMs = (double)(m_nextDeadline.QuadPart - now.QuadPart) * 1000.0 / (double)m_freq.QuadPart;
            if (remainMs <= 0.0) break;
            if (remainMs > 2.0) {
                Sleep(1);
            } else if (mode == 2) {
                // hybrid-spin: micro-espera exata (trava frame pacing sem stutter)
                _mm_pause();
            } else {
                break;
            }
        }
    }
private:
    LARGE_INTEGER m_freq{};
    LARGE_INTEGER m_nextDeadline{};
};

static HWND              g_trayHwnd    = nullptr;
static HWND              g_overlayHwnd = nullptr;
static HWND              g_targetHwnd  = nullptr;
static NOTIFYICONDATAW   g_nid{};
static LiteScaleSettings g_cfg{};
static bool              g_scalingActive = false;
static bool              g_cursorHidden  = false;
static bool              g_allowTearing  = false;

static ComPtr<ID3D11Device>           g_dev;
static ComPtr<ID3D11DeviceContext>    g_ctx;
static ComPtr<IDXGISwapChain1>        g_swap;
static ComPtr<ID3D11RenderTargetView> g_bbRtv;
static LiteScaleRenderer              g_renderer;
static WindowCapturer                 g_capturer;

static std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring path(buf);
    auto pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : path.substr(0, pos);
}

static std::wstring GetConfigPath() {
    return GetExeDir() + L"\\config.ini";
}

static void ParseHotkeyString(const std::wstring& s, UINT& mods, UINT& vk) {
    mods = MOD_NOREPEAT;
    if (s.find(L"Ctrl")  != std::wstring::npos) mods |= MOD_CONTROL;
    if (s.find(L"Alt")   != std::wstring::npos) mods |= MOD_ALT;
    if (s.find(L"Shift") != std::wstring::npos) mods |= MOD_SHIFT;

    if (s.find(L"F11") != std::wstring::npos)      vk = VK_F11;
    else if (s.find(L"F10") != std::wstring::npos) vk = VK_F10;
    else if (s.find(L"F12") != std::wstring::npos) vk = VK_F12;
    else if (!s.empty())                           vk = (UINT)towupper(s.back());
    else                                           vk = 'S';
}

static void LoadConfig() {
    std::wstring ini = GetConfigPath();
    wchar_t buf[128]{};

    GetPrivateProfileStringW(L"General", L"Hotkey", L"Alt+Shift+S", buf, 128, ini.c_str());
    ParseHotkeyString(buf, g_cfg.hotkeyMods, g_cfg.hotkeyVk);

    GetPrivateProfileStringW(L"General", L"CaptureMode", L"wgc", buf, 128, ini.c_str());
    g_cfg.useWgc = (std::wstring(buf).find(L"dxgi") == std::wstring::npos);

    g_cfg.startInTray         = GetPrivateProfileIntW(L"General", L"StartMinimizedToTray", 1, ini.c_str()) != 0;
    g_cfg.runAtStartup        = GetPrivateProfileIntW(L"General", L"RunAtStartup", 0, ini.c_str()) != 0;
    g_cfg.hideCursorOnOverlay = GetPrivateProfileIntW(L"General", L"HideCursorOnOverlay", 0, ini.c_str()) != 0;
    g_cfg.autoStopOnFocusLost = GetPrivateProfileIntW(L"General", L"AutoStopOnFocusLost", 1, ini.c_str()) != 0;

    GetPrivateProfileStringW(L"Upscaler", L"Algorithm", L"lite-fsr-5tap", buf, 128, ini.c_str());
    std::wstring alg(buf);
    if (alg == L"bilinear")        g_cfg.algorithm = 0;
    else if (alg == L"fsr1-12tap") g_cfg.algorithm = 2;
    else                           g_cfg.algorithm = 1;

    GetPrivateProfileStringW(L"Upscaler", L"InternalScale", L"0.59", buf, 128, ini.c_str());
    g_cfg.scaleFactor = std::clamp((float)_wtof(buf), 0.50f, 1.00f);

    GetPrivateProfileStringW(L"Upscaler", L"RcasSharpness", L"0.65", buf, 128, ini.c_str());
    g_cfg.rcasSharpness = std::clamp((float)_wtof(buf), 0.00f, 1.00f);

    g_cfg.frameGen     = GetPrivateProfileIntW(L"FrameGen", L"Enabled", 1, ini.c_str()) != 0;
    g_cfg.hudProtect   = GetPrivateProfileIntW(L"FrameGen", L"HudProtection", 1, ini.c_str()) != 0;
    g_cfg.searchRadius = std::clamp((int)GetPrivateProfileIntW(L"FrameGen", L"MotionSearchRadius", 2, ini.c_str()), 1, 3);
    g_cfg.baseFpsHint  = std::clamp((int)GetPrivateProfileIntW(L"FrameGen", L"BaseFpsHint", 30, ini.c_str()), 15, 120);

    GetPrivateProfileStringW(L"FramePacing", L"Mode", L"hybrid-spin", buf, 128, ini.c_str());
    std::wstring pm(buf);
    if (pm == L"off")             g_cfg.pacingMode = 0;
    else if (pm == L"sleep-lock") g_cfg.pacingMode = 1;
    else                          g_cfg.pacingMode = 2;
    g_cfg.targetFpsLock = std::clamp((int)GetPrivateProfileIntW(L"FramePacing", L"TargetFpsLock", 60, ini.c_str()), 0, 240);
}

static bool IsStartupEnabled() {
    HKEY hKey{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, size = 0;
    bool exists = (RegQueryValueExW(hKey, L"LiteScaleWin", nullptr, &type, nullptr, &size) == ERROR_SUCCESS);
    RegCloseKey(hKey);
    return exists;
}

static void SetStartupEnabled(bool enable) {
    HKEY hKey{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_WRITE, &hKey) != ERROR_SUCCESS)
        return;
    if (enable) {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring quoted = L"\"" + std::wstring(exePath) + L"\"";
        RegSetValueExW(hKey, L"LiteScaleWin", 0, REG_SZ, (const BYTE*)quoted.c_str(), (DWORD)((quoted.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(hKey, L"LiteScaleWin");
    }
    RegCloseKey(hKey);
}

static void UpdateTrayTooltip() {
    swprintf_s(g_nid.szTip, L"LiteScaleWin — %s (Alt + Shift + S)", g_scalingActive ? L"ATIVO" : L"Em espera");
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static bool InitD3D11Overlay(HINSTANCE hInst) {
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"LiteScaleOverlayWindow";
    RegisterClassExW(&wc);

    // Overlay fullscreen 100% click-through (mouse e teclado passam direto para o jogo!)
    g_overlayHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"LiteScale Overlay",
        WS_POPUP, 0, 0, 1280, 720, nullptr, nullptr, hInst, nullptr);
    if (!g_overlayHwnd) return false;

    SetLayeredWindowAttributes(g_overlayHwnd, 0, 255, LWA_ALPHA);
    // Crucial estilo Magpie: impede que o WGC/DXGI capture o proprio overlay (loop infinito)
    SetWindowDisplayAffinity(g_overlayHwnd, WDA_EXCLUDEFROMCAPTURE);

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2,
                                 D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx))) {
        return false;
    }

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    g_dev.As(&dxgiDev);
    dxgiDev->GetAdapter(&adapter);
    adapter->GetParent(IID_PPV_ARGS(&factory));

    // Verifica suporte a tearing (fallback seguro em iGPUs/drivers antigos)
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory.As(&factory5))) {
        BOOL allow = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) {
            g_allowTearing = (allow == TRUE);
        }
    }

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width       = 1280;
    scd.Height      = 720;
    scd.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.Flags       = g_allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    if (FAILED(factory->CreateSwapChainForHwnd(g_dev.Get(), g_overlayHwnd, &scd, nullptr, nullptr, &g_swap))) {
        return false;
    }

    std::wstring shaderPath = GetExeDir() + L"\\shaders\\litescale.hlsl";
    if (!g_renderer.Init(g_dev.Get(), g_ctx.Get(), shaderPath)) return false;
    if (!g_capturer.InitDevice(g_dev.Get(), g_ctx.Get()))       return false;
    return true;
}

static void ResizeOverlayToMonitor(HWND target) {
    HMONITOR hMon = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(hMon, &mi);
    UINT w = (UINT)(mi.rcMonitor.right - mi.rcMonitor.left);
    UINT h = (UINT)(mi.rcMonitor.bottom - mi.rcMonitor.top);

    SetWindowPos(g_overlayHwnd, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    g_bbRtv.Reset();
    UINT swapFlags = g_allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    g_swap->ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, swapFlags);

    ComPtr<ID3D11Texture2D> bb;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&bb));
    g_dev->CreateRenderTargetView(bb.Get(), nullptr, &g_bbRtv);
}

static void StopScaling() {
    g_scalingActive = false;
    g_capturer.Stop();
    ShowWindow(g_overlayHwnd, SW_HIDE);
    if (g_cursorHidden) { ShowCursor(TRUE); g_cursorHidden = false; }
    g_targetHwnd = nullptr;
    UpdateTrayTooltip();
}

static void ToggleScaling() {
    if (g_scalingActive) {
        StopScaling();
        return;
    }

    HWND fg = GetForegroundWindow();
    if (!fg || fg == g_trayHwnd || fg == g_overlayHwnd) return;

    g_targetHwnd = fg;
    ResizeOverlayToMonitor(g_targetHwnd);

    if (!g_capturer.StartForWindow(g_targetHwnd, g_cfg.useWgc)) {
        // Fallback automatico para DXGI Desktop Duplication caso WGC falhe
        if (!g_cfg.useWgc || !g_capturer.StartForWindow(g_targetHwnd, false)) {
            StopScaling();
            return;
        }
    }

    if (g_cfg.hideCursorOnOverlay && !g_cursorHidden) {
        ShowCursor(FALSE);
        g_cursorHidden = true;
    }
    g_scalingActive = true;
    UpdateTrayTooltip();
}

static void ShowTrayMenu(HWND hwnd) {
    POINT pt{};
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_TOGGLE, g_scalingActive ? L"Desativar Upscaler" : L"Ativar na Janela Atual");
    AppendMenuW(menu, MF_STRING | (g_cfg.frameGen ? MF_CHECKED : 0), IDM_FRAMEGEN, L"Frame Generation (2x)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_cfg.pacingMode == 0 || g_cfg.targetFpsLock == 0 ? MF_CHECKED : 0), IDM_LOCK_OFF, L"Frame Pacing: Livre");
    AppendMenuW(menu, MF_STRING | (g_cfg.pacingMode != 0 && g_cfg.targetFpsLock == 30 ? MF_CHECKED : 0), IDM_LOCK_30, L"Chumbar FPS em 30 (33.33 ms)");
    AppendMenuW(menu, MF_STRING | (g_cfg.pacingMode != 0 && g_cfg.targetFpsLock == 60 ? MF_CHECKED : 0), IDM_LOCK_60, L"Chumbar FPS em 60 (16.67 ms)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_RELOAD, L"Recarregar config.ini");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_CFG, L"Abrir config.ini");
    AppendMenuW(menu, MF_STRING | (IsStartupEnabled() ? MF_CHECKED : 0), IDM_STARTUP, L"Iniciar com o Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Sair");

    SetForegroundWindow(hwnd);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
    case IDM_TOGGLE:   ToggleScaling(); break;
    case IDM_FRAMEGEN: g_cfg.frameGen = !g_cfg.frameGen; break;
    case IDM_LOCK_OFF: g_cfg.pacingMode = 0; g_cfg.targetFpsLock = 0; break;
    case IDM_LOCK_30:  g_cfg.pacingMode = 2; g_cfg.targetFpsLock = 30; break;
    case IDM_LOCK_60:  g_cfg.pacingMode = 2; g_cfg.targetFpsLock = 60; break;
    case IDM_RELOAD:
        UnregisterHotKey(hwnd, HOTKEY_TOGGLE_ID);
        LoadConfig();
        RegisterHotKey(hwnd, HOTKEY_TOGGLE_ID, g_cfg.hotkeyMods, g_cfg.hotkeyVk);
        UpdateTrayTooltip();
        break;
    case IDM_OPEN_CFG:
        ShellExecuteW(nullptr, L"open", GetConfigPath().c_str(), nullptr, nullptr, SW_SHOW);
        break;
    case IDM_STARTUP:
        SetStartupEnabled(!IsStartupEnabled());
        break;
    case IDM_EXIT:
        StopScaling();
        PostQuitMessage(0);
        break;
    }
}

static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_HOTKEY && wp == HOTKEY_TOGGLE_ID) {
        ToggleScaling();
        return 0;
    }
    if (msg == WM_TRAYICON && (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU)) {
        ShowTrayMenu(hwnd);
        return 0;
    }
    if (msg == WM_TRAYICON && LOWORD(lp) == WM_LBUTTONDBLCLK) {
        ToggleScaling();
        return 0;
    }
    if (msg == WM_DESTROY) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    // Evita multiplas instancias na bandeja
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Global\\LiteScaleWin_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    winrt::init_apartment(winrt::apartment_type::single_threaded);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    LoadConfig();
    if (g_cfg.runAtStartup && !IsStartupEnabled()) {
        SetStartupEnabled(true);
    }

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc   = TrayWndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"LiteScaleTrayHost";
    RegisterClassExW(&wc);
    g_trayHwnd = CreateWindowExW(0, wc.lpszClassName, L"LiteScaleWin", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);

    g_nid.cbSize           = sizeof(g_nid);
    g_nid.hWnd             = g_trayHwnd;
    g_nid.uID              = 1;
    g_nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon            = LoadIconW(nullptr, IDI_APPLICATION);
    swprintf_s(g_nid.szTip, L"LiteScaleWin — Em espera (Alt + Shift + S)");
    Shell_NotifyIconW(NIM_ADD, &g_nid);

    RegisterHotKey(g_trayHwnd, HOTKEY_TOGGLE_ID, g_cfg.hotkeyMods, g_cfg.hotkeyVk);

    if (!InitD3D11Overlay(hInst)) {
        MessageBoxW(nullptr, L"Falha ao inicializar D3D11 ou compilar shaders/litescale.hlsl.", L"LiteScaleWin", MB_ICONERROR);
        return 1;
    }

    // Loop principal: 0% GPU/CPU enquanto em espera na bandeja!
    timeBeginPeriod(1);
    HighPrecisionPacer pacer;
    auto lastRealFrame = std::chrono::steady_clock::now();
    bool synthPending  = false;
    MSG msg{};

    while (true) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto cleanup;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (!g_scalingActive) {
            WaitMessage(); // Zero uso de CPU quando desativado!
            pacer.Reset();
            continue;
        }

        if (g_cfg.autoStopOnFocusLost && g_targetHwnd && GetForegroundWindow() != g_targetHwnd) {
            StopScaling();
            continue;
        }

        RECT monRect{};
        GetClientRect(g_overlayHwnd, &monRect);
        UINT outW = (std::max)(1u, (UINT)(monRect.right - monRect.left));
        UINT outH = (std::max)(1u, (UINT)(monRect.bottom - monRect.top));

        auto cap = g_capturer.AcquireLatestFrame();
        if (cap.srv) {
            float crop[4]{};
            g_capturer.ComputeClientCropRect(crop, cap.width, cap.height);
            UINT clientW = (std::max)(160u, (UINT)((crop[2] - crop[0]) * cap.width));
            UINT clientH = (std::max)(90u,  (UINT)((crop[3] - crop[1]) * cap.height));

            g_renderer.EnsureTargets(clientW, clientH, outW, outH);

            if (cap.isNew) {
                g_renderer.PushNewCapturedFrame(cap.srv.Get(), crop, g_cfg);
                lastRealFrame = std::chrono::steady_clock::now();
                synthPending = g_cfg.frameGen && g_renderer.HasHistory();

                const UINT presentFlags = g_allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0;
                // Frame Gen 2x: envia quadro interpolado (t = 0.5) com pacing exato
                if (synthPending) {
                    g_renderer.RenderToBackBuffer(g_bbRtv.Get(), g_cfg, true, 0.5f);
                    pacer.WaitForNextFrame(g_cfg.targetFpsLock, g_cfg.pacingMode);
                    g_swap->Present(0, presentFlags);
                } else {
                    g_renderer.RenderToBackBuffer(g_bbRtv.Get(), g_cfg, false, 1.0f);
                    pacer.WaitForNextFrame(g_cfg.targetFpsLock, g_cfg.pacingMode);
                    g_swap->Present(0, presentFlags);
                }
            } else if (synthPending) {
                // Calcula metade exata do ciclo do frame travado (ex: 16.67ms p/ 60fps ou 33.33ms p/ 30fps)
                const int midDelayMs = (g_cfg.pacingMode != 0 && g_cfg.targetFpsLock > 0)
                    ? (1000 / (std::max)(1, g_cfg.targetFpsLock))
                    : (500 / (std::max)(1, g_cfg.baseFpsHint));
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - lastRealFrame).count();
                if (elapsedMs >= midDelayMs - 2) {
                    synthPending = false;
                    g_renderer.RenderToBackBuffer(g_bbRtv.Get(), g_cfg, false, 1.0f);
                    pacer.WaitForNextFrame(g_cfg.targetFpsLock, g_cfg.pacingMode);
                    g_swap->Present(0, g_allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
                } else {
                    Sleep(1);
                }
            } else {
                Sleep(1);
            }
        } else {
            Sleep(2);
        }
    }

cleanup:
    timeEndPeriod(1);
    StopScaling();
    UnregisterHotKey(g_trayHwnd, HOTKEY_TOGGLE_ID);
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    if (mutex) CloseHandle(mutex);
    return 0;
}
