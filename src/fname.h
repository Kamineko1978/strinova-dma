#pragma once
// fname.h — FNamePool 自動特定 + FName decode + リフレクション補助 (dump_mesh/dump_sdk 共用)
//   FNamePool: +0x08 CurrentBlock / +0x0C CurrentByteCursor / +0x10 Blocks[8192]
//   検証: Blocks[0] の先頭 6byte が "\x00\x01None"。VMMDLL_MemSearch は使わず、
//         .data の構造スキャン (curBlk/curCur/Blocks[] heap ptr) + scatter 検証で特定する。
#include "dma.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <array>
#include <vector>
#include <string>
#include <set>
#include <unordered_map>

struct FNameDecoder {
    uint64_t pool    = 0;   // FNamePool VA
    uint64_t poolRva = 0;   // pool - dma.base (イメージ外なら 0)
    uint64_t imgEnd  = 0;   // PE SizeOfImage から算出した image 終端
    std::unordered_map<uint32_t, uint64_t> shards;                        // FName shard ptr cache
    std::unordered_map<uint64_t, std::string> clsNameCache;               // UClass* -> class名
    std::unordered_map<uint64_t, uint64_t> superCache;                    // UClass* -> SuperStruct
    std::unordered_map<uint64_t, std::vector<std::string>> isaChainCache; // UClass* -> 自分+親クラス名

    static bool okPtr(uint64_t a) { return a > 0x10000 && a < 0x7FFFFFFFFFFF; }
    bool inImg(DMA& dma, uint64_t a) const { return a >= dma.base && a < imgEnd; }

    // Strinova 実レイアウト (Stf/CppSDK 確認済み):
    //   UStruct+0x30 は FStructBaseChain であり SuperStruct ではない!
    static constexpr uint64_t OFF_USTRUCT_SUPER  = 0x40;  // UStruct::SuperStruct
    static constexpr uint64_t OFF_USTRUCT_PROPS  = 0x78;  // UStruct::ChildProperties (+0x48..0x70 pad)
    static constexpr uint64_t OFF_FFIELD_CLASS   = 0x08;  // FField::FFieldClass
    static constexpr uint64_t OFF_FFIELD_NEXT    = 0x20;  // FField::Next
    static constexpr uint64_t OFF_FFIELD_NAME    = 0x28;  // FField::NamePrivate (FName)
    static constexpr uint64_t OFF_FPROP_ELEMSIZE = 0x3C;  // FProperty::ElementSize
    static constexpr uint64_t OFF_FPROP_OFFSET   = 0x4C;  // FProperty::Offset_Internal

    // FNamePool Blocks[0] 先頭検証: entry0="None"(len4) + entry1="ByteProperty"(len12)
    // ※ FNameEntryHeader bits1..5 = LowercaseProbeHash (非ゼロ) なので先頭2byteは
    //   "\x00\x01" とは限らない → hdr>>6==len && hdr&1==0 && 文字列一致で判定
    static bool IsNoneBlock(const uint8_t* h) {
        uint16_t h0 = *(const uint16_t*)(h + 0);
        uint16_t h1 = *(const uint16_t*)(h + 6);
        return (h0 >> 6) == 4 && (h0 & 1) == 0 && !memcmp(h + 2, "None", 4)
            && (h1 >> 6) == 12 && (h1 & 1) == 0 && !memcmp(h + 8, "ByteProperty", 12);
    }

    // cand が FNamePool なら true: +0x10=Blocks[0] が image外 heap ptr で
    // その先頭が "None" + "ByteProperty" エントリ
    bool ValidatePool(DMA& dma, uint64_t cand) {
        if (!okPtr(cand)) return false;
        uint64_t b0 = dma.Read<uint64_t>(cand + 0x10);
        if (!okPtr(b0) || inImg(dma, b0)) return false;
        uint8_t h[24] = { 0 };
        if (!dma.Read(b0, h, sizeof(h))) return false;
        return IsNoneBlock(h);
    }

