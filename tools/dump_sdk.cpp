// dump_sdk — DMA経由でUE4リフレクションを歩いてプロパティdump
// 目的: AttributeSetの HP/Shield フィールドを「名前で」特定する
//   pawn -> ASC -> SpawnedAttributes[] -> 各 UAttributeSet
//   -> class名 + ChildProperties全列挙 (name/type/offset/value)
// 実行: マッチ中に起動。出力: console + dump_sdk.log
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
#include "..\src\dma.h"
#include "..\src\math.h"
#include "..\src\offsets.h"
#include "..\src\fname.h"

static DMA dma;
static FILE* g_log = nullptr;

static void Log(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    if (g_log) { va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap); fflush(g_log); }
}
static bool ok(uint64_t p) { return p > 0x10000 && p < 0x800000000000; }
struct Hdr { uint64_t p; uint32_t c, m; };

// ---- FName decode / リフレクション (src/fname.h 共用実装) ----
static FNameDecoder g_fn;
static bool DecFName(uint32_t idx, char* out, int outsz) { return g_fn.Decode(dma, idx, out, outsz); }
static bool ClassName(uint64_t obj, char* out, int outsz) { return g_fn.ClassName(dma, obj, out, outsz); }

// ---- UStructプロパティ列挙 (Strinova実レイアウト: FNameDecoder::OFF_*) ----
// UStruct+0x78 = ChildProperties (FField*先頭) / UStruct+0x40 = SuperStruct
// FField: +0x08 FFieldClass* / +0x20 Next / +0x28 FName / FProperty: +0x3C size +0x4C offset
// 名前でプロパティ検索 (super chain込み) → offset返す (見つからなければ-1)
static int FindPropOff(uint64_t ustruct, const char* name) { return g_fn.FindPropOff(dma, ustruct, name); }
static void DumpProps(uint64_t ustruct, const char* tag, int depth = 0) {
    std::set<uint64_t> seen;
    for (int pass = 0; pass < 8 && ok(ustruct); pass++) {   // super chainも辿る
        if (seen.count(ustruct)) break;
        seen.insert(ustruct);
        char cn[128] = { 0 };
        DecFName(dma.Read<uint32_t>(ustruct + 0x18), cn, sizeof(cn));  // UStruct自身の名前
        Log("  %sclass \"%s\" (0x%llx) props:\n", tag, cn[0] ? cn : "?",
            (unsigned long long)ustruct);
        uint64_t fld = dma.Read<uint64_t>(ustruct + FNameDecoder::OFF_USTRUCT_PROPS);
        int n = 0;
        std::set<uint64_t> fseen;
        while (ok(fld) && n < 200 && !fseen.count(fld)) {
            fseen.insert(fld);
            uint64_t fcls = dma.Read<uint64_t>(fld + FNameDecoder::OFF_FFIELD_CLASS);
            char tn[64] = { 0 }, pn[128] = { 0 };
            if (ok(fcls)) DecFName(dma.Read<uint32_t>(fcls + 0x00), tn, sizeof(tn));
            DecFName(dma.Read<uint32_t>(fld + FNameDecoder::OFF_FFIELD_NAME), pn, sizeof(pn));
            int32_t  off  = dma.Read<int32_t>(fld + FNameDecoder::OFF_FPROP_OFFSET);
            uint32_t esz  = dma.Read<uint32_t>(fld + FNameDecoder::OFF_FPROP_ELEMSIZE);
            if (pn[0])
                Log("    +0x%03X  %-24s %-16s (esz=%u)\n", off, pn, tn, esz);
            fld = dma.Read<uint64_t>(fld + FNameDecoder::OFF_FFIELD_NEXT);
            n++;
        }
        ustruct = dma.Read<uint64_t>(ustruct + FNameDecoder::OFF_USTRUCT_SUPER);
        if (ustruct) Log("  %s-- super --\n", tag);
    }
}

