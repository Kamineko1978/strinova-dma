#pragma once
// kmbox B Pro / Makcu / Ferrum One シリアル入力
// Ferrumも km.move(x,y) / km.left(1) 等の同一プロトコルを受理 (Software API)
// 配線: チートPC --USB--> device --USB--> ゲームPC (本物のHIDマウスとして見える)
#include <Windows.h>
#include <cstdio>
#include <cstring>
#include <mutex>

class KMBox {
    HANDLE port = INVALID_HANDLE_VALUE;
    std::mutex mtx_;   // QueryButton↔Moveのシリアル混線防止

    void Send(const char* cmd) {
        DWORD w = 0;
        WriteFile(port, cmd, (DWORD)strlen(cmd), &w, nullptr);
    }
    void SendLocked(const char* cmd) {
        std::lock_guard<std::mutex> lk(mtx_);
        Send(cmd);
    }
public:
    bool Open(const char* com = "COM3", DWORD baud = 115200) {
        // GENERIC_READ必須: Ferrum/kmboxのボタン状態クエリを受信するため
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
        // クエリ応答用タイムアウト: 30msで打ち切り
        COMMTIMEOUTS to{};
        to.ReadIntervalTimeout         = 10;
        to.ReadTotalTimeoutConstant    = 30;
        to.ReadTotalTimeoutMultiplier  = 0;
        SetCommTimeouts(port, &to);
        return true;
    }
    bool IsOpen() const { return port != INVALID_HANDLE_VALUE; }

    // Ferrum: エコー+">>> "プロンプトを無効化 (応答パースしやすくする)
    // kmbox系では未対応なら無視される (km.* の未知コマンドは黙殺仕様)
    void EchoOff() {
        Send("km.echo(0)\r\n");
        Sleep(50);
        PurgeComm(port, PURGE_RXCLEAR);
    }

    // 実ボタン状態クエリ: "left"/"right"/"middle"/"side1"/"side2"
    // 応答 "0\r\n"/"1\r\n"。失敗時 false 扱い。
    bool QueryButton(const char* btn) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!IsOpen()) return false;
        char c[32], r[64] = { 0 };
        snprintf(c, sizeof(c), "km.%s()\n", btn);
        PurgeComm(port, PURGE_RXCLEAR);
        Send(c);
        DWORD n = 0;
        if (!ReadFile(port, r, sizeof(r) - 1, &n, nullptr) || n == 0) return false;
        // 応答の「最後の 0/1 文字」を見る: エコー "km.side1()" 内の '1' で誤検出するのを防ぐ
        for (int i = (int)n - 1; i >= 0; i--) {
            if (r[i] == '1') return true;
            if (r[i] == '0') return false;
        }
        return false;
    }

    // 相対移動
    void Move(int x, int y) {
        char c[64];
        snprintf(c, sizeof(c), "km.move(%d,%d)\r\n", x, y);
        SendLocked(c);
    }
    void LeftDown()  { SendLocked("km.left(1)\r\n"); }
    void LeftUp()    { SendLocked("km.left(0)\r\n"); }
    void RightDown() { SendLocked("km.right(1)\r\n"); }
    void RightUp()   { SendLocked("km.right(0)\r\n"); }
    void Click()     { LeftDown(); Sleep(35); LeftUp(); }
};