    bool Init(DMA& dma, uint64_t hintGNamesRva, uint64_t gObjectsRva,
              void(*logFn)(const char*, ...) = nullptr) {
        // 1. PE header → SizeOfImage → imgEnd
        imgEnd = dma.base + 0x10000000;
        uint8_t pe[0x1000];
        if (dma.Read(dma.base, pe, sizeof(pe))) {
            uint32_t lf = *(uint32_t*)&pe[0x3C];
            if (lf + 0x58 <= sizeof(pe) && !memcmp(pe + lf, "PE\0\0", 4)) {
                uint32_t soi = *(uint32_t*)&pe[lf + 0x50];
                if (soi > 0x100000 && soi < 0x40000000) imgEnd = dma.base + soi;
            }
        }
        // 2. hint を直接検証 (GNames=pool本体 / GNames→pool ptr の2パターン)
        uint64_t hint = dma.base + hintGNamesRva;
        if (ValidatePool(dma, hint)) {
            pool = hint; poolRva = hintGNamesRva;
            if (logFn) logFn("[+] FNamePool = 0x%llx (base+0x%llX, direct)\n",
                (unsigned long long)pool, (unsigned long long)poolRva);
            return true;
        }
        uint64_t via = dma.Read<uint64_t>(hint);
        if (okPtr(via) && ValidatePool(dma, via)) {
            pool = via;
            poolRva = inImg(dma, via) ? via - dma.base : 0;
            if (logFn) logFn("[+] FNamePool = 0x%llx (base+0x%llX, via GNames ptr)\n",
                (unsigned long long)pool, (unsigned long long)poolRva);
            return true;
        }
        // 3. .data 構造スキャン: Phase A = GObjects±4MB, Phase B = [base+0x3000000, imgEnd]
        uint64_t loA = gObjectsRva > 0x400000 ? dma.base + gObjectsRva - 0x400000 : dma.base;
        uint64_t hiA = dma.base + gObjectsRva + 0x400000;
        if (hiA > imgEnd) hiA = imgEnd;
        if (loA < hiA && ScanRange(dma, loA, hiA, logFn)) return true;
        uint64_t loB = dma.base + 0x3000000;
        if (loB < imgEnd && ScanRange(dma, loB, imgEnd, logFn)) return true;
        return false;
    }

    // ---- FName decode ----
    bool Decode(DMA& dma, uint32_t idx, char* out, int outsz) {
        if (outsz > 0) out[0] = 0;
        if (!pool || outsz < 2) return false;
        uint32_t chunk = idx >> 16, offs = idx & 0xFFFF;
        uint64_t shard;
        auto it = shards.find(chunk);
        if (it != shards.end()) shard = it->second;
        else { shard = dma.Read<uint64_t>(pool + 0x10 + (uint64_t)chunk * 8); shards[chunk] = shard; }
        if (!okPtr(shard)) return false;
        uint64_t entry = shard + (uint64_t)offs * 2;
        uint16_t hdr = dma.Read<uint16_t>(entry);
        int len = hdr >> 6;
        bool wide = (hdr & 1) != 0;
        if (len < 1 || len >= 512) return false;
        if (wide) {
            wchar_t w[512];
            int n = len < 511 ? len : 511;
            if (!dma.Read(entry + 2, w, n * 2)) return false;
            int j = 0;
            for (int i = 0; i < n && w[i] && j < outsz - 1; i++)
                out[j++] = w[i] < 0x7F ? (char)w[i] : '?';
            out[j] = 0;
            if (!j) return false;
        }
        else {
            int n = len < outsz - 1 ? len : outsz - 1;
            if (!dma.Read(entry + 2, out, n)) return false;
            out[n] = 0;
        }
        int ascii = 0, total = 0;
        for (char* c = out; *c; c++) { total++; if (*c >= 0x20 && *c < 0x7F) ascii++; }
        return total > 0 && ascii * 100 / total > 85;
    }

    // UObject → クラス名 (UClass* キャッシュ付き)
    bool ClassName(DMA& dma, uint64_t obj, char* out, int outsz) {
        if (outsz > 0) out[0] = 0;
        if (!okPtr(obj) || outsz < 2) return false;
        uint64_t cls = dma.Read<uint64_t>(obj + 0x10);
        if (!okPtr(cls)) return false;
        auto it = clsNameCache.find(cls);
        if (it != clsNameCache.end()) {
            if (it->second.empty()) return false;
            snprintf(out, outsz, "%s", it->second.c_str());
            return true;
        }
        uint32_t fidx = dma.Read<uint32_t>(cls + 0x18);
        char tmp[256];
        bool d = Decode(dma, fidx, tmp, sizeof(tmp));
        clsNameCache[cls] = d ? tmp : "";
        if (d) snprintf(out, outsz, "%s", tmp);
        return d;
    }

