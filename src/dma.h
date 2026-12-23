#pragma once
// MemProcFS (vmm.dll) ラッパ — FPGA DMA経由でゲームPCのメモリを読む
// 必要: MemProcFS 配布物 (vmm.dll / leechcore.dll / FTD3XX.dll / vmm.lib / vmmdll.h)
//       https://github.com/ufrisk/MemProcFS
#include <Windows.h>
#include <cstdint>
#include <vector>
#include "sal_stub.h"
#include "vmmdll.h"

class DMA {
public:
    VMM_HANDLE h = nullptr;
    DWORD    pid  = 0;
    uint64_t base = 0;

    bool Init(const char* processName) {
        const char* args[] = {
            "",
            "-device", "fpga",   // USB3 PCIe DMAカード
            "-norefresh"
        };
        h = VMMDLL_Initialize(4, args);
        if (!h) return false;
        if (!VMMDLL_PidGetFromName(h, (LPSTR)processName, &pid)) return false;
        base = VMMDLL_ProcessGetModuleBaseU(h, pid, (LPSTR)processName);
        return base != 0;
    }

    void Close() { if (h) VMMDLL_Close(h); h = nullptr; }

    bool Read(uint64_t addr, void* out, size_t sz) {
        DWORD r = 0;
        return VMMDLL_MemReadEx(h, pid, addr, (PBYTE)out, (DWORD)sz, &r,
                                VMMDLL_FLAG_NOCACHE) && r == sz;
    }

    template<typename T> T Read(uint64_t addr) {
        T v{};
        Read(addr, &v, sizeof(T));
        return v;
    }

    bool Write(uint64_t addr, const void* in, size_t sz) {
        return VMMDLL_MemWrite(h, pid, addr, (PBYTE)in, (DWORD)sz) == sz;
    }
    template<typename T> bool Write(uint64_t addr, const T& v) {
        return Write(addr, &v, sizeof(T));
    }

    template<typename T> std::vector<T> ReadArray(uint64_t addr, size_t count) {
        std::vector<T> v(count);
        if (count) Read(addr, v.data(), count * sizeof(T));
        return v;
    }

    // ---- Scatter (バッチ読み: エンティティ列挙を数倍速くする) ----
    VMMDLL_SCATTER_HANDLE ScatterBegin() {
        return VMMDLL_Scatter_Initialize(h, pid, VMMDLL_FLAG_NOCACHE);
    }
    static void ScatterAdd(VMMDLL_SCATTER_HANDLE s, uint64_t addr, void* buf, DWORD sz) {
        VMMDLL_Scatter_PrepareEx(s, addr, sz, (PBYTE)buf, nullptr);
    }
    static void ScatterExec(VMMDLL_SCATTER_HANDLE s) { VMMDLL_Scatter_Execute(s); }
    static void ScatterEnd(VMMDLL_SCATTER_HANDLE s)  { VMMDLL_Scatter_CloseHandle(s); }
};
