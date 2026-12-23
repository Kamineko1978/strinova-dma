// extract_all — 全オフセット自動抽出 (プレイヤー間相互検証)
// 原理: 真の構造オフセットは全員で同じ位置に出る。ノイズはバラける。
// 実行: マッチ/射撃場の中で起動。出力: console + extract_all.log
#include <cstdio>
#include <cstdarg>
#include <ctime>
#include <cmath>
#include <cstring>
#include <vector>
#include <string>
#include <map>
#include <set>
#include <algorithm>
#include <array>
#include <unordered_map>
#include "..\src\dma.h"
#include "..\src\math.h"
#include "..\src\offsets.h"

static DMA dma;
static FILE* g_logFile = nullptr;
struct Hdr { uint64_t p; uint32_t c, m; };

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

static bool ok(uint64_t p) { return p > 0x10000 && p < 0x800000000000; }

// ---- FName decode (FNamePool @ GNames) — 全スキャンで共用 ----
static uint64_t g_namePool = 0;
static std::map<uint32_t, uint64_t> g_shards;   // chunk -> shard base (キャッシュ)
static bool DecFName(uint32_t idx, char* out, int outsz) {
    if (!g_namePool) return false;
    uint32_t chunk = idx >> 16;
    uint32_t offs  = idx & 0xFFFF;
    if (chunk > 4096) return false;
    uint64_t shard;
    auto it = g_shards.find(chunk);
    if (it != g_shards.end()) shard = it->second;
    else {
        shard = dma.Read<uint64_t>(g_namePool + 0x10 + chunk * 8);
        g_shards[chunk] = shard;
    }
    if (!ok(shard)) return false;
    uint64_t entry = shard + offs * 2;
    uint16_t hdr = dma.Read<uint16_t>(entry);
    int len = hdr >> 6;
    bool wide = (hdr & 1) != 0;
    if (len < 1 || len > 120) return false;
    if (wide) {
        std::vector<wchar_t> wb(len + 1, 0);
        if (!dma.Read(entry + 2, wb.data(), len * 2)) return false;
        int i = 0;
        for (; i < len && i < outsz - 1; i++)
            out[i] = wb[i] < 0x7F ? (char)wb[i] : '?';
        out[i] = 0;
    } else {
        int n = len < outsz - 1 ? len : outsz - 1;
        if (!dma.Read(entry + 2, out, n)) return false;
        out[n] = 0;
    }
    // 印刷可能ASCII率
    int ascii = 0, total = 0;
    for (char* c = out; *c; c++) { total++; if (*c >= 0x20 && *c < 0x7F) ascii++; }
    return total > 0 && ascii * 100 / total > 85;
}

// UObject → class名
static bool ClassName(uint64_t obj, char* out, int outsz) {
    if (!ok(obj)) return false;
    uint64_t cls = dma.Read<uint64_t>(obj + 0x10);
    if (!ok(cls)) return false;
    uint32_t fidx = dma.Read<uint32_t>(cls + 0x18);
    return DecFName(fidx, out, outsz);
}

// UObject → 自身のFName
static bool SelfName(uint64_t obj, char* out, int outsz) {
    if (!ok(obj)) return false;
    uint32_t fidx = dma.Read<uint32_t>(obj + 0x18);
    return DecFName(fidx, out, outsz);
}