    // UClass 継承チェーン (SuperStruct +0x30, 最大12段) に target クラス名を含むか
    bool IsAClass(DMA& dma, uint64_t obj, const char* target) {
        if (!okPtr(obj)) return false;
        uint64_t cls = dma.Read<uint64_t>(obj + 0x10);
        if (!okPtr(cls)) return false;
        auto it = isaChainCache.find(cls);
        if (it == isaChainCache.end()) {
            std::vector<std::string> chain;
            std::set<uint64_t> seen;
            uint64_t c = cls;
            for (int i = 0; i < 12 && okPtr(c); i++) {
                if (!seen.insert(c).second) break;
                char nm[256];
                if (Decode(dma, dma.Read<uint32_t>(c + 0x18), nm, sizeof(nm)))
                    chain.push_back(nm);
                uint64_t sup;
                auto sit = superCache.find(c);
                if (sit != superCache.end()) sup = sit->second;
                else { sup = dma.Read<uint64_t>(c + OFF_USTRUCT_SUPER); superCache[c] = sup; }
                c = sup;
            }
            it = isaChainCache.emplace(cls, std::move(chain)).first;
        }
        for (auto& s : it->second) if (s == target) return true;
        return false;
    }

    // UStructの全プロパティを 名前@オフセット(型) でダンプ (独自sens発見用)
    // typeFilter: "FloatProperty"等 / nameSub: 名前の小文字部分一致
    void DumpProps(DMA& dma, uint64_t ustruct,
                   void(*logFn)(const char*, ...),
                   const char* typeFilter = nullptr, const char* nameSub = nullptr,
                   int maxN = 400) {
        std::set<uint64_t> seen;
        for (int pass = 0; pass < 10 && okPtr(ustruct); pass++) {
            if (!seen.insert(ustruct).second) break;
            uint64_t fld = dma.Read<uint64_t>(ustruct + OFF_USTRUCT_PROPS);
            std::set<uint64_t> fs; int n = 0;
            while (okPtr(fld) && n < maxN && fs.insert(fld).second) {
                char pn[256], tn[128]; tn[0] = 0;
                uint64_t fcls = dma.Read<uint64_t>(fld + OFF_FFIELD_CLASS);
                if (okPtr(fcls)) {
                    if (!Decode(dma, dma.Read<uint32_t>(fcls + 0x00), tn, sizeof(tn)))
                        Decode(dma, dma.Read<uint32_t>(fcls + 0x18), tn, sizeof(tn));
                }
                if (Decode(dma, dma.Read<uint32_t>(fld + OFF_FFIELD_NAME), pn, sizeof(pn))) {
                    int off = dma.Read<int32_t>(fld + OFF_FPROP_OFFSET);
                    char lp[256];
                    for (int i = 0; pn[i] && i < 255; i++)
                        lp[i] = (char)tolower((unsigned char)pn[i]);
                    lp[strlen(pn) < 255 ? strlen(pn) : 255] = 0;
                    bool nameOk = !nameSub || strstr(lp, nameSub);
                    if ((!typeFilter || (tn[0] && strstr(tn, typeFilter))) && nameOk)
                        logFn("  [prop] %s @ +0x%X (%s)\n", pn, off, tn);
                }
                fld = dma.Read<uint64_t>(fld + OFF_FFIELD_NEXT);
                n++;
            }
            ustruct = dma.Read<uint64_t>(ustruct + OFF_USTRUCT_SUPER);
        }
    }

    // UStruct+0x78=ChildProperties → FField リスト (+0x20 Next / +0x28 NamePrivate)
    // から name の FProperty+0x4C Offset_Internal を返す (SuperStruct+0x40, 最大10段)
    int FindPropOff(DMA& dma, uint64_t ustruct, const char* name) {
        std::set<uint64_t> seen;
        for (int pass = 0; pass < 10 && okPtr(ustruct); pass++) {
            if (!seen.insert(ustruct).second) break;
            uint64_t fld = dma.Read<uint64_t>(ustruct + OFF_USTRUCT_PROPS);
            std::set<uint64_t> fseen;
            int n = 0;
            while (okPtr(fld) && n < 300 && fseen.insert(fld).second) {
                char pn[256];
                if (Decode(dma, dma.Read<uint32_t>(fld + OFF_FFIELD_NAME), pn, sizeof(pn)) &&
                    !strcmp(pn, name))
                    return dma.Read<int32_t>(fld + OFF_FPROP_OFFSET);
                fld = dma.Read<uint64_t>(fld + OFF_FFIELD_NEXT);
                n++;
            }
            ustruct = dma.Read<uint64_t>(ustruct + OFF_USTRUCT_SUPER);
        }
        return -1;
    }

private:
    struct PoolCand { uint64_t va, b0; uint32_t curBlk, curCur; };

