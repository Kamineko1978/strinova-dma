#pragma once
// Ferrum Mouse Proxy — docs.xferrum.dev Software API
// ユーザーのマウス入力を125usスロット単位で傍受し、エイム補正を
// 分散注入して書き戻す。km.move(x,y) の連打と違い、1レポートあたり
// 数count以下の連続微小補正になるので ControlRotation直書きと同等の
// 滑らかさが出る。
//   配線: マウス --USB--> Ferrum --USB--> ゲームPC
//         チートPC --USB(COM)--> Ferrum App仮想ポート
// 注意: proxy稼働中は km.move 等の他マウスAPIは無効化される。
//       ボタンクエリ(km.left()等)・キーボードAPIは影響を受けない。
#include <Windows.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <atomic>
#include <thread>
#include <vector>
#include <functional>

class FerrumProxy {
public:
    struct Frame { int x, y, scroll, buttons; };

private:
    HANDLE port = INVALID_HANDLE_VALUE;
    std::mutex mtx_;
    float remX = 0.f, remY = 0.f;   // 分散注入の端数蓄積
    int   window_ = 128;          // proxy window (microframes)
    // 専用pumpスレッド化: aimスレッドはAccumulate(atomic)するだけで
    // シリアルRTTにブロックされない。fetch+modify同期呼出だと
    // RTT(10ms級)が8ms emitを直列化して注入がロスト→ガクつき。
    std::atomic<int>  pendX_{0}, pendY_{0}, pendBtn_{-1};
    std::atomic<bool> pumpRun_{false};
    std::thread       pumpTh_;

    void SendRaw(const char* cmd) {
        DWORD w = 0;
        WriteFile(port, cmd, (DWORD)strlen(cmd), &w, nullptr);
    }

    // ']' が来るかタイムアウトまで応答を読む
    int ReadUntil(char* buf, int cap, char term, int timeoutMs) {
        int n = 0;
        uint64_t dead = GetTickCount64() + timeoutMs;
        while (n < cap - 1 && GetTickCount64() < dead) {
            DWORD r = 0;
            if (ReadFile(port, buf + n, 1, &r, nullptr) && r == 1) {
                if (buf[n] == term) { n++; break; }
                n++;
            }
        }
        buf[n] = 0;
        return n;
    }

public:
    bool Open(const char* com, DWORD baud = 115200) {
        port = CreateFileA(com, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, 0, nullptr);
        if (port == INVALID_HANDLE_VALUE) return false;
        DCB dcb{};
        dcb.DCBlength = sizeof(dcb);
        GetCommState(port, &dcb);
        dcb.BaudRate = baud;
        dcb.ByteSize = 8;
        dcb.Parity   = NOPARITY;
        dcb.StopBits = ONESTOPBIT;
        SetCommState(port, &dcb);
        COMMTIMEOUTS to{};
        to.ReadIntervalTimeout        = 5;
        to.ReadTotalTimeoutConstant   = 10;
        to.ReadTotalTimeoutMultiplier = 0;
        SetCommTimeouts(port, &to);
        return true;
    }
    bool IsOpen() const { return port != INVALID_HANDLE_VALUE; }
    void Close() {
        if (IsOpen()) { Stop(); CloseHandle(port); }
        port = INVALID_HANDLE_VALUE;
    }

    // proxy開始: echo off → mouse_proxy.start(window)。window=3~240 microframes
    bool Start(int window = 128) {
        if (!IsOpen()) return false;
        window_ = window;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            SendRaw("km.echo(0)\r\n");
            Sleep(50);
            PurgeComm(port, PURGE_RXCLEAR);
            char c[64];
            snprintf(c, sizeof(c), "mouse_proxy.start(%d)\r\n", window);
            SendRaw(c);
            remX = remY = 0.f;
        }
        // 専用pumpスレッド開始 — fetch→modifyをaimループから分離
        pumpRun_ = true;
        pumpTh_ = std::thread(&FerrumProxy::PumpLoop, this);
        return true;
    }

    void Stop() {
        pumpRun_ = false;
        if (pumpTh_.joinable()) pumpTh_.join();
        if (!IsOpen()) return;
        std::lock_guard<std::mutex> lk(mtx_);
        SendRaw("mouse_proxy.stop()\r\n");
    }

    // ---- 非ブロッキング注入 API (aimスレッドから呼ぶ) ----
    // 積算だけして即return。pumpスレッドが次fetchで分散注入する。
    void Accumulate(int dx, int dy) { pendX_ += dx; pendY_ += dy; }

    // proxy稼働中は km.left() 等のマウスAPIが無効なので、
    // クリックはフレームのbuttonsビット(bit0=Left)で注入する。
    // pendBtn_経由でpumpスレッドが次バッチに反映 (非ブロッキング)
    void ClickDown() { pendBtn_ = 1; }
    void ClickUp()   { pendBtn_ = 0; }
    void Click() {
        pendBtn_ = 1;
        std::thread([this] { Sleep(35); pendBtn_ = 0; }).detach();
    }