// UTF-16 → UTF-8変換 (最小限)
static void WToUtf8(const wchar_t* w, int wlen, char* out, int outsz) {
    int o = 0;
    for (int i = 0; i < wlen && o < outsz - 4; i++) {
        uint32_t c = w[i];
        if (c < 0x80)        out[o++] = (char)c;
        else if (c < 0x800)  { out[o++] = (char)(0xC0 | (c >> 6));
                               out[o++] = (char)(0x80 | (c & 0x3F)); }
        else                 { out[o++] = (char)(0xE0 | (c >> 12));
                               out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
                               out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[o] = 0;
}

// FString(ps+off)をUTF-8で読む。失敗時 false
static bool ReadFString(uint64_t addr, char* out, int outsz) {
    uint64_t ptr = dma.Read<uint64_t>(addr);
    int32_t  len = dma.Read<int32_t>(addr + 8);
    if (!ok(ptr) || len < 1 || len > 64) return false;
    std::vector<wchar_t> wb(len + 1, 0);
    if (!dma.Read(ptr, wb.data(), len * 2)) return false;
    WToUtf8(wb.data(), len - 1, out, outsz);
    return true;
}

// vec3候補: 連続3floatが全て有限でref近傍
static bool vecNear(const float* f, const FVector& ref, float maxd, float* outD) {
    if (!std::isfinite(f[0]) || !std::isfinite(f[1]) || !std::isfinite(f[2])) return false;
    float dx = f[0]-ref.x, dy = f[1]-ref.y, dz = f[2]-ref.z;
    float d = sqrtf(dx*dx+dy*dy+dz*dz);
    if (d > maxd) return false;
    *outD = d;
    return true;
}

struct ScanTarget {
    const char* name;
    uint64_t    pawnField;   // pawn+この値 → オブジェクトptr (0ならrootと同じ意味で直値)
    float       refZ;        // 参照Zオフセット (pos+refZ が期待位置)
    float       maxd;
};

int main(int argc, char** argv) {
    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        printf("usage: extract_all.exe [your-in-game-name]\n");
        printf("  name: searches memory for it -> reveals name field offset\n");
        return 0;
    }
    g_logFile = fopen("extract_all.log", "a");
    if (g_logFile) { time_t t = time(nullptr); fprintf(g_logFile, "\n===== %s", ctime(&t)); }

    if (!dma.Init("Strinova-Win64-Shipping.exe")) {
        Log("[!] attach failed - check FPGA usb/driver and game running\n");
        return 1;
    }
    Log("[+] pid=%lu base=0x%llx\n", dma.pid, dma.base);

    // ---- world chain ----
    uint64_t world = dma.Read<uint64_t>(dma.base + Off::GWorld);
    if (!ok(world)) { Log("[!] GWorld stale\n"); return 1; }
    uint64_t gs  = dma.Read<uint64_t>(world + Off::W_GameState);
    uint64_t gi  = dma.Read<uint64_t>(world + Off::W_GameInstance);
    uint64_t lpArr = dma.Read<uint64_t>(gi + Off::GI_LocalPlayers);
    uint64_t pc    = dma.Read<uint64_t>(dma.Read<uint64_t>(lpArr) + Off::LP_Controller);
    uint64_t myPawn = dma.Read<uint64_t>(pc + Off::PC_AckPawn);
    uint64_t cam   = dma.Read<uint64_t>(pc + Off::PC_CameraManager);

    auto arr = dma.Read<Hdr>(gs + Off::GS_PlayerArray);
    Log("PlayerArray count=%u ptr=0x%llx\n", arr.c, (unsigned long long)arr.p);
    if (!arr.p || !arr.c || arr.c > 64) return 1;
    auto pss = dma.ReadArray<uint64_t>(arr.p, arr.c);

    // ---- 全員の pawn/root/pos 取得 ----
    struct P { uint64_t ps, pawn, root, mesh; FVector pos; };
    std::vector<P> pl;
    for (auto ps : pss) {
        P p{};
        p.ps   = ps;
        p.pawn = dma.Read<uint64_t>(ps + Off::PS_PawnPrivate);
        if (!ok(p.pawn)) continue;
        p.root = dma.Read<uint64_t>(p.pawn + Off::A_RootComponent);
        p.mesh = dma.Read<uint64_t>(p.pawn + Off::AC_Mesh);
        if (ok(p.root)) p.pos = dma.Read<FVector>(p.root + Off::SC_RelativeLocation);
        pl.push_back(p);
    }
    Log("players=%zu  myPawn=0x%llx\n", pl.size(), (unsigned long long)myPawn);
    for (auto& p : pl)
        Log("  pawn=0x%llx pos=(%.0f,%.0f,%.0f)%s\n",
            (unsigned long long)p.pawn, p.pos.x, p.pos.y, p.pos.z,
            p.pawn == myPawn ? "  <- ME" : "");

    // ============================================================
    //  A. ワールド座標vec3スキャン (全員で相互検証)
    // ============================================================
    ScanTarget tgts[] = {
        { "root",      Off::A_RootComponent,   0.f,   50.f  },
        { "mesh",      Off::AC_Mesh,           0.f,   80.f  },
        { "spineComp", Off::CY_SpineBoneComp,  120.f, 160.f },
        { "rootBone",  Off::CY_RootBoneComp,   120.f, 160.f },
        { "upperBody", Off::CY_UpperBodyComp,  130.f, 160.f },
        { "headComp",  Off::CY_BigHeadBoneComp,160.f, 130.f },
    };

    for (auto& t : tgts) {
        Log("\n== %s (pawn+0x%llx, ref=pos.z+%.0f, maxd=%.0f) ==\n",
            t.name, (unsigned long long)t.pawnField, t.refZ, t.maxd);
        // offset -> {count, exampleVec}
        std::map<int, std::pair<int, FVector>> hits;
        for (auto& p : pl) {
            uint64_t obj = dma.Read<uint64_t>(p.pawn + t.pawnField);
            if (!ok(obj)) continue;
            FVector ref = p.pos + FVector{ 0, 0, t.refZ };
            static BYTE vb[0x500];
            memset(vb, 0, sizeof(vb));
            dma.Read(obj + 0x40, vb, sizeof(vb));
            for (size_t i = 0; i + 0xC <= sizeof(vb); i += 4) {
                float d;
                if (!vecNear((float*)&vb[i], ref, t.maxd, &d)) continue;
                int off = (int)(0x40 + i);
                hits[off].first++;
                hits[off].second = *(FVector*)&vb[i];
            }
        }
        for (auto& kv : hits) {
            if (kv.second.first >= (int)pl.size() - 1 && pl.size() >= 3)
                Log("  *** CONFIRMED +0x%X  hit=%d/%zu  ex=(%.0f,%.0f,%.0f)\n",
                    kv.first, kv.second.first, pl.size(),
                    kv.second.second.x, kv.second.second.y, kv.second.second.z);
            else if (kv.second.first >= 2)
                Log("      partial +0x%X hit=%d/%zu\n",
                    kv.first, kv.second.first, pl.size());
        }
        if (hits.empty()) Log("  (no hits)\n");
    }

    // ============================================================
    //  B. mesh BoneArray (TArray<FTransform>) スキャン + 全員でcount一致確認
    // ============================================================
    {
        Log("\n== mesh BoneArray scan (+0x300..0xA00) ==\n");
        std::map<std::pair<int,int>, int> hits; // (offset,boneCount) -> players
        for (auto& p : pl) {
            if (!ok(p.mesh)) continue;
            static BYTE mb[0x720];
            memset(mb, 0, sizeof(mb));
            dma.Read(p.mesh + 0x300, mb, sizeof(mb));
            for (size_t i = 0; i + 0x10 <= sizeof(mb); i += 8) {
                uint64_t ptr = *(uint64_t*)&mb[i];
                uint32_t cnt = *(uint32_t*)&mb[i + 8];
                if (!ok(ptr) || cnt < 15 || cnt > 300) continue;
                auto t0 = dma.ReadArray<float>(ptr, 4); // 先頭quat
                if (t0.size() < 4) continue;
                float qn = t0[0]*t0[0]+t0[1]*t0[1]+t0[2]*t0[2]+t0[3]*t0[3];
                if (fabsf(qn - 1.f) > 0.1f) continue;
                hits[{(int)(0x300+i), (int)cnt}]++;
            }
        }
        for (auto& kv : hits)
            Log("  off=+0x%X bones=%d  hit=%d/%zu %s\n",
                kv.first.first, kv.first.second, kv.second, pl.size(),
                kv.second >= (int)pl.size() - 1 ? "*** CONFIRMED" : "");
    }

    // ============================================================
    //  C. team / life / hp / paper / rendered 全員列挙
    // ============================================================
    {
        Log("\n== per-player values ==\n");
        Log("idx team  life  hp/max        paper(A58-A5B) rendered  pos.z\n");
        int i = 0;
        for (auto& p : pl) {
            uint8_t team = dma.Read<uint8_t>(p.ps + Off::PS_TeamID);
            uint64_t lsc = dma.Read<uint64_t>(p.pawn + Off::CY_LifeStateComponent);
            int life = ok(lsc) ? dma.Read<int>(lsc + Off::LS_RunningStateType) : -99;
            uint64_t asc = dma.Read<uint64_t>(p.pawn + Off::CY_AbilitySystem);
            float hp = -1, hpmax = -1;
            if (ok(asc)) {
                auto ah = dma.Read<Hdr>(asc + Off::ASC_SpawnedAttributes);
                if (ok(ah.p) && ah.c >= 1 && ah.c < 32) {
                    auto a0 = dma.Read<uint64_t>(ah.p);
                    if (ok(a0)) {
                        hp    = dma.Read<float>(a0 + Off::AS_Health);
                        hpmax = dma.Read<float>(a0 + Off::AS_HealthMax);
                    }
                }
            }
            uint8_t f2d0 = dma.Read<uint8_t>(p.pawn + Off::CY_Flags2D);
            uint8_t f2d1 = dma.Read<uint8_t>(p.pawn + Off::CY_Flags2D + 1);
            uint8_t f2d2 = dma.Read<uint8_t>(p.pawn + Off::CY_Flags2D + 2);
            uint8_t rr   = ok(p.mesh) ? dma.Read<uint8_t>(p.mesh + Off::SK_RecentlyRendered) : 0;
            Log("%-3d %-4d  %-5d  %-6.0f/%-6.0f  %02X %02X %02X   %02X        %.0f%s\n",
                i++, team, life, hp, hpmax, f2d0, f2d1, f2d2, rr, p.pos.z,
                p.pawn == myPawn ? " <- ME" : "");
        }
    }

    // ============================================================
    //  D. Camera 確認 (既知3候補を再掲)
    // ============================================================
    {
        FVector myPos{};
        for (auto& p : pl) if (p.pawn == myPawn) myPos = p.pos;
        Log("\n== camera check ==\n");
        for (uint64_t off : { 0x1020ull, 0x1CD0ull, 0x2300ull }) {
            FVector l = dma.Read<FVector>(cam + off);
            FRotator r = dma.Read<FRotator>(cam + off + 0xC);
            float f = dma.Read<float>(cam + off + 0x18);
            float d = myPos.Dist(l);
            Log("  +0x%llX loc=(%.0f,%.0f,%.0f) d=%.0f rot=(%.1f,%.1f,%.1f) fov=%.1f\n",
                (unsigned long long)off, l.x, l.y, l.z, d, r.Pitch, r.Yaw, r.Roll, f);
        }
    }

    // ============================================================
    //  E. PlayerState FString (プレイヤー名) スキャン
    //  FString = { wchar_t* or char* heap ptr(8), int32 len, int32 max }
    //  len 1-64 & 中身が印刷可能 → 名前フィールド
    // ============================================================
    {
        Log("\n== PlayerState name scan (FString) ==\n");
        std::map<int, int> hits; // offset -> players with valid string
        std::map<int, std::string> sample;
        for (auto& p : pl) {
            static BYTE pb[0x400];
            memset(pb, 0, sizeof(pb));
            dma.Read(p.ps + 0x200, pb, sizeof(pb));
            for (size_t i = 0; i + 0x10 <= sizeof(pb); i += 8) {
                uint64_t ptr = *(uint64_t*)&pb[i];
                int32_t  len = *(int32_t*)&pb[i + 8];
                if (!ok(ptr) || len < 2 || len > 64) continue;
                // UTF-16で読んで印刷可能率チェック
                std::vector<wchar_t> wbuf(len);
                if (!dma.Read(ptr, wbuf.data(), len * 2)) continue;
                int good = 0;
                for (int c = 0; c < len - 1; c++)
                    if ((wbuf[c] >= 0x20 && wbuf[c] < 0x7F) || wbuf[c] >= 0x80) good++;
                if (good < len - 2) continue;
                int off = (int)(0x200 + i);
                hits[off]++;
                if (!sample.count(off)) {
                    char tmp[80] = { 0 };
                    for (int c = 0; c < len - 1 && c < 60; c++)
                        tmp[c] = wbuf[c] < 0x7F ? (char)wbuf[c] : '?';
                    sample[off] = tmp;
                }
            }
        }
        for (auto& kv : hits)
            Log("  +0x%X hit=%d/%zu ex=\"%s\" %s\n", kv.first, kv.second, pl.size(),
                sample[kv.first].c_str(),
                kv.second >= (int)pl.size() - 1 ? "*** CONFIRMED (name FString)" : "");
        // 全候補×全プレイヤーをUTF-8でダンプ — 一意性=本物の名前フィールド
        Log("  -- all candidates, all players (utf8) --\n");
        for (auto& kv : hits) {
            if (kv.second < (int)pl.size() - 1) continue;
            std::set<std::string> uniq;
            Log("  +0x%X:\n    ", kv.first);
            for (auto& p : pl) {
                char nm[256] = { 0 };
                if (ReadFString(p.ps + kv.first, nm, sizeof(nm))) {
                    uniq.insert(nm);
                    Log("\"%s\" ", nm);
                } else Log("(bad) ");
            }
            Log("   uniq=%zu %s\n", uniq.size(),
                uniq.size() >= pl.size() - 1 ? "<- *** REAL NAMES" : "");
        }
    }

    // ============================================================
    //  F0. FNamePool 自動特定 — VMMDLL_MemSearch で "None" エントリを
    //      全メモリ検索 → blocks[]を指すポインタを逆引き
    //  FNamePool: +0x10 = blocks[] ptr配列。entry0 = "\x00\x01None"
    // ============================================================
    {
        Log("\n== FNamePool auto-detect ==\n");
        // -- .data窓ダンプ (blocks配列はexeモジュール.data内にある筈) --
        const uint64_t CENTER = dma.base + Off::GNames;
        const uint64_t SPAN   = 0x1000000;
        uint64_t wndStart = CENTER - SPAN, wndEnd = CENTER + SPAN;
        std::vector<BYTE> wnd;
        const size_t CH = 0x100000;
        for (uint64_t a = wndStart; a < wndEnd; a += CH) {
            std::vector<BYTE> ch(CH);
            if (!dma.Read(a, ch.data(), CH)) continue;
            size_t old = wnd.size();
            wnd.resize(old + CH);
            memcpy(wnd.data() + old, ch.data(), CH);
        }
        Log("  .data window dumped: %zu MB\n", wnd.size() / 1048576);

        // -- "None" エントリを全メモリ検索 (MemSearchはローカルスキャンで速い) --
        VMMDLL_MEM_SEARCH_CONTEXT ctx{};
        ctx.dwVersion  = VMMDLL_MEM_SEARCH_VERSION;
        ctx.cMaxResult = 0x10000;
        ctx.cSearch    = 1;
        VMMDLL_MEM_SEARCH_CONTEXT_SEARCHENTRY se{};
        se.cbAlign = 2; se.cb = 6;
        memcpy(se.pb, "\x00\x01" "None", 6);   // u16 hdr(len4<<6) + ANSI
        ctx.pSearch = &se;
        ctx.vaMin = 0x10000; ctx.vaMax = 0;
        ctx.ReadFlags = VMMDLL_FLAG_NOCACHE;

        PQWORD hits = nullptr; DWORD nhits = 0;
        Log("  searching all memory for 'None' entry...\n");
        if (VMMDLL_MemSearch(dma.h, dma.pid, &ctx, &hits, &nhits) && nhits) {
            Log("  %u 'None' hits\n", nhits);
            // 各hit = blocks[x]内のentry0アドレス → それを指すqwordを窓内で探す
            for (DWORD h = 0; h < nhits && !g_namePool; h++) {
                uint64_t A = hits[h];
                for (size_t j = 0; j + 8 <= wnd.size(); j += 8) {
                    uint64_t v = *(uint64_t*)&wnd[j];
                    if (v != A) continue;
                    uint64_t poolCand = wndStart + j - 0x10;
                    g_namePool = poolCand;
                    char nm[32] = { 0 };
                    if (DecFName(0, nm, sizeof(nm)) && !strcmp(nm, "None")) {
                        Log("  *** FNamePool = 0x%llx  (GNames ptr @ 0x%llx, base+0x%llX)\n",
                            (unsigned long long)poolCand,
                            (unsigned long long)(wndStart + j),
                            (unsigned long long)(wndStart + j - dma.base));
                        break;
                    }
                    g_namePool = 0;
                }
            }
            // blocks[0]が窓に無ければ、Aを指すポインタを全メモリ検索
            if (!g_namePool) {
                Log("  trying heap-side pool search...\n");
                for (DWORD h = 0; h < nhits && !g_namePool; h++) {
                    uint64_t A = hits[h];
                    VMMDLL_MEM_SEARCH_CONTEXT c2{};
                    c2.dwVersion  = VMMDLL_MEM_SEARCH_VERSION;
                    c2.cMaxResult = 0x10000;
                    c2.cSearch    = 1;
                    VMMDLL_MEM_SEARCH_CONTEXT_SEARCHENTRY se2{};
                    se2.cbAlign = 8; se2.cb = 8;
                    memcpy(se2.pb, &A, 8);
                    c2.pSearch = &se2;
                    c2.vaMin = 0x10000; c2.vaMax = 0;
                    c2.ReadFlags = VMMDLL_FLAG_NOCACHE;
                    PQWORD ph = nullptr; DWORD nph = 0;
                    if (!VMMDLL_MemSearch(dma.h, dma.pid, &c2, &ph, &nph) || !nph)
                        continue;
                    Log("  %u pointer-hits for 'None' addr\n", nph);
                    for (DWORD q = 0; q < nph; q++) {
                        g_namePool = ph[q] - 0x10;
                        char nm[32] = { 0 };
                        if (DecFName(0, nm, sizeof(nm)) && !strcmp(nm, "None")) {
                            Log("  *** FNamePool = 0x%llx (blocks ptr @ 0x%llx)\n",
                                (unsigned long long)g_namePool,
                                (unsigned long long)ph[q]);
                            break;
                        }
                        g_namePool = 0;
                    }
                    if (ph) VMMDLL_MemFree((PBYTE)ph);
                }
            }
            if (hits) VMMDLL_MemFree((PBYTE)hits);
        } else {
            Log("  'None' entry not found in memory\n");
        }
        if (!g_namePool)
            Log("  (pool not found — FName-dependent scans will fail)\n");
    }

    // ============================================================
    //  F. FName decode — UObject+0x10=class, +0x18=FName(idx,number)
    //  FNamePool @ GNames(0x71BF300): shard = pool+0x10+ (idx>>16)*8
    //  entry = shard + (idx&0xFFFF)*2, header u16: len=hdr>>6, str@+2
    // ============================================================
    {
        Log("\n== FName decode test (class names) ==\n");
        if (!g_namePool) {   // F0で見つからなければ従来推測を試す
            g_namePool = dma.Read<uint64_t>(dma.base + Off::GNames);
            if (!ok(g_namePool)) g_namePool = dma.base + Off::GNames;
        }
        Log("  FNamePool @ 0x%llx\n", (unsigned long long)g_namePool);

        // sanity: 既知オブジェクトのclass名が取れるか
        char tn[128] = { 0 };
        bool t1 = ClassName(gs, tn, sizeof(tn));
        Log("  GameState className=\"%s\"%s\n", t1 ? tn : "?", t1 ? "" : " (decode NG)");
        tn[0] = 0;
        t1 = ClassName(pc, tn, sizeof(tn));
        Log("  PlayerController className=\"%s\"%s\n", t1 ? tn : "?", t1 ? "" : " (decode NG)");

        for (auto& p : pl) {
            uint64_t cls = dma.Read<uint64_t>(p.pawn + 0x10);
            char cn[128] = { 0 }, sn[128] = { 0 }, psn[128] = { 0 };
            bool cok = ClassName(p.pawn, cn, sizeof(cn));
            bool sok = SelfName(p.pawn, sn, sizeof(sn));
            bool pok = ClassName(p.ps, psn, sizeof(psn));
            Log("  pawn=0x%llx class=0x%llx className=\"%s\"%s selfName=\"%s\"%s psClass=\"%s\"%s\n",
                (unsigned long long)p.pawn, (unsigned long long)cls,
                cok ? cn : "?", cok ? "" : " (NG)",
                sok ? sn : "?", sok ? "" : " (NG)",
                pok ? psn : "?", pok ? "" : " (NG)");
        }
    }

    // ============================================================
    //  G. ボムタイマー: GameStateを800ms間隔2回読み、減少中のfloatを検出
    //  ※ ボム設置後に実行しないと見つからない
    // ============================================================
    {
        Log("\n== bomb timer scan (needs bomb planted!) ==\n");
        constexpr size_t GSSZ = 0x1000;
        static BYTE b1[GSSZ], b2[GSSZ];
        dma.Read(gs, b1, GSSZ);
        Sleep(800);
        dma.Read(gs, b2, GSSZ);
        int found = 0;
        for (size_t i = 0; i + 4 <= GSSZ; i += 4) {
            float v1 = *(float*)&b1[i], v2 = *(float*)&b2[i];
            if (!std::isfinite(v1) || !std::isfinite(v2)) continue;
            if (v1 < 2.f || v1 > 120.f) continue;
            float diff = v1 - v2;
            if (diff > 0.5f && diff < 1.2f) {   // 0.8sで約0.8減少 = カウントダウン中
                Log("  GS+0x%X: %.2f -> %.2f (diff %.2f)  <- TIMER CANDIDATE\n",
                    (unsigned)i, v1, v2, diff);
                found++;
            }
        }
        if (!found) Log("  (none — plant the bomb and run again)\n");
    }

    // ============================================================
    //  H. PersistentLevel→Actors 列挙 — ボム/アイテム/ビークル等を
    //     クラス名で発見する (読み取り専用ESPの本命)
    //  ULevel+0x98=Actors TArray (UE4.25標準)。違う場合は0x80..0x140をスキャン
    // ============================================================
    {
        Log("\n== Level actors scan ==\n");
        uint64_t lvl = dma.Read<uint64_t>(world + Off::W_PersistentLevel); // +0x30
        Log("  PersistentLevel=0x%llx\n", (unsigned long long)lvl);
        std::vector<uint64_t> actors;
        uint64_t actOff = 0;
        if (ok(lvl)) {
            // 候補オフセット: 0x98標準 + 0x80..0x140 fallback
            std::vector<uint64_t> tryOffs = { 0x98 };
            for (uint64_t o = 0x80; o <= 0x140; o += 8)
                if (o != 0x98) tryOffs.push_back(o);
            for (uint64_t o : tryOffs) {
                Hdr a = dma.Read<Hdr>(lvl + o);
                if (!ok(a.p) || a.c < 20 || a.c > 20000) continue;
                // 検証: 先頭20個のうち5個以上「actor→class ptr」連鎖が成立
                // (FNameプール死んでても動くようにptr健全性のみ)
                auto first = dma.ReadArray<uint64_t>(a.p, a.c < 20 ? a.c : 20);
                int good = 0;
                for (auto ac : first) {
                    if (!ok(ac)) continue;
                    uint64_t cls = dma.Read<uint64_t>(ac + 0x10);
                    if (ok(cls)) good++;
                }
                if (good >= 5) {
                    actOff = o;
                    Log("  *** CONFIRMED ULevel+0x%llX = Actors[%u] (names %d/20 ok)\n",
                        (unsigned long long)o, a.c, good);
                    actors = dma.ReadArray<uint64_t>(a.p, a.c > 1500 ? 1500 : a.c);
                    break;
                }
            }
            if (!actOff) Log("  (Actors TArray not found)\n");
        }
        if (!actors.empty()) {
            // クラス名ヒストグラム + キーワードactorの位置
            std::map<std::string, int> hist;
            const char* kws[] = { "bomb", "site", "plant", "proj", "item",
                                  "weapon", "wpn", "vehicle", "flag", "cyb", "pick" };
            for (auto ac : actors) {
                if (!ok(ac)) continue;
                char cn[128] = { 0 };
                if (!ClassName(ac, cn, sizeof(cn))) continue;
                hist[cn]++;
                // キーワードマッチするactorのワールド位置を出す
                char lc[128];
                for (char* c = cn; *c; c++) *c |= 0x20;
                strncpy(lc, cn, sizeof(lc) - 1); lc[sizeof(lc)-1] = 0;
                bool kw = false;
                for (auto k : kws) if (strstr(lc, k)) { kw = true; break; }
                if (!kw) continue;
                uint64_t rc = dma.Read<uint64_t>(ac + Off::A_RootComponent);
                FVector lp{};
                if (ok(rc)) lp = dma.Read<FVector>(rc + Off::SC_RelativeLocation);
                Log("    [KW] %-36s 0x%llx pos=(%.0f,%.0f,%.0f)\n",
                    cn, (unsigned long long)ac, lp.x, lp.y, lp.z);
            }
            Log("  -- class histogram (top 30) --\n");
            std::vector<std::pair<std::string,int>> hv(hist.begin(), hist.end());
            std::sort(hv.begin(), hv.end(),
                      [](auto& a, auto& b){ return a.second > b.second; });
            for (size_t i = 0; i < hv.size() && i < 30; i++)
                Log("    %4d x %s\n", hv[i].second, hv[i].first.c_str());
        }
    }

    // ============================================================
    //  I. 武器スキャン: pawn内ptr → class名に武器キーワード → オフセット確定
    // ============================================================
    {
        Log("\n== weapon scan (pawn+0x200..0xA00 ptr -> className) ==\n");
        if (!g_namePool) Log("  (FName pool NG — skip)\n");
        else {
            std::map<int, int> hits;   // pawn offset -> count
            std::map<int, std::string> names;
            for (auto& p : pl) {
                static BYTE pb[0x800];
                memset(pb, 0, sizeof(pb));
                dma.Read(p.pawn + 0x200, pb, sizeof(pb));
                for (size_t i = 0; i + 8 <= sizeof(pb); i += 8) {
                    uint64_t ptr = *(uint64_t*)&pb[i];
                    if (!ok(ptr)) continue;
                    char cn[128] = { 0 };
                    if (!ClassName(ptr, cn, sizeof(cn))) continue;
                    char lc[128];
                    strncpy(lc, cn, sizeof(lc) - 1); lc[sizeof(lc)-1] = 0;
                    for (char* c = lc; *c; c++) *c |= 0x20;
                    if (strstr(lc, "weapon") || strstr(lc, "wpn") ||
                        strstr(lc, "gun") || strstr(lc, "rifle") ||
                        strstr(lc, "snip") || strstr(lc, "pistol") ||
                        strstr(lc, "shot")  || strstr(lc, "smg")   ||
                        strstr(lc, "knife") || strstr(lc, "arm")) {
                        int off = (int)(0x200 + i);
                        hits[off]++;
                        if (!names.count(off)) names[off] = cn;
                    }
                }
            }
            if (hits.empty()) Log("  (none)\n");
            for (auto& kv : hits)
                Log("  pawn+0x%X -> \"%s\" hit=%d/%zu %s\n",
                    kv.first, names[kv.first].c_str(), kv.second, pl.size(),
                    kv.second >= (int)pl.size() - 1 ? "*** CONFIRMED" : "");
        }
    }

    // ============================================================
    //  J. PlayerState フラグフィールド dump (BOT/spec/dead候補)
    //   ps+0x200..0x600 で全員が{0,1}ドメインかつ非一定のbyte列挙
    // ============================================================
    {
        Log("\n== PlayerState flag candidates (ps+0x200..0x600, domain {0,1}) ==\n");
        // ブロック読みで高速化: 全員のps+0x200..0x600を一括取得
        std::vector<std::array<BYTE, 0x400>> pbufs;
        for (auto& p : pl) {
            std::array<BYTE, 0x400> buf{};
            dma.Read(p.ps + 0x200, buf.data(), buf.size());
            pbufs.push_back(buf);
        }
        for (size_t i = 0; i < 0x400; i++) {
            bool dom = true;
            int sum = 0;
            for (auto& buf : pbufs) {
                int v = buf[i];
                if (v != 0 && v != 1) { dom = false; break; }
                sum += v;
            }
            if (!dom || sum == 0 || sum == (int)pbufs.size()) continue;
            Log("  ps+0x%X: ", 0x200 + (unsigned)i);
            for (auto& buf : pbufs) Log("%d ", buf[i]);
            Log("\n");
        }
    }

    // ============================================================
    //  K. 自分の名前検索 — argv[1]にゲーム内名を指定して実行
    //     全メモリから文字列を検索 → PlayerState内でのオフセット逆算
    // ============================================================
    if (argc > 1) {
        Log("\n== own-name search: \"%s\" ==\n", argv[1]);
        // UTF-16版とUTF-8版の両方で検索
        for (int enc = 0; enc < 2; enc++) {
            VMMDLL_MEM_SEARCH_CONTEXT ctx{};
            ctx.dwVersion  = VMMDLL_MEM_SEARCH_VERSION;
            ctx.cMaxResult = 0x10000;
            ctx.cSearch    = 1;
            VMMDLL_MEM_SEARCH_CONTEXT_SEARCHENTRY se{};
            se.cbAlign = enc ? 1 : 2;
            if (enc == 0) {
                // UTF-16LE化
                int wl = MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, nullptr, 0);
                std::vector<wchar_t> ws(wl);
                MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, ws.data(), wl);
                se.cb = (DWORD)((wl - 1) * 2);
                if (se.cb > 32) se.cb = 32;
                memcpy(se.pb, ws.data(), se.cb);
            } else {
                se.cb = (DWORD)strlen(argv[1]);
                if (se.cb > 32) se.cb = 32;
                memcpy(se.pb, argv[1], se.cb);
            }
            ctx.pSearch = &se;
            ctx.vaMin = 0x10000; ctx.vaMax = 0;
            ctx.ReadFlags = VMMDLL_FLAG_NOCACHE;
            PQWORD hits = nullptr; DWORD nhits = 0;
            if (!VMMDLL_MemSearch(dma.h, dma.pid, &ctx, &hits, &nhits) || !nhits) {
                Log("  %s: no hits\n", enc ? "utf8" : "utf16");
                continue;
            }
            Log("  %s: %u hits\n", enc ? "utf8" : "utf16", nhits);
            // 自分のPlayerStateを特定
            uint64_t myPs = 0;
            for (auto& p : pl) if (p.pawn == myPawn) myPs = p.ps;
            for (DWORD h = 0; h < nhits; h++) {
                uint64_t A = hits[h];
                // PlayerState内ならオフセット逆算
                bool inPs = false;
                for (auto& p : pl) {
                    if (A >= p.ps && A < p.ps + 0x1000) {
                        Log("    0x%llx  = ps+0x%llX (player #%zu)%s\n",
                            (unsigned long long)A,
                            (unsigned long long)(A - p.ps),
                            (size_t)(&p - &pl[0]),
                            p.pawn == myPawn ? " <- ME *** NAME FIELD!" : "");
                        inPs = true;
                    }
                }
                if (!inPs)
                    Log("    0x%llx  (outside PlayerStates)\n",
                        (unsigned long long)A);
            }
            if (hits) VMMDLL_MemFree((PBYTE)hits);
        }
    }

    Log("\n[+] done. CONFIRMED行をsrc/offsets.hへ転記して報告して\n");
    return 0;
}
