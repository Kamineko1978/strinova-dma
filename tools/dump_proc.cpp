// dump_proc — 実行中プロセスのメモリをDMA経由で全リージョン吸い出す
// チートPC上で実行。ゲームPC側には何も影響しない。
//
// 使い方: dump_proc.exe Strinova-Win64-Shipping.exe out\
//   出力:
//     full.bin      全リージョン連結ダンプ (解析はこれだけ見ればいい)
//     regions.csv   va,size,fileoffset,protection,type,name  → fileoffset→VA変換用
//     r_*.bin       リージョン毎の個別ファイルも残す
//   引数:
//     -img   モジュールイメージのみ (高速 ~130MB)
//     -rw    RW系リージョンのみ (executable含まず、data中心)
//   ※ ゲームはマッチ中 or 練習場に入った状態で実行 (オブジェクトが生きてる状態)
#include <Windows.h>
#include <cstdio>
#include <cstdint>
#include <cstdarg>
#include <cstring>
#include <string>
#include <vector>
#include "..\src\sal_stub.h"
#include "vmmdll.h"

static std::string outdir;
static FILE* g_logFile = nullptr;
static FILE* g_full  = nullptr;   // full.bin
static uint64_t g_fullOff = 0;
static uint64_t g_totalRead = 0, g_totalZero = 0;

static void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (g_logFile) {
        va_start(ap, fmt);
        vfprintf(g_logFile, fmt, ap);
        va_end(ap);
        fflush(g_logFile);
    }
}

static const char* protName(DWORD p) {
    switch (p) {
        case 0: return "--";  case 1: return "R-";  case 2: return "RW";
        case 3: return "RC";  case 4: return "X-";  case 5: return "RX";
        case 6: return "RWX"; case 7: return "RWC"; default: return "??";
    }
}

