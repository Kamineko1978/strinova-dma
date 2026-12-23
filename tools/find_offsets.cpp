// find_offsets — live memory scan to locate GWorld / GObjects / GEngine
// run while in training range / match (objects must be alive)
// scans module image locally, validates candidates via LIVE dma reads
//   -> no heap dump needed; writes found_offsets.txt
#include <cstdio>
#include <cstdarg>
#include <vector>
#include <cstring>
#include <algorithm>
#include "..\src\dma.h"
#include "..\src\math.h"
#include "..\src\offsets.h"

static DMA dma;
static FILE* lf = nullptr;
static void Log(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    if (lf) { va_start(ap, fmt); vfprintf(lf, fmt, ap); va_end(ap); fflush(lf); }
}

static uint64_t imgLo = 0, imgHi = 0;
static std::vector<BYTE> image;                 // module image (decrypted .text+.data)
static uint64_t r64(uint64_t va) { return dma.Read<uint64_t>(va); }
static bool in_img(uint64_t p) { return p >= imgLo && p < imgHi; }
static bool vptr(uint64_t p)   { return p >= 0x10000 && p < 0x00007FFFFFFFFFFF && !(p & 7); }

static uint64_t img_r64(uint64_t va) {          // image内のqword読み
    if (!in_img(va) || va + 8 > imgHi) return 0;
    uint64_t v; memcpy(&v, &image[va - imgLo], 8); return v;
}
static bool is_uobj(uint64_t p) {               // vtableがimage内 = UObjectっぽい
    return vptr(p) && in_img(r64(p));
}

// ---- FUObjectArray 構造検証 ----
static int validate_gobjects(uint64_t addr) {
    for (uint64_t off : {0x10ull,0x18ull,0x20ull,0x28ull,0x30ull}) {
        uint64_t objs = r64(addr + off);
        if (!vptr(objs)) continue;
        uint64_t item0 = r64(objs);
        if (!vptr(item0)) continue;
        uint64_t obj = r64(item0);
        if (!vptr(obj)) continue;
        if (in_img(r64(obj))) {                   // UObject vtable in image
            uint64_t cls = r64(obj + 0x10);       // ClassPrivate
            if (vptr(cls) && in_img(r64(cls)))
                return (int)off;
        }
    }
    return -1;
}

// ---- UWorld 構造検証 (引数は UWorld* の値) ----
static bool validate_uworld(uint64_t w) {
    if (!vptr(w)) return false;
    uint64_t lvl = r64(w + 0x30);                 // PersistentLevel
    if (!is_uobj(lvl)) return false;
    uint64_t gs = r64(w + 0x130);                 // GameState: vtableもimage内必須
    if (!is_uobj(gs)) return false;
    uint64_t gi = r64(w + 0x188);                 // GameInstance: 同様
    if (!is_uobj(gi)) return false;
    return true;
}