int main(int argc, char** argv) {
    g_log = fopen("dump_sdk.log", "w");
    time_t t = time(nullptr);
    Log("===== dump_sdk %s", ctime(&t));
    if (!dma.Init("Strinova-Win64-Shipping.exe")) {
        Log("[!] attach failed\n"); return 1;
    }
    Log("[+] pid=%lu base=0x%llx\n", dma.pid, dma.base);

    // FNamePool — FNameDecoder が hint直接検証→.data構造スキャンで自動特定
    if (!g_fn.Init(dma, Off::GNames, Off::GObjects, Log)) {
        Log("[!] FNamePool not found\n"); return 1;
    }
    Log("[+] FNamePool @ 0x%llx\n", (unsigned long long)g_fn.pool);

    // world chain
    uint64_t world = dma.Read<uint64_t>(dma.base + Off::GWorld);
    uint64_t gs  = dma.Read<uint64_t>(world + Off::W_GameState);
    uint64_t gi  = dma.Read<uint64_t>(world + Off::W_GameInstance);
    uint64_t lpArr = dma.Read<uint64_t>(gi + Off::GI_LocalPlayers);
    uint64_t pc    = dma.Read<uint64_t>(dma.Read<uint64_t>(lpArr) + Off::LP_Controller);
    uint64_t myPawn = dma.Read<uint64_t>(pc + Off::PC_AckPawn);
    auto arr = dma.Read<Hdr>(gs + Off::GS_PlayerArray);
    if (!arr.p || !arr.c || arr.c > 64) { Log("[!] PlayerArray\n"); return 1; }
    auto pss = dma.ReadArray<uint64_t>(arr.p, arr.c);
    Log("[+] players=%u  myPawn=0x%llx\n", arr.c, (unsigned long long)myPawn);

    // class sanity
    {
        char tn[128] = { 0 };
        ClassName(gs, tn, sizeof(tn));
        Log("  GameState class = \"%s\"\n", tn);
    }

    // ---- 全員のpawn取得 ----
    struct P { uint64_t ps, pawn, asc; };
    std::vector<P> pl;
    for (auto ps : pss) {
        P p{}; p.ps = ps;
        p.pawn = dma.Read<uint64_t>(ps + Off::PS_PawnPrivate);
        if (!ok(p.pawn)) continue;
        p.asc = dma.Read<uint64_t>(p.pawn + Off::CY_AbilitySystem);
        pl.push_back(p);
    }

    // ============================================================
    // 1. 自分のAttributeSet詳細dump (class名 + 全property + 値)
    // ============================================================
    Log("\n===== [1] MY AttributeSet dump =====\n");
    for (auto& p : pl) {
        if (p.pawn != myPawn) continue;
        char cn[128] = { 0 };
        ClassName(p.pawn, cn, sizeof(cn));
        Log("my pawn class = \"%s\"  asc=0x%llx\n", cn, (unsigned long long)p.asc);
        if (!ok(p.asc)) { Log("  no ASC\n"); break; }
        // ASC自身のクラスdumpも (SpawnedAttributesの本当のオフセットを名前で確認)
        Log("  -- ASC class props (SpawnedAttributes確認) --\n");
        uint64_t ascCls = dma.Read<uint64_t>(p.asc + 0x10);
        DumpProps(ascCls, "  ASC ");
        auto ah = dma.Read<Hdr>(p.asc + Off::ASC_SpawnedAttributes);
        Log("  SpawnedAttributes: cnt=%u ptr=0x%llx\n", ah.c,
            (unsigned long long)ah.p);
        if (!ok(ah.p) || !ah.c || ah.c > 64) break;
        auto sets = dma.ReadArray<uint64_t>(ah.p, ah.c);
        for (uint32_t i = 0; i < ah.c; i++) {
            if (!ok(sets[i])) continue;
            char acn[128] = { 0 };
            ClassName(sets[i], acn, sizeof(acn));
            Log("  == attr[%u] = 0x%llx  class \"%s\" ==\n", i,
                (unsigned long long)sets[i], acn);
            uint64_t cls = dma.Read<uint64_t>(sets[i] + 0x10);
            DumpProps(cls, "     ");
            // 値ダンプ: FGameplayAttributeData = {float base; float cur}
            // 全propertyのfloat値を列挙 (0x20..0x200)
            static BYTE vb[0x200];
            if (dma.Read(sets[i] + 0x20, vb, sizeof(vb))) {
                Log("     -- floats in attr (off: base/cur pairs) --\n");
                for (int o = 0; o + 8 <= 0x200; o += 4) {
                    float a = *(float*)&vb[o], b = *(float*)&vb[o + 4];
                    if (!std::isfinite(a) || !std::isfinite(b)) continue;
                    if (a < 0.f || a > 10000.f) continue;
                    if (fabsf(a) < 0.01f && fabsf(b) < 0.01f) continue;
                    Log("       +0x%03X: %.2f / %.2f\n", 0x20 + o, a, b);
                }
            }
        }
        break;
    }

    // ============================================================
    // 2. 全員のattrクラス名対照表 (インデックスが全員一致するか)
    // ============================================================
    Log("\n===== [2] attr index x class matrix (all players) =====\n");
    {
        int pi = 0;
        for (auto& p : pl) {
            char cn[128] = { 0 };
            ClassName(p.pawn, cn, sizeof(cn));
            Log("player#%d pawn=\"%s\"%s  attrs: ", pi++, cn,
                p.pawn == myPawn ? " [ME]" : "");
            if (!ok(p.asc)) { Log("(no asc)\n"); continue; }
            auto ah = dma.Read<Hdr>(p.asc + Off::ASC_SpawnedAttributes);
            if (!ok(ah.p) || !ah.c || ah.c > 64) { Log("(bad arr)\n"); continue; }
            auto sets = dma.ReadArray<uint64_t>(ah.p, ah.c);
            Log("[%u] ", ah.c);
            for (uint32_t i = 0; i < ah.c; i++) {
                if (!ok(sets[i])) { Log("? "); continue; }
                char acn[64] = { 0 };
                ClassName(sets[i], acn, sizeof(acn));
                Log("%d:%s ", i, acn);
            }
            Log("\n");
        }
    }

    // ============================================================
    // 2.5 武器/リコイルチェーン — 名前ベースで実オフセットを解決
    //   pawn.InventoryComponent -> CurrentWeapon -> AttackComponent
    //   -> RecoilProcessor (FCyRecoilProcessor)
    //   ※ SDK(旧build): InvComp@0x7C8 CurWeapon@0x15C0 Attack@0x898 RP@0x608
    // ============================================================
    Log("\n===== [2.5] weapon/recoil chain (name-resolved) =====\n");
    int lscOff = -1;   // [4] の LifeStateComponent 実オフセット ([2.5]で解決)
    for (auto& p : pl) {
        if (p.pawn != myPawn) continue;
        uint64_t pcls = dma.Read<uint64_t>(p.pawn + 0x10);

        int invOff = FindPropOff(pcls, "InventoryComponent");
        Log("pawn.InventoryComponent   = +0x%X\n", invOff);
        // 他チェーン確認用も一緒に (lscOffは[4]で使う)
        Log("pawn.LifeComponent        = +0x%X\n", FindPropOff(pcls, "LifeComponent"));
        lscOff = FindPropOff(pcls, "LifeStateComponent");
        Log("pawn.LifeStateComponent   = +0x%X\n", lscOff);
        Log("pawn.AbilitySystem        = +0x%X\n", FindPropOff(pcls, "AbilitySystem"));
        Log("pawn.ValidAbilitySystem   = +0x%X\n", FindPropOff(pcls, "ValidAbilitySystem"));
        Log("pawn.BasePlayerState      = +0x%X\n", FindPropOff(pcls, "BasePlayerState"));
        Log("pawn.AttributeTeamID      = +0x%X\n", FindPropOff(pcls, "AttributeTeamID"));
        Log("pawn.bWantsToWalk2D       = +0x%X\n", FindPropOff(pcls, "bWantsToWalk2D"));
        Log("pawn.bSimulatedProxyWalk2D= +0x%X\n", FindPropOff(pcls, "bSimulatedProxyWalk2D"));
        if (invOff < 0) { Log("[!] InventoryComponent not found\n"); break; }

        uint64_t inv = dma.Read<uint64_t>(p.pawn + invOff);
        if (!ok(inv)) { Log("[!] InventoryComponent null\n"); break; }
        uint64_t icls = dma.Read<uint64_t>(inv + 0x10);
        char icn[128] = { 0 }; ClassName(inv, icn, sizeof(icn));
        Log("  inv=0x%llx class=\"%s\"\n", (unsigned long long)inv, icn);

        int curOff = FindPropOff(icls, "CurrentWeapon");
        Log("inventory.CurrentWeapon   = +0x%X\n", curOff);
        if (curOff < 0) break;
        uint64_t wep = dma.Read<uint64_t>(inv + curOff);
        if (!ok(wep)) { Log("[!] CurrentWeapon null (武器持ってない?)\n"); break; }
        uint64_t wcls = dma.Read<uint64_t>(wep + 0x10);
        char wcn[128] = { 0 }; ClassName(wep, wcn, sizeof(wcn));
        Log("  weapon=0x%llx class=\"%s\"\n", (unsigned long long)wep, wcn);

        int atkOff = FindPropOff(wcls, "AttackComponent");
        Log("weapon.AttackComponent    = +0x%X\n", atkOff);
        // 弾薬系も探す
        Log("weapon.AmmoCount          = +0x%X\n", FindPropOff(wcls, "AmmoCount"));
        Log("weapon.CurrentAmmoCount   = +0x%X\n", FindPropOff(wcls, "CurrentAmmoCount"));
        Log("weapon.MagazineAmmoCount  = +0x%X\n", FindPropOff(wcls, "MagazineAmmoCount"));
        if (atkOff < 0) break;
        uint64_t atk = dma.Read<uint64_t>(wep + atkOff);
        if (!ok(atk)) { Log("[!] AttackComponent null\n"); break; }
        uint64_t acls = dma.Read<uint64_t>(atk + 0x10);
        char acn[128] = { 0 }; ClassName(atk, acn, sizeof(acn));
        Log("  attack=0x%llx class=\"%s\"\n", (unsigned long long)atk, acn);

        int rpOff = FindPropOff(acls, "RecoilProcessor");
        Log("attack.RecoilProcessor    = +0x%X\n", rpOff);
        if (rpOff < 0) break;
        uint64_t rp = atk + rpOff;
        // FCyRecoilProcessor 生dump: SDKでは +0x3E8=CurPitch +0x3F0=CurYaw
        // +0x400 PendingRecovery / +0x40C CameraDelta (FRotator)
        // 実ビルドでずれてる可能性 → 0x300..0x480 のfloatを全出し
        Log("  -- RecoilProcessor raw floats (0x300..0x480) --\n");
        static BYTE rb[0x180];
        if (dma.Read(rp + 0x300, rb, sizeof(rb))) {
            for (int o = 0; o + 4 <= 0x180; o += 4) {
                float v = *(float*)&rb[o];
                if (!std::isfinite(v)) continue;
                if (fabsf(v) < 1e-6f || fabsf(v) > 360.f) continue;
                Log("     +0x%03X: %.4f\n", 0x300 + o, v);
            }
        }
        // 連続監視: 撃つとCurrentPitchRecoilが動くはず → 実オフセットをライブ特定
        Log("  -- live watch (fire the weapon! 10 samples x 200ms) --\n");
        std::vector<std::array<BYTE, 0x180>> snap(10);
        for (int i = 0; i < 10; i++) {
            dma.Read(rp + 0x300, snap[i].data(), 0x180);
            Sleep(200);
        }
        for (int o = 0; o + 4 <= 0x180; o += 4) {
            float mn = 1e9f, mx = -1e9f;
            for (int i = 0; i < 10; i++) {
                float v = *(float*)&snap[i][o];
                if (!std::isfinite(v)) { mn = mx = 0; break; }
                if (v < mn) mn = v; if (v > mx) mx = v;
            }
            if (mx - mn > 0.01f && mx - mn < 100.f)
                Log("     +0x%03X: %.3f..%.3f (moving)\n", 0x300 + o, mn, mx);
        }
        break;
    }

    // ============================================================
    // 3. pawnクラス + LifeStateComponent の全プロパティdump
    // ============================================================
    Log("\n===== [3] my pawn class props =====\n");
    for (auto& p : pl) {
        if (p.pawn != myPawn) continue;
        uint64_t cls = dma.Read<uint64_t>(p.pawn + 0x10);
        DumpProps(cls, "  ");
        // LifeStateComponentも ([2.5]のリフレクション解決値を優先)
        uint64_t lscOffEff = lscOff >= 0 ? (uint64_t)lscOff : Off::CY_LifeStateComponent;
        uint64_t lsc = dma.Read<uint64_t>(p.pawn + lscOffEff);
        if (ok(lsc)) {
            char cn[128] = { 0 };
            ClassName(lsc, cn, sizeof(cn));
            Log("\n===== [4] LifeStateComponent \"%s\" props =====\n", cn);
            DumpProps(dma.Read<uint64_t>(lsc + 0x10), "  ");
        }
        break;
    }

    Log("\n[+] done -> dump_sdk.log\n");
    return 0;
}