// 1リージョン読み出し → 個別bin + full.bin に追記。読めないページはゼロ埋め。
static uint64_t DumpRegion(VMM_HANDLE h, DWORD pid, uint64_t va, uint64_t size) {
    char path[512];
    snprintf(path, sizeof(path), "%s\\r_%llx.bin", outdir.c_str(), va);
    FILE* f = fopen(path, "wb");

    uint64_t fileStart = g_fullOff;
    const DWORD CHUNK = 0x100000;   // 1MB
    std::vector<BYTE> buf(CHUNK);
    for (uint64_t off = 0; off < size; off += CHUNK) {
        DWORD want = (DWORD)((size - off < CHUNK) ? (size - off) : CHUNK);
        DWORD got = 0;
        VMMDLL_MemReadEx(h, pid, va + off, buf.data(), want, &got, 0);
        if (got < want) {
            // 失敗した分を4KBページ単位でリトライ (guard page混在を吸収)
            uint64_t done = got;
            while (done < want) {
                DWORD pg = 0;
                DWORD w = (DWORD)((want - done < 0x1000) ? (want - done) : 0x1000);
                VMMDLL_MemReadEx(h, pid, va + off + done,
                                 buf.data() + done, w, &pg, 0);
                if (pg < w) {
                    memset(buf.data() + done + pg, 0, w - pg);
                    g_totalZero += w - pg;
                }
                done += w;
            }
            got = want;
        }
        g_totalRead += got;
        if (f) fwrite(buf.data(), 1, got, f);
        if (g_full) { fwrite(buf.data(), 1, got, g_full); g_fullOff += got; }
    }
    if (f) fclose(f);
    return fileStart;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("usage: dump_proc.exe <process.exe> [outdir] [-img|-rw]\n");
        printf("  default : dump ALL committed readable regions (slow, GBs)\n");
        printf("  -img    : only the module image (~130MB, fast)\n");
        printf("  -rw     : only data regions (skip image/executable)\n");
        return 1;
    }
    const char* proc = argv[1];
    outdir = argc > 2 ? argv[2] : "out";
    bool onlyImg = false, onlyRw = false;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-img")) onlyImg = true;
        if (!strcmp(argv[i], "-rw"))  onlyRw = true;
    }
    CreateDirectoryA(outdir.c_str(), nullptr);
    g_logFile = fopen("dump_proc.log", "a");

    char fullpath[512];
    snprintf(fullpath, sizeof(fullpath), "%s\\full.bin", outdir.c_str());
    g_full = fopen(fullpath, "wb");

    const char* args[] = { "", "-device", "fpga", "-norefresh" };
    VMM_HANDLE h = VMMDLL_Initialize(4, args);
    if (!h) { Log("[!] VMMDLL init failed - check FPGA usb/driver\n"); return 1; }

    DWORD pid = 0;
    if (!VMMDLL_PidGetFromName(h, (LPSTR)proc, &pid)) {
        Log("[!] process not found: %s (is game running?)\n", proc);
        return 1;
    }
    uint64_t base = VMMDLL_ProcessGetModuleBaseU(h, pid, (LPSTR)proc);
    Log("[+] pid=%lu base=0x%llx\n", pid, base);

    // ---- 基準ポインタを併記 (オフライン解析の検証用) ----
    uint64_t world = 0;
    {
        uint64_t gw = 0;
        VMMDLL_MemReadEx(h, pid, base + 0x6FDB6D8, (PBYTE)&gw, 8, nullptr, 0);
        world = gw;
        Log("[+] GWorld ptr=0x%llx\n", world);
    }

    // ---- メモリマップ取得 (VAD) ----
    PVMMDLL_MAP_VAD pMap = nullptr;
    if (!VMMDLL_Map_GetVadU(h, pid, TRUE, &pMap)) {
        Log("[!] memory map failed\n");
        return 1;
    }

    char csvpath[512];
    snprintf(csvpath, sizeof(csvpath), "%s\\regions.csv", outdir.c_str());
    FILE* csv = fopen(csvpath, "w");
    fprintf(csv, "va,size,fileoffset,protection,type,flags,name\n");
    fprintf(csv, "# base=0x%llx pid=%lu world=0x%llx\n", base, pid, world);

    // モジュールイメージ範囲推定
    uint64_t modEnd = base;
    for (DWORD i = 0; i < pMap->cMap; i++) {
        auto& e = pMap->pMap[i];
        if (e.fImage && e.vaStart >= base && e.vaStart < base + 0x20000000)
            modEnd = e.vaEnd + 1;
    }
    Log("[*] module range 0x%llx - 0x%llx (%.1f MB)\n",
        base, modEnd, (modEnd - base) / 1048576.0);
    Log("[*] %u regions total\n", pMap->cMap);

    uint64_t total = 0;
    for (DWORD i = 0; i < pMap->cMap; i++) {
        auto& e = pMap->pMap[i];
        uint64_t va = e.vaStart;
        uint64_t size = e.vaEnd - e.vaStart + 1;
        if (!va || !size) continue;
        if (size > 0x40000000) continue;            // 1GB超スキップ
        if (e.Protection == 0) continue;             // NOACCESS
        if (onlyImg && (va < base || va >= modEnd)) continue;
        if (onlyRw && e.fImage) continue;

        const char* type = e.fImage ? "image" : e.fStack ? "stack"
                          : e.fHeap ? "heap" : e.fPrivateMemory ? "private" : "mapped";
        uint64_t foff = DumpRegion(h, pid, va, size);
        Log("  [%3u] 0x%012llx %8.1fMB %-3s %-7s %s\n", i, va,
            size / 1048576.0, protName(e.Protection), type,
            e.uszText ? e.uszText : "");
        fprintf(csv, "0x%llx,0x%llx,0x%llx,%s,%s,%s%s%s,%s\n",
                va, size, foff, protName(e.Protection), type,
                e.fImage ? "img" : "", e.fStack ? "stack" : "",
                e.fHeap ? "heap" : "", e.uszText ? e.uszText : "");
        total += size;
    }
    fclose(csv);
    if (g_full) fclose(g_full);
    Log("[+] dumped %.1f MB (%llu pages zero-filled) -> %s\n",
        total / 1048576.0, g_totalZero / 4096, outdir.c_str());
    Log("[+] index: regions.csv (va <-> fileoffset)  file: full.bin\n");
    Log("[+] offline scan: python tools/scan_ue4.py %s\\full.bin --map %s\\regions.csv\n",
        outdir.c_str(), outdir.c_str());
    if (g_logFile) fclose(g_logFile);

    VMMDLL_MemFree((PBYTE)pMap);
    VMMDLL_Close(h);
    return 0;
}