    // [lo,hi) を 1MB チャンクで読み FNamePool 構造を探す
    bool ScanRange(DMA& dma, uint64_t lo, uint64_t hi,
                   void(*logFn)(const char*, ...)) {
        const uint64_t CH = 0x100000;
        std::vector<PoolCand> strictC, looseC;
        std::vector<uint8_t> buf;
        for (uint64_t a = lo; a + 0x20 <= hi; a += CH) {
            uint64_t rem = hi - a;
            DWORD want = (DWORD)(rem < CH ? rem : CH), got = 0;
            buf.assign(want, 0);   // 未マップページは0のまま → 誤マッチしない
            BOOL okRead = VMMDLL_MemReadEx(dma.h, dma.pid, a, buf.data(), want, &got, 0);
            if (!okRead && got == 0) continue;
            // 部分読み取り(未マップ混在)でも want まで走査する
            for (size_t o = 0; o + 0x20 <= want; o += 8) {
                uint32_t curBlk = *(uint32_t*)&buf[o + 8];
                uint32_t curCur = *(uint32_t*)&buf[o + 12];
                uint64_t b0 = *(uint64_t*)&buf[o + 16];
                uint64_t b1 = *(uint64_t*)&buf[o + 24];
                // 厳密: curBlk>=1, curCur<=0x40000, b0/b1 heap ptr (奇数flag無し・異なる)
                if (curBlk >= 1 && curBlk <= 8192 && curCur <= 0x40000 &&
                    okPtr(b0) && !inImg(dma, b0) && okPtr(b1) && !inImg(dma, b1) &&
                    !(b0 & 1) && !(b1 & 1) && b0 != b1) {
                    bool x = true;
                    if (o + 16 + ((size_t)curBlk + 2) * 8 <= want) {
                        uint64_t bn  = *(uint64_t*)&buf[o + 16 + (size_t)curBlk * 8];
                        uint64_t bn1 = *(uint64_t*)&buf[o + 16 + ((size_t)curBlk + 1) * 8];
                        x = okPtr(bn) && !inImg(dma, bn) && bn1 == 0;
                    }
                    if (x) { strictC.push_back({ a + o, b0, curBlk, curCur }); continue; }
                }
                // 緩め: b0 が page-aligned heap ptr
                if (curBlk <= 8192 && curCur <= 0x40000 &&
                    okPtr(b0) && !inImg(dma, b0) && !(b0 & 0xFFF) &&
                    (curBlk == 0 ? b1 == 0
                                 : okPtr(b1) && !inImg(dma, b1) && !(b1 & 0xFFF))) {
                    looseC.push_back({ a + o, b0, curBlk, curCur });
                }
            }
        }
        if (VerifyCands(dma, strictC, logFn)) return true;
        if (!looseC.empty() && VerifyCands(dma, looseC, logFn)) return true;
        return false;
    }

    // 候補を 512件/batch の scatter で b0 先頭64byteを読み "\x00\x01None" 検証
    bool VerifyCands(DMA& dma, const std::vector<PoolCand>& cands,
                     void(*logFn)(const char*, ...)) {
        int diagShown = 0;
        for (size_t i = 0; i < cands.size(); i += 512) {
            size_t n = cands.size() - i;
            if (n > 512) n = 512;
            VMMDLL_SCATTER_HANDLE s = dma.ScatterBegin();
            if (!s) return false;
            std::vector<std::array<uint8_t, 64>> smp(n);
            for (size_t j = 0; j < n; j++)
                DMA::ScatterAdd(s, cands[i + j].b0, smp[j].data(), 64);
            DMA::ScatterExec(s);
            DMA::ScatterEnd(s);
            for (size_t j = 0; j < n; j++) {
                const PoolCand& c = cands[i + j];
                if (IsNoneBlock(smp[j].data())) {
                    pool = c.va;
                    poolRva = inImg(dma, c.va) ? c.va - dma.base : 0;
                    if (logFn) logFn("[+] FNamePool = 0x%llx (base+0x%llX) curBlk=%u curCur=0x%X\n",
                        (unsigned long long)pool, (unsigned long long)poolRva,
                        c.curBlk, c.curCur);
                    return true;
                }
                // カスタムヘッダ/CasePreserving 診断: 64byte内に "None" を含む候補 (最大5件)
                if (logFn && diagShown < 5) {
                    for (int k = 0; k + 4 <= 64; k++) {
                        if (!memcmp(&smp[j][k], "None", 4)) {
                            char hex[24 * 3 + 1]; int hl = 0;
                            for (int b = 0; b < 24; b++)
                                hl += sprintf(hex + hl, "%02X ", smp[j][b]);
                            logFn("  [fname-diag] 'None'@+%d in b0 of VA=0x%llx (base+0x%llX): %s\n",
                                k, (unsigned long long)c.va,
                                (unsigned long long)(c.va - dma.base), hex);
                            diagShown++;
                            break;
                        }
                    }
                }
            }
        }
        return false;
    }
};
