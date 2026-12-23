// verify_offsets — DMA connect & verify offset chain step by step
// run while in training range / match. output: console + verify_offsets.log
#include <cstdio>
#include <cstdarg>
#include <ctime>
#include <cmath>
#include "..\src\dma.h"
#include <cstring>
#include "..\src\math.h"
#include "..\src\offsets.h"

static DMA dma;
static FILE* g_logFile = nullptr;
struct Hdr { uint64_t p; uint32_t c, m; };

// console + file tee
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

int main(int argc, char** argv) {
    g_logFile = fopen("verify_offsets.log", "a");
    if (g_logFile) {
        time_t t = time(nullptr);
        fprintf(g_logFile, "\n===== %s", ctime(&t));
    }
    if (!dma.Init("Strinova-Win64-Shipping.exe")) {
        Log("[!] attach failed - check FPGA usb/driver and game running\n");
        return 1;
    }
    Log("[+] pid=%lu base=0x%llx\n", dma.pid, dma.base);

    // ===== 1. GWorld — 候補を自動で試す =====
    uint64_t world = 0;
    for (uint64_t cand : { 0x6FDB6D8ull, 0x74E77D0ull, Off::GWorld }) {
        uint64_t w = dma.Read<uint64_t>(dma.base + cand);
        Log("GWorld  @ base+0x%llx -> 0x%llx %s\n", (unsigned long long)cand,
            (unsigned long long)w, ok(w) ? "OK" : "NG");
        if (ok(w)) { world = w; Off::GWorld = cand; break; }
    }
    if (!world) {
        Log("  all GWorld candidates failed. run find_offsets again.\n");
        return 1;
    }

    uint64_t gs  = dma.Read<uint64_t>(world + Off::W_GameState);
    uint64_t gi  = dma.Read<uint64_t>(world + Off::W_GameInstance);
    uint64_t lvl = dma.Read<uint64_t>(world + Off::W_PersistentLevel);
    Log("  GameState=0x%llx  GameInstance=0x%llx  PersistentLevel=0x%llx\n",
        (unsigned long long)gs, (unsigned long long)gi, (unsigned long long)lvl);

    // ===== 2. local player =====
    uint64_t lpArr = dma.Read<uint64_t>(gi + Off::GI_LocalPlayers);
    uint64_t local = dma.Read<uint64_t>(lpArr);
    uint64_t pc    = dma.Read<uint64_t>(local + Off::LP_Controller);
    uint64_t pawn  = dma.Read<uint64_t>(pc + Off::PC_AckPawn);
    uint64_t cam   = dma.Read<uint64_t>(pc + Off::PC_CameraManager);
    Log("LocalPlayer=0x%llx  Controller=0x%llx\n",
        (unsigned long long)local, (unsigned long long)pc);
    Log("  myPawn=0x%llx  CamManager=0x%llx\n",
        (unsigned long long)pawn, (unsigned long long)cam);

    uint64_t pov = cam + Off::CM_POV;
    FVector cl = dma.Read<FVector>(pov);
    FRotator cr = dma.Read<FRotator>(pov + 0xC);
    float fov = dma.Read<float>(pov + 0x18);
    Log("  CamLoc=(%.0f,%.0f,%.0f) Rot=(%.1f,%.1f,%.1f) FOV=%.1f %s\n",
        cl.x, cl.y, cl.z, cr.Pitch, cr.Yaw, cr.Roll, fov,
        (fov > 20 && fov < 170) ? "OK" : "<- FOV NG!");

    // ===== 3. PlayerArray =====
    auto arr = dma.Read<Hdr>(gs + Off::GS_PlayerArray);
    Log("PlayerArray count=%u ptr=0x%llx %s\n", arr.c, (unsigned long long)arr.p,
        (arr.c > 0 && arr.c < 64) ? "OK" : "<- NG!");
    if (arr.c == 0 || arr.c > 64) return 1;
    auto pss = dma.ReadArray<uint64_t>(arr.p, arr.c);

    // ===== 4. ComponentToWorld auto-detect: Trans≈RelativeLocation を直接検索 =====
    uint64_t myRoot = dma.Read<uint64_t>(pawn + Off::A_RootComponent);
    FVector myRel = dma.Read<FVector>(myRoot + Off::SC_RelativeLocation);
    Log("\nmyRoot=0x%llx RelativeLocation=(%.0f,%.0f,%.0f)\n",
        (unsigned long long)myRoot, myRel.x, myRel.y, myRel.z);
    Log("ComponentToWorld scan (quatnorm~1 & scale~1 & trans sane):\n");
    {
        // root+0x40..0x500 を一括読み — FTransform構造(quatnorm~1 & scale~1)を探す
        BYTE rb[0x4C0] = {};
        dma.Read(myRoot + 0x40, rb, sizeof(rb));
        for (size_t i = 0; i + 0x28 <= sizeof(rb); i += 4) {
            float* q = (float*)&rb[i];
            float qn = q[0]*q[0]+q[1]*q[1]+q[2]*q[2]+q[3]*q[3];
            if (fabsf(qn - 1.f) > 0.05f) continue;
            float* s = (float*)&rb[i + 0x1C];
            if (fabsf(s[0]-1.f) > 0.2f || fabsf(s[1]-1.f) > 0.2f) continue;
            FVector* t = (FVector*)&rb[i + 0x10];
            if (!std::isfinite(t->x)) continue;
            float dx=t->x-myRel.x, dy=t->y-myRel.y, dz=t->z-myRel.z;
            float d = sqrtf(dx*dx+dy*dy+dz*dz);
            Log("  +0x%llX: trans=(%.0f,%.0f,%.0f) d=%.0f scale=(%.2f,%.2f,%.2f) qn=%.3f %s\n",
                (unsigned long long)(0x40+i), t->x, t->y, t->z, d,
                s[0], s[1], s[2], qn, d < 5.f ? "<- LIKELY!" : "");
        }
    }

    // ===== 4a2. ワールド座標vec3直接スキャン (root/headComp/mesh) =====
    // 構造条件なしで「自分の座標 or 頭の高さ付近のvec3」を探す。
    // ヒットしたオフセット = ComponentToWorld.translation or キャッシュされたワールド座標
    {
        Log("\nWorldPos vec3 scan (root/headComp/mesh):\n");
        uint64_t myMesh = dma.Read<uint64_t>(pawn + Off::AC_Mesh);
        uint64_t myHC  = dma.Read<uint64_t>(pawn + Off::CY_BigHeadBoneComp);
        struct ScanObj { const char* name; uint64_t obj; FVector ref; float maxd; };
        FVector headRef = myRel + FVector{ 0, 0, 160 };
        ScanObj objs[3] = {
            { "root",     myRoot, myRel,   60.f  },
            { "mesh",     myMesh, myRel,   60.f  },
            { "headComp", myHC,   headRef, 100.f },
        };
        for (auto& o : objs) {
            if (!o.obj) { Log("  %s: ptr=0\n", o.name); continue; }
            Log("  -- %s=0x%llx ref=(%.0f,%.0f,%.0f) maxd=%.0f\n",
                o.name, (unsigned long long)o.obj, o.ref.x, o.ref.y, o.ref.z, o.maxd);
            static BYTE vb[0x4C0];
            memset(vb, 0, sizeof(vb));
            dma.Read(o.obj + 0x40, vb, sizeof(vb));
            for (size_t i = 0; i + 0xC <= sizeof(vb); i += 4) {
                float* f = (float*)&vb[i];
                if (!std::isfinite(f[0]) || !std::isfinite(f[1]) || !std::isfinite(f[2])) continue;
                float dx = f[0]-o.ref.x, dy = f[1]-o.ref.y, dz = f[2]-o.ref.z;
                float d = sqrtf(dx*dx+dy*dy+dz*dz);
                if (d > o.maxd) continue;
                Log("    +0x%llX: (%.1f,%.1f,%.1f) d=%.1f\n",
                    (unsigned long long)(0x40+i), f[0], f[1], f[2], d);
            }
        }
    }

    // ===== 4b. Camera auto-scan: CamManager+0x1800..0x2200 で自機近傍座標+FOV検索 =====
    {
        Log("\nCamera scan (loc near player + rot sane + fov 60-130):\n");
        BYTE cb[0x1C00] = {};
        dma.Read(cam + 0x800, cb, sizeof(cb));
        for (size_t i = 0; i + 0x1C <= sizeof(cb); i += 4) {
            FVector* p = (FVector*)&cb[i];
            if (!std::isfinite(p->x) || !std::isfinite(p->y) || !std::isfinite(p->z)) continue;
            float dx = p->x - myRel.x, dy = p->y - myRel.y, dz = p->z - myRel.z;
            float d = sqrtf(dx*dx+dy*dy+dz*dz);
            if (d > 2500.f) continue;
            // 後方にrotation(pitch,yaw ±180以内)とfov(60-130)
            for (size_t j = i + 0xC; j + 0x10 <= sizeof(cb) && j < i + 0x30; j += 4) {
                float* r = (float*)&cb[j];
                float pitch = r[0], yaw = r[1], fov = 0;
                if (fabsf(pitch) > 180.f || fabsf(yaw) > 180.f) continue;
                // fovはrotation直後
                for (size_t k = j + 8; k + 4 <= sizeof(cb) && k <= j + 0x10; k += 4) {
                    float f = *(float*)&cb[k];
                    if (f >= 60.f && f <= 130.f) { fov = f;
                        Log("  POV=+0x%llX: loc=(%.0f,%.0f,%.0f) d=%.0f pitch=%.1f yaw=%.1f fov=%.1f\n",
                            (unsigned long long)(0x800+i), p->x, p->y, p->z, d, pitch, yaw, fov);
                        k = j + 0x10; j = i + 0x30; // 内側ループ抜け
                        break;
                    }
                }
            }
        }
    }

    // ===== 4c. team/life 自動スキャン (pawn+0x840..0x900) =====
    {
        Log("\nTeam scan (pawn+0x840..0x900, byte values 1-8 with split):\n");
        // 全プレイヤーのpawnを先に確保
        std::vector<uint64_t> pawns;
        for (uint32_t i = 0; i < arr.c && i < 20; i++) {
            if (!pss[i]) continue;
            uint64_t pw = dma.Read<uint64_t>(pss[i] + Off::PS_PawnPrivate);
            if (pw) pawns.push_back(pw);
        }
        // 各pawnから 0x800..0x900 を一括読み
        std::vector<std::vector<BYTE>> blk(pawns.size());
        for (size_t i = 0; i < pawns.size(); i++) {
            blk[i].resize(0x100);
            dma.Read(pawns[i] + 0x800, blk[i].data(), 0x100);
        }
        for (size_t off = 0; off < 0x100; off++) {
            int vals[16] = {};
            int distinct = 0, okCnt = 0;
            bool seen[256] = {};
            for (size_t i = 0; i < pawns.size(); i++) {
                int v = blk[i][off];
                if (v >= 1 && v <= 8) okCnt++;
                if (!seen[v]) { seen[v] = true; distinct++; }
            }
            // 全員が1-8の範囲 かつ 2-4種類に分かれる
            if (okCnt == (int)pawns.size() && distinct >= 2 && distinct <= 4) {
                Log("  +0x%llX: values", (unsigned long long)(0x800 + off));
                for (size_t i = 0; i < pawns.size(); i++) Log(" %d", blk[i][off]);
                Log("\n");
            }
        }
        Log("LifeState scan (ptr@0x840..0x8C0 -> int@+0x368 in 1..6):\n");
        for (size_t off = 0; off < 0x100; off += 8) {
            uint64_t p = *(uint64_t*)&blk[0][off];
            if (!ok(p)) continue;
            int v = dma.Read<int>(p + 0x368);
            if (v >= 1 && v <= 6)
                Log("  pawn+0x%llX -> obj 0x%llx int@0x368=%d\n",
                    (unsigned long long)(0x800+off), (unsigned long long)p, v);
        }
        // life全員確認 (pawn+0x800 -> obj+0x368)
        Log("LifeState per-player check (pawn+0x800):\n");
        for (size_t i = 0; i < pawns.size(); i++) {
            uint64_t lsc = *(uint64_t*)&blk[i][0];
            if (!ok(lsc)) { Log("  p%zu: no obj\n", i); continue; }
            int v = dma.Read<int>(lsc + 0x368);
            Log("  p%zu: life=%d\n", i, v);
        }

        // ===== PlayerState側でチームスキャン (CampID等) =====
        Log("\nPlayerState team scan (ps+0x200..0x600, byte 1-8, 2-4 groups):\n");
        std::vector<std::vector<BYTE>> pb(pawns.size());
        for (size_t i = 0; i < pawns.size(); i++) {
            pb[i].resize(0x400);
            dma.Read(pss[i] + 0x200, pb[i].data(), 0x400);
        }
        for (size_t off = 0; off < 0x400; off++) {
            int okCnt = 0, distinct = 0;
            bool seen[256] = {};
            for (size_t i = 0; i < pawns.size(); i++) {
                int v = pb[i][off];
                if (v >= 1 && v <= 8) okCnt++;
                if (!seen[v]) { seen[v] = true; distinct++; }
            }
            if (okCnt == (int)pawns.size() && distinct >= 2 && distinct <= 4) {
                Log("  ps+0x%llX:", (unsigned long long)(0x200 + off));
                for (size_t i = 0; i < pawns.size(); i++) Log(" %d", pb[i][off]);
                Log("\n");
            }
        }
        // int32版も (CampIDがint32の場合)
        Log("PlayerState team scan int32 (ps+0x200..0x600, val 1-8):\n");
        for (size_t off = 0; off < 0x400; off += 4) {
            int okCnt = 0, distinct = 0;
            bool seen[16] = {};
            for (size_t i = 0; i < pawns.size(); i++) {
                int v = *(int32_t*)&pb[i][off];
                if (v >= 1 && v <= 8) okCnt++;
                if (v >= 0 && v < 16 && !seen[v]) { seen[v] = true; distinct++; }
            }
            if (okCnt == (int)pawns.size() && distinct >= 2 && distinct <= 4) {
                Log("  ps+0x%llX:", (unsigned long long)(0x200 + off));
                for (size_t i = 0; i < pawns.size(); i++) Log(" %d", *(int32_t*)&pb[i][off]);
                Log("\n");
            }
        }
    }
    {
        // ===== ASC旧スキャン =====
        std::vector<uint64_t> pawns;
        auto arr2 = dma.Read<Hdr>(gs + Off::GS_PlayerArray);
        auto pss2 = dma.ReadArray<uint64_t>(arr2.p, arr2.c);
        for (uint32_t i = 0; i < arr2.c && i < 20; i++) {
            if (!pss2[i]) continue;
            uint64_t pw = dma.Read<uint64_t>(pss2[i] + Off::PS_PawnPrivate);
            if (pw) pawns.push_back(pw);
        }
        std::vector<BYTE> blk0(0x100);
        if (!pawns.empty()) dma.Read(pawns[0] + 0x800, blk0.data(), 0x100);
        Log("ASC scan (ptr@0x840..0x8C0 -> TArray@+0x1C0 count 1-32):\n");
        for (size_t off = 0; off < 0x100; off += 8) {
            uint64_t p = *(uint64_t*)&blk0[off];
            if (!ok(p)) continue;
            auto ah = dma.Read<Hdr>(p + 0x1C0);
            if (ah.p && ah.c >= 1 && ah.c <= 32) {
                // attribute set内にhealthっぽいfloat(50-500)があるか
                auto attrs = dma.ReadArray<uint64_t>(ah.p, ah.c);
                for (uint32_t a = 0; a < ah.c; a++) {
                    if (!attrs[a]) continue;
                    float buf[0x40];
                    dma.Read(attrs[a], buf, sizeof(buf));
                    for (int fi = 0; fi + 1 < 0x40; fi++) {
                        if (buf[fi] >= 50.f && buf[fi] <= 500.f &&
                            fabsf(buf[fi] - buf[fi+1]) < 0.01f) {
                            Log("  pawn+0x%llX ASC: attr[%u]+0x%x = %.0f/%.0f  <- Health?\n",
                                (unsigned long long)(0x800+off), a, fi*4, buf[fi], buf[fi+1]);
                            break;
                        }
                    }
                }
            }
        }
    }

    // ===== 5. player table =====
    Log("\n%-4s %-12s %-4s %-5s %-10s %-6s %s\n",
        "idx", "pawn", "team", "life", "hp/max", "paper", "pos");
    for (uint32_t i = 0; i < arr.c && i < 20; i++) {
        if (!pss[i]) continue;
        uint64_t pw = dma.Read<uint64_t>(pss[i] + Off::PS_PawnPrivate);
        if (!pw) { Log("%-4d (no pawn)\n", i); continue; }
        uint64_t root = dma.Read<uint64_t>(pw + Off::A_RootComponent);
        uint64_t lsc  = dma.Read<uint64_t>(pw + Off::CY_LifeStateComponent);
        uint64_t asc  = dma.Read<uint64_t>(pw + Off::CY_AbilitySystem);
        uint64_t hc   = dma.Read<uint64_t>(pw + Off::CY_BigHeadBoneComp);
        uint8_t  team = dma.Read<uint8_t>(pw + Off::CY_AttributeTeamID);
        uint8_t  f2d  = dma.Read<uint8_t>(pw + Off::CY_Flags2D);
        int      life = lsc ? dma.Read<int>(lsc + Off::LS_RunningStateType) : -1;
        FVector  pos  = root ? dma.Read<FVector>(root + Off::SC_RelativeLocation) : FVector{};
        float hp = -1, hpmax = -1;
        if (asc) {
            auto ah = dma.Read<Hdr>(asc + Off::ASC_SpawnedAttributes);
            if (ah.p && ah.c < 32) {
                auto attrs = dma.ReadArray<uint64_t>(ah.p, ah.c);
                for (uint32_t a = 0; a < ah.c; a++) {
                    float mx = attrs[a] ? dma.Read<float>(attrs[a] + Off::AS_HealthMax) : 0;
                    if (mx >= 10 && mx <= 1000) {
                        hpmax = mx; hp = dma.Read<float>(attrs[a] + Off::AS_Health); break;
                    }
                }
            }
        }
        Log("%-4d 0x%-10llx %-4d %-5d %4.0f/%-6.0f 0x%-4x (%.0f,%.0f,%.0f)%s\n",
            i, (unsigned long long)pw, team, life, hp, hpmax, f2d,
            pos.x, pos.y, pos.z, pw == pawn ? " <- ME" : "");
        if (hc && Off::SC_ComponentToWorld) {
            FTransform ht = dma.Read<FTransform>(hc + Off::SC_ComponentToWorld);
            Log("      headComp trans=(%.0f,%.0f,%.0f)\n",
                ht.Translation.x, ht.Translation.y, ht.Translation.z);
        }
    }
    Log("\n[+] done. if values look sane -> copy ComponentToWorld offset into src/offsets.h\n");
    Log("[+] sanity guide: life 1-3 alive / 4 downed / 5 dead, hpmax usually 100-150,\n");
    Log("    positions within map bounds, team values consistent per player.\n");

    if (g_logFile) fclose(g_logFile);
    return 0;
}