int main() {
    lf = fopen("find_offsets.log", "a");
    if (!dma.Init("Strinova-Win64-Shipping.exe")) {
        Log("[!] attach failed\n"); return 1;
    }
    uint64_t base = dma.base;
    Log("[+] pid=%lu base=0x%llx\n", dma.pid, base);

    // ===== module image をローカルにダンプ (.text/.dataスキャン用) =====
    PVMMDLL_MAP_VAD pMap = nullptr;
    if (!VMMDLL_Map_GetVadU(dma.h, dma.pid, TRUE, &pMap)) { Log("[!] vad fail\n"); return 1; }

    // VAD全表示 (実態把握)
    Log("[*] VAD regions:\n");
    int nImg = 0;
    for (DWORD i = 0; i < pMap->cMap; i++) {
        auto& e = pMap->pMap[i];
        uint64_t sz = e.vaEnd - e.vaStart + 1;
        if (sz >= 0x100000) // 1MB以上だけ表示
            Log("  0x%012llx sz=0x%09llx img=%d %s\n",
                e.vaStart, sz, e.fImage ? 1 : 0, e.uszText ? e.uszText : "");
        if (e.fImage && e.vaStart >= base && e.vaStart < base + 0x20000000) nImg++;
    }
    Log("[*] image regions near base: %d\n", nImg);

    // PEヘッダから SizeOfImage を取る (VADフラグに依存しない)
    BYTE hdr[0x1000] = {};
    uint64_t imgSize = 0;
    if (dma.Read(base, hdr, sizeof(hdr))) {
        uint32_t peOff = *(uint32_t*)&hdr[0x3C];
        if (peOff < 0x800 && *(uint32_t*)&hdr[peOff] == 0x4550) {
            imgSize = *(uint32_t*)&hdr[peOff + 0x50];
            Log("[*] PE SizeOfImage = 0x%llx (%.1f MB)\n", imgSize, imgSize/1048576.0);
            // セクション数と先頭コードセクションの様子
            uint16_t nsec = *(uint16_t*)&hdr[peOff + 6];
            Log("[*] sections: %d\n", nsec);
        } else Log("[!] PE header invalid - memory at base not a PE?\n");
    } else Log("[!] cannot read module base memory\n");

    imgLo = base;
    imgHi = base;
    // まずVADのIMGリージョンを試す
    for (DWORD i = 0; i < pMap->cMap; i++) {
        auto& e = pMap->pMap[i];
        if (e.fImage && e.vaStart >= base && e.vaStart < base + 0x20000000)
            imgHi = e.vaEnd + 1;
    }
    // IMGが取れない/小さすぎる場合はPE SizeOfImageにフォールバック
    if (imgHi - imgLo < 0x100000 && imgSize > 0x100000) {
        imgHi = base + imgSize;
        Log("[*] fallback: using PE SizeOfImage range\n");
    }
    if (imgHi - imgLo < 0x100000) {
        // それでもダメならベースから大きめに確保
        imgHi = base + 0x10000000; // 256MB
        Log("[*] fallback: brute-force 256MB range from base\n");
    }
    image.resize(imgHi - imgLo, 0);
    Log("[*] module 0x%llx-0x%llx (%.1f MB) reading...\n", imgLo, imgHi, (imgHi-imgLo)/1048576.0);
    // 範囲をチャンクでブルートフォースリード (VADフラグ非依存)
    {
        const uint64_t CH = 0x100000;
        for (uint64_t va = imgLo; va < imgHi; va += CH) {
            DWORD want = (DWORD)((imgHi - va < CH) ? (imgHi - va) : CH);
            DWORD got = 0;
            VMMDLL_MemReadEx(dma.h, dma.pid, va, &image[va - imgLo], want, &got, 0);
        }
    }
    VMMDLL_MemFree((PBYTE)pMap);
    // 実際に読めた割合とコードらしさをチェック
    {
        size_t nonzero = 0, codeLike = 0;
        for (size_t i = 0; i < image.size(); i++) if (image[i]) nonzero++;
        for (size_t i = 0x1000; i + 1 < image.size() && i < 0x3000000; i++)
            if (image[i] == 0x48 && (image[i+1] == 0x8B || image[i+1] == 0x89 || image[i+1] == 0x8D))
                codeLike++;
        Log("[+] image read: %.1f%% nonzero, %zu code-like instrs (decrypted .text present: %s)\n",
            100.0*nonzero/image.size(), codeLike, codeLike > 10000 ? "YES" : "NO?!");
    }

    // ===== 1. GObjects: .text内のRIP相対参照 → FUObjectArray検証 (scatterバッチ) =====
    Log("[*] collecting rip-relative targets...\n");
    std::vector<uint64_t> targets;
    {
        // 重複除去しながら収集 (手軽にソート+uniq)
        for (size_t i = 0; i + 7 <= image.size(); i++) {
            uint8_t b0 = image[i];
            if (b0 != 0x48 && b0 != 0x4C) continue;
            uint8_t op = image[i+1];
            if (op != 0x8B && op != 0x8D && op != 0x89) continue;
            if ((image[i+2] & 0xC7) != 0x05) continue;
            int32_t disp = *(int32_t*)&image[i+3];
            uint64_t target = (imgLo + i) + 7 + disp;
            if (in_img(target)) targets.push_back(target);
        }
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    }
    Log("[*] %zu unique targets, batch stage-1 (read target+0..0x38)...\n", targets.size());

    // stage1: 候補アドレスはimage内 → ローカルのみでフィルタ (DMA不要)
    {
        std::vector<uint64_t> t2;
        for (uint64_t t : targets) {
            for (uint64_t off : {0x10ull,0x18ull,0x20ull,0x28ull,0x30ull}) {
                uint64_t v = img_r64(t + off);
                if (vptr(v) && !in_img(v)) { t2.push_back(t); break; }
            }
        }
        Log("[*] %zu after local filter, live-validating chains...\n", t2.size());
        // stage2: objs ptr先を読む (item0)
        auto s = dma.ScatterBegin();
        std::vector<uint64_t> objsPtr(t2.size(), 0);
        std::vector<int> objsOff(t2.size(), 0);
        for (size_t i = 0; i < t2.size(); i++) {
            for (uint64_t off : {0x10ull,0x18ull,0x20ull,0x28ull,0x30ull}) {
                uint64_t v = img_r64(t2[i] + off); // .dataはimage内=ローカル読み
                if (vptr(v) && !in_img(v)) {
                    DMA::ScatterAdd(s, v, &objsPtr[i], 8);
                    objsOff[i] = (int)off;
                    break;
                }
            }
        }
        DMA::ScatterExec(s);
        // stage3: item0 -> obj -> vtable+class
        std::vector<uint64_t> obj(t2.size());
        VMMDLL_Scatter_Clear(s, dma.pid, VMMDLL_FLAG_NOCACHE);
        for (size_t i = 0; i < t2.size(); i++)
            if (vptr(objsPtr[i])) DMA::ScatterAdd(s, objsPtr[i], &obj[i], 8);
        DMA::ScatterExec(s);
        struct ObjHead { uint64_t vt, flags, cls, name; };
        std::vector<ObjHead> oh(t2.size());
        VMMDLL_Scatter_Clear(s, dma.pid, VMMDLL_FLAG_NOCACHE);
        for (size_t i = 0; i < t2.size(); i++)
            if (vptr(obj[i])) DMA::ScatterAdd(s, obj[i], &oh[i], sizeof(ObjHead));
        DMA::ScatterExec(s);
        std::vector<uint64_t> clsv(t2.size());
        VMMDLL_Scatter_Clear(s, dma.pid, VMMDLL_FLAG_NOCACHE);
        for (size_t i = 0; i < t2.size(); i++)
            if (vptr(oh[i].cls)) DMA::ScatterAdd(s, oh[i].cls, &clsv[i], 8);
        DMA::ScatterExec(s);
        DMA::ScatterEnd(s);

        int found = 0;
        for (size_t i = 0; i < t2.size(); i++) {
            if (in_img(oh[i].vt) && vptr(oh[i].cls) && in_img(clsv[i])) {
                Log("[+] GObjects = 0x%llX  (Objects@+0x%02X)\n",
                    (unsigned long long)(t2[i] - base), objsOff[i]);
                // ヘッダダンプ (NumElements等で真偽判断)
                uint64_t hdr[8];
                dma.Read(t2[i], hdr, sizeof(hdr));
                Log("      hdr: %08x %08x %08x %08x | %016llx %016llx %016llx\n",
                    (uint32_t)hdr[0], (uint32_t)(hdr[0]>>32),
                    (uint32_t)hdr[1], (uint32_t)(hdr[1]>>32),
                    (unsigned long long)hdr[2], (unsigned long long)hdr[3],
                    (unsigned long long)hdr[4]);
                if (++found >= 6) break;
            }
        }
        if (!found) Log("[-] GObjects not found\n");
    }

    // ===== 2. GWorld: image内のqwordで値がUWorld構造を満たすもの =====
    Log("[*] scanning GWorld (qwords -> UWorld validate)...\n");
    // pass1: qword値が妥当範囲のものだけ抽出
    struct Cand { uint64_t at, val, lvl; };
    std::vector<Cand> cands;
    for (size_t i = 0; i + 8 <= image.size(); i += 8) {
        uint64_t v; memcpy(&v, &image[i], 8);
        if (vptr(v) && !in_img(v))                // ヒープ系ポインタのみ
            cands.push_back({ imgLo + i, v, 0 });
    }
    Log("[*] %zu ptr candidates, batch-validating...\n", cands.size());
    // scatterで w+0x30 (PersistentLevel) を一括読み
    auto s = dma.ScatterBegin();
    std::vector<uint64_t> lvl(cands.size(), 0);
    for (size_t i = 0; i < cands.size(); i++)
        DMA::ScatterAdd(s, cands[i].val + 0x30, &lvl[i], 8);
    DMA::ScatterExec(s);
    // lvlのvtableを確認
    std::vector<uint64_t> lvt(cands.size(), 0);
    VMMDLL_Scatter_Clear(s, dma.pid, VMMDLL_FLAG_NOCACHE);
    size_t nAlive = 0;
    for (size_t i = 0; i < cands.size(); i++) {
        if (vptr(lvl[i])) { DMA::ScatterAdd(s, lvl[i], &lvt[i], 8); nAlive++; }
    }
    DMA::ScatterExec(s);
    Log("[*] %zu candidates passed level-1\n", nAlive);
    // GameState/GameInstance 確認
    int foundWorld = 0;
    for (size_t i = 0; i < cands.size(); i++) {
        if (!in_img(lvt[i])) continue;            // levelのvtableがimage内
        uint64_t gs = r64(cands[i].val + 0x130);
        uint64_t gi = r64(cands[i].val + 0x188);
        if (!vptr(gs) || !vptr(gi)) continue;
        Log("[+] UWorld* = 0x%llx  found at offset 0x%llX\n",
            (unsigned long long)cands[i].val, (unsigned long long)(cands[i].at - base));
        foundWorld++;
        if (foundWorld >= 8) break;
    }
    DMA::ScatterEnd(s);
    if (!foundWorld) Log("[-] GWorld not found (game not in match?)\n");

    // ===== 3. GEngine: image内qword → obj+0x970→viewport, +0x78→world検証 =====
    uint64_t realWorld = 0;
    Log("[*] scanning GEngine (obj->0x970->0x78 chain)...\n");
    {
        // pass1: ヒープptr値のqwordだけ抽出
        std::vector<std::pair<uint64_t,uint64_t>> ec; // (addr_in_img, ptr)
        for (size_t i = 0; i + 8 <= image.size(); i += 8) {
            uint64_t p; memcpy(&p, &image[i], 8);
            if (vptr(p) && !in_img(p)) ec.push_back({ imgLo + i, p });
        }
        Log("[*] %zu ptr candidates, batch vtable check...\n", ec.size());
        // pass2: vtable一括読み → image内ならUObject
        auto s = dma.ScatterBegin();
        std::vector<uint64_t> vt(ec.size(), 0);
        for (size_t i = 0; i < ec.size(); i++)
            DMA::ScatterAdd(s, ec[i].second, &vt[i], 8);
        DMA::ScatterExec(s);
        // pass3: viewport ptr一括読み
        std::vector<uint64_t> gvc(ec.size(), 0);
        VMMDLL_Scatter_Clear(s, dma.pid, VMMDLL_FLAG_NOCACHE);
        for (size_t i = 0; i < ec.size(); i++)
            if (in_img(vt[i])) DMA::ScatterAdd(s, ec[i].second + 0x970, &gvc[i], 8);
        DMA::ScatterExec(s);
        // pass4: world ptr
        std::vector<uint64_t> w(ec.size(), 0);
        VMMDLL_Scatter_Clear(s, dma.pid, VMMDLL_FLAG_NOCACHE);
        for (size_t i = 0; i < ec.size(); i++)
            if (vptr(gvc[i])) DMA::ScatterAdd(s, gvc[i] + 0x78, &w[i], 8);
        DMA::ScatterExec(s);
        DMA::ScatterEnd(s);
        int foundEng = 0;
        for (size_t i = 0; i < ec.size(); i++) {
            if (vptr(w[i]) && validate_uworld(w[i])) {
                Log("[+] GEngine = 0x%llX  (engine_obj=0x%llx world=0x%llx)\n",
                    (unsigned long long)(ec[i].first - base),
                    (unsigned long long)ec[i].second, (unsigned long long)w[i]);
                if (!realWorld) realWorld = w[i];
                if (++foundEng >= 4) break;
            }
        }
        if (!foundEng) Log("[-] GEngine not found\n");
    }

    // ===== 4. GWorld確定: image内qwordで値==実UWorld(GEngine解決値) =====
    if (realWorld) {
        Log("[*] GWorld reverse-lookup: image qwords == 0x%llx\n", (unsigned long long)realWorld);
        std::vector<uint64_t> hits;
        for (size_t i = 0; i + 8 <= image.size(); i += 8) {
            uint64_t v; memcpy(&v, &image[i], 8);
            if (v == realWorld) {
                hits.push_back(i);
                if (hits.size() >= 10) break;
            }
        }
        if (hits.empty()) Log("[-] no image qword holds the real UWorld\n");
        // 各候補の xref 数をカウント (rip-relative参照) — 多い方がGWorld
        for (uint64_t off : hits) {
            uint64_t target = imgLo + off;
            size_t refs = 0;
            for (size_t i = 0; i + 7 <= image.size(); i++) {
                uint8_t b0 = image[i];
                if (b0 != 0x48 && b0 != 0x4C) continue;
                uint8_t op = image[i+1];
                if (op != 0x8B && op != 0x8D && op != 0x89 && op != 0x8A) continue;
                if ((image[i+2] & 0xC7) != 0x05) continue;
                int32_t disp = *(int32_t*)&image[i+3];
                if ((imgLo + i) + 7 + disp == target) refs++;
            }
            Log("[+] GWorld offset = 0x%llX  xrefs=%zu%s\n",
                (unsigned long long)off, refs, refs > 20 ? "  <-- LIKELY GWorld" : "");
        }
    }

    // ===== 結果をファイルにも =====
    FILE* f = fopen("found_offsets.txt", "w");
    if (f) {
        fprintf(f, "// found by find_offsets — copy to src/offsets.h\n");
        fclose(f);
    }
    Log("[+] done\n");
    if (lf) fclose(lf);
    return 0;
}
