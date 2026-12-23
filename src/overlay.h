#pragma once
// DX11 + ImGui 透過オーバーレイ (チートPC側で描画 → Fuser経由 or 2ndモニタ)
// imgui-1.90.5 をリンク (imgui.cpp, imgui_draw.cpp, imgui_tables.cpp,
// imgui_widgets.cpp, backends/imgui_impl_win32.cpp, imgui_impl_dx11.cpp)
#include <Windows.h>
#include <functional>
#include <d3d11.h>
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

class Overlay {
public:
    HWND hwnd = nullptr;
private:
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* swap = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    int w, h;
public:
    float clearR = 0, clearG = 0, clearB = 0;  // fuserキーイング色 (診断用に変更可)

    static LRESULT WINAPI WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
        if (ImGui_ImplWin32_WndProcHandler(h, m, wp, lp)) return true;
        if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
        return DefWindowProc(h, m, wp, lp);
    }
public:
    bool Create(int width, int height, const char* title = "ov",
                int x = 0, int y = 0) {
        w = width; h = height;
        WNDCLASSEXA wc{ sizeof(wc), CS_CLASSDC, WndProc, 0, 0,
                        GetModuleHandle(nullptr), nullptr, nullptr, nullptr,
                        nullptr, title, nullptr };
        RegisterClassExA(&wc);
        // Fuser用: 透過なし不透明フルスクリーン。背景は真っ黒で、fuserが黒を
        // キーアウトしてゲーム映像に合成する (デスクトップ透過だと壁紙がHDMIに出て破綻)
        hwnd = CreateWindowExA(WS_EX_TOPMOST,
                               title, "", WS_POPUP, x, y, w, h,
                               nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd) return false;

        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 2;
        sd.BufferDesc = { (UINT)w, (UINT)h, {60, 1}, DXGI_FORMAT_R8G8B8A8_UNORM };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc = { 1, 0 };
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE,
                   nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                   &sd, &swap, &dev, nullptr, &ctx))) return false;

        ID3D11Texture2D* bb = nullptr;
        swap->GetBuffer(0, IID_PPV_ARGS(&bb));
        dev->CreateRenderTargetView(bb, nullptr, &rtv);
        bb->Release();

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        // フォント: 解像度比例サイズ (1080p=18px, 1440p=24px)。読めなければデフォルト1.5倍
        {
            ImGuiIO& io = ImGui::GetIO();
            float fontPx = (float)h / 60.f;
            if (fontPx < 16.f) fontPx = 16.f;
            ImFont* f = io.Fonts->AddFontFromFileTTF(
                "C:\\Windows\\Fonts\\arial.ttf", fontPx);
            if (!f) {
                io.Fonts->AddFontDefault();
                io.FontGlobalScale = fontPx / 13.f;
            } else {
                // CJKをマージ — 日本語プレイヤー名の表示用
                ImFontConfig fc;
                fc.MergeMode = true; fc.FontNo = 0;
                const ImWchar* jp = io.Fonts->GetGlyphRangesJapanese();
                ImFont* f2 = io.Fonts->AddFontFromFileTTF(
                    "C:\\Windows\\Fonts\\msgothic.ttc", fontPx, &fc, jp);
                if (!f2)
                    io.Fonts->AddFontFromFileTTF(
                        "C:\\Windows\\Fonts\\meiryo.ttc", fontPx, &fc, jp);
            }
        }
        ImGui_ImplWin32_Init(hwnd);
        ImGui_ImplDX11_Init(dev, ctx);
        ShowWindow(hwnd, SW_SHOW);
        return true;
    }

    // draw コールバック内で ImGui::GetBackgroundDrawList() に描く
    bool Frame(const std::function<void()>& draw) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            if (msg.message == WM_QUIT) return false;
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        draw();
        ImGui::Render();
        // 不透明のキーイング色 (alpha=1): fuserがこの色を抜いてゲーム映像に合成
        const float clear[4] = { clearR, clearG, clearB, 1 };
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->ClearRenderTargetView(rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        swap->Present(0, 0);   // vsync無効 — ESPフレームレート無制限 (最小遅延)
        return true;
    }

    void Shutdown() {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        if (rtv) rtv->Release();
        if (swap) swap->Release();
        if (ctx) ctx->Release();
        if (dev) dev->Release();
        if (hwnd) DestroyWindow(hwnd);
    }
};