private:
    void PumpLoop() {
        while (pumpRun_.load()) {
            int dx = pendX_.exchange(0);
            int dy = pendY_.exchange(0);
            int btn = pendBtn_.exchange(-1);
            bool ok = Pump([&](std::vector<Frame>& frames) {
                int cnt = (int)frames.size();
                if (cnt <= 0) return;
                // dx,dyをNスロットへ均等分散 (ユーザ入力はそのまま保持)
                float ax = (float)dx / cnt, ay = (float)dy / cnt;
                for (auto& f : frames) {
                    remX += ax; remY += ay;
                    int ix = (int)remX, iy = (int)remY;
                    remX -= (float)ix; remY -= (float)iy;
                    f.x += ix; f.y += iy;
                    if (btn >= 0) {
                        if (btn) f.buttons |= 1; else f.buttons &= ~1;
                    }
                }
            });
            // 失敗時は積算分を戻す — 捨てるとfetch失敗の度にaim移動が蒸発してガクつく
            if (!ok) {
                if (dx) pendX_.fetch_add(dx);
                if (dy) pendY_.fetch_add(dy);
                if (btn >= 0) pendBtn_ = btn;
                // 暴走防止: 溜まりすぎたら丸ごと捨てる (長時間失敗で1万count溜まると復帰時に吹っ飛ぶ)
                if (pendX_ > 2000 || pendX_ < -2000) pendX_ = 0;
                if (pendY_ > 2000 || pendY_ < -2000) pendY_ = 0;
            }
            Sleep(3);
        }
    }

    // fetch → 加工 → modify の共通部分。
    // edit(frames) にスロット改変を渡す。戻り値=modify送信したか。
    bool Pump(const std::function<void(std::vector<Frame>&)>& edit) {
        if (!IsOpen()) return false;
        std::lock_guard<std::mutex> lk(mtx_);

        // ---- fetch ----
        PurgeComm(port, PURGE_RXCLEAR);
        SendRaw("mouse_proxy.fetch()\r\n");
        static char buf[16384];
        int n = ReadUntil(buf, sizeof(buf), ']', 15);
        if (n <= 0) { RetryStart(); return false; }

        // レスポンス内の '[' 以降をパース: [ (x,y,s,b), (x,y,s,b), ... ]
        std::vector<Frame> frames;
        const char* p = strchr(buf, '[');
        if (!p) { RetryStart(); return false; }
        p++;
        while (*p && *p != ']') {
            if (*p == '(') {
                Frame f{};
                if (sscanf(p, "(%d,%d,%d,%d)", &f.x, &f.y, &f.scroll, &f.buttons) == 4)
                    frames.push_back(f);
            }
            p++;
        }
        if (frames.empty()) { RetryStart(); return false; }
        emptyFetches_ = 0;

        if (edit) edit(frames);

        // ---- modify ----
        static char out[32768];
        int o = 0;
        o += snprintf(out + o, sizeof(out) - o, "mouse_proxy.modify([");
        for (size_t i = 0; i < frames.size() && o < (int)sizeof(out) - 64; i++) {
            auto& f = frames[i];
            o += snprintf(out + o, sizeof(out) - o, "%s(%d,%d,%d,%d)",
                          i ? "," : "", f.x, f.y, f.scroll, f.buttons);
        }
        o += snprintf(out + o, sizeof(out) - o, "])\r\n");
        SendRaw(out);
        return true;
    }

private:
    // proxy startはマウスが一度入力を送るまで無視される (docs参照)。
    // fetchが空/失敗し続けたら定期的にstartを再送する。
    int emptyFetches_ = 0;
    void RetryStart() {
        if (++emptyFetches_ >= 40) {   // ~0.6s毎にリトライ
            emptyFetches_ = 0;
            char c[64];
            snprintf(c, sizeof(c), "mouse_proxy.start(%d)\r\n", window_);
            SendRaw(c);
        }
    }
};
