// dump_mesh.cpp — マップの静的ジオメトリをDMAで抽出 → strinova_mesh.bin
//   用途: PhysX相当の可視判定用ワールド三角形データ
//   流れ: UWorld->Levels[]->Actors[] -> 各ActorのUSceneComponent再帰
//         -> UStaticMeshComponent -> UStaticMesh -> RenderData(non-reflected)
//         -> LODResources[0] -> PositionVertexBuffer + IndexBuffer (signature scan)
//         -> ComponentToWorld で変換 → world-space 三角形
//   FNamePool は FNameDecoder が .data 構造スキャンで自動特定 (GNames値不要)
//   プロパティオフセットはリフレクションで動的解決 (SDKズレ対策) + fallback
//   同一 UStaticMesh* はローカルジオメトリをキャッシュして再利用 (大幅高速化)
// 使い方: マッチ/マップ内で実行。strinova_off.cfg の c2wOff を再利用する
#include "../src/dma.h"
#include "../src/math.h"
#include "../src/offsets.h"
#include "../src/fname.h"
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <vector>
#include <set>
#include <unordered_map>
#include <cmath>
#include <array>
#include <algorithm>
#include <string>

static DMA dma;
static FILE* g_log = nullptr;
static void Log(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    if (g_log) { va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap); fflush(g_log); }
}
static bool ok(uint64_t a) { return a > 0x10000 && a < 0x7FFFFFFFFFFF; }

static FNameDecoder g_fn;

struct Hdr { uint64_t p; int c; int m; };

// ============================================================
// SDK offsets (Stf SDK UE4.25) — fallback。実行時にリフレクション解決する
// ============================================================
namespace MO {
    constexpr uint64_t World_Levels      = 0x148;  // UWorld::Levels TArray<ULevel*>
    constexpr uint64_t World_PersistLvl  = 0x030;  // UWorld::PersistentLevel
    constexpr uint64_t Level_Actors      = 0x098;  // ULevel::Actors TArray<AActor*>
    constexpr uint64_t Actor_RootComp    = 0x168;  // AActor::RootComponent
    constexpr uint64_t SC_AttachChildren = 0x148;  // USceneComponent::AttachChildren
    constexpr uint64_t SMC_StaticMesh    = 0x4E0;  // UStaticMeshComponent::StaticMesh
    constexpr uint64_t SM_ExtendedBounds = 0x100;  // UStaticMesh::ExtendedBounds (FBoxSphereBounds)
    constexpr uint64_t SM_NavCollision   = 0x140;  // UStaticMesh::NavCollision (RenderDataはこの近辺)
}
static uint64_t g_c2wOff = 0;   // strinova_off.cfg or auto-scan
static uint64_t g_imgEnd = 0;   // exe image end (vtable validation)

// c2wOff を strinova_off.cfg から読む
static void LoadOffCfg() {
    FILE* f = fopen("strinova_off.cfg", "r");
    if (!f) f = fopen("../bin/strinova_off.cfg", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        unsigned long long v;
        if (sscanf(line, "c2wOff=%llx", &v) == 1) g_c2wOff = v;
    }
    fclose(f);
}

// ============================================================
// USceneComponent ワールド変換 (AttachParentチェーン合成):
//   Strinova は ComponentToWorld を非FTransformで保存 (c2w-diagで実測:
//   ブロック内に quat≈1 の FTransform が存在しない)。代わりに
//   RelativeLocation/Rotation/Scale3D を AttachParent まで積み上げて合成。
//   オフセットは SDK値を fallback にリフレクション解決:
//     AttachParent@0x138 RelLoc@0x198 RelRot@0x1A4 RelScale@0x1B0
//   bAbsoluteLocation/Rotation/Scale @0x1D4 bit2/3/4 → そのノードのrel値=world
// ============================================================
static int g_apOff = -1, g_rlOff = -1, g_rrOff = -1, g_rsOff = -1;
static bool g_scResolved = false;

static FQuat RotToQuat(float pitch, float yaw, float roll) {
    const float H = PI / 360.f;
    float SP = sinf(pitch * H), CP = cosf(pitch * H);
    float SY = sinf(yaw * H),   CY = cosf(yaw * H);
    float SR = sinf(roll * H),  CR = cosf(roll * H);
    return {
        CR * SP * SY - SR * CP * CY,
        -CR * SP * CY - SR * CP * SY,
        CR * CP * SY - SR * SP * CY,
        CR * CP * CY + SR * SP * SY
    };
}

static bool GetWorldTransform(uint64_t comp, FTransform& out) {
    uint64_t chain[16]; int n = 0;
    std::set<uint64_t> seen;
    uint64_t node = comp;
    while (ok(node) && n < 16 && seen.insert(node).second) {
        chain[n++] = node;
        uint64_t p = dma.Read<uint64_t>(node + g_apOff);
        if (!ok(p) || p == node) break;
        node = p;
    }
    if (!n) return false;
    FTransform W{};
    W.Rotation = { 0,0,0,1 }; W.Scale3D = { 1,1,1 };
    for (int i = n - 1; i >= 0; i--) {
        FTransform L{};
        FRotator r{};
        if (!dma.Read(chain[i] + g_rlOff, &L.Translation, 12)) return false;
        if (!dma.Read(chain[i] + g_rrOff, &r, 12)) return false;
        if (!dma.Read(chain[i] + g_rsOff, &L.Scale3D, 12)) return false;
        if (!std::isfinite(L.Translation.x) || !std::isfinite(L.Translation.y) || !std::isfinite(L.Translation.z)
            || !std::isfinite(r.Pitch) || !std::isfinite(r.Yaw) || !std::isfinite(r.Roll)
            || !std::isfinite(L.Scale3D.x) || !std::isfinite(L.Scale3D.y) || !std::isfinite(L.Scale3D.z))
            return false;
        L.Rotation = RotToQuat(r.Pitch, r.Yaw, r.Roll);
        uint8_t fl = dma.Read<uint8_t>(chain[i] + 0x1D4);
        if (fl & 0x1C) W = L;                    // bAbsolute* → rel値=world
        else W = TransformMul(W, L);             // world = parent ∘ local
    }
    out = W;
    return true;
}

// 診断: comp+0x100..0x400 を float 4連でダンプして transform の実在位置を目視特定
static void DiagCompBlock(uint64_t comp) {
    uint8_t blk[0x300];
    if (!dma.Read(comp + 0x100, blk, sizeof(blk))) { Log("  [c2w-diag] read fail\n"); return; }
    Log("  [c2w-diag] comp=0x%llx floats:\n", (unsigned long long)comp);
    for (int o = 0; o + 16 <= (int)sizeof(blk); o += 16) {
        float* f = (float*)&blk[o];
        Log("    +0x%03X: %9.3f %9.3f %9.3f %9.3f | raw %08x %08x %08x %08x\n",
            0x100 + o, f[0], f[1], f[2], f[3],
            *(uint32_t*)&blk[o], *(uint32_t*)&blk[o+4],
            *(uint32_t*)&blk[o+8], *(uint32_t*)&blk[o+0xC]);
    }
    // relLoc probe values も出す
    static const uint64_t relOffs[4] = { 0x11C, 0x198, 0x128, 0x134 };
    for (uint64_t ro : relOffs) {
        FVector r;
        dma.Read(comp + ro, &r, 12);
        Log("    relLoc@+0x%llX = %.2f %.2f %.2f\n",
            (unsigned long long)ro, r.x, r.y, r.z);
    }
}

// ============================================================
// StaticMesh LODResources 解析 (signature scan)
// ============================================================
struct MeshGeo {
    std::vector<FVector> verts;   // local space
    std::vector<uint32_t> tris;
    float boundsRadius = 0;
    int src = 0;                  // 1=RenderData, 2=BodySetup(AggGeom)
    bool ok = false;
};
// 同一 UStaticMesh* → ローカルジオメトリ cache (RenderData/VB/IB は1回だけDMA読み)
static std::unordered_map<uint64_t, MeshGeo> g_meshCache;
static int g_bsOff = -2, g_aggOff = -2;   // BodySetup/AggGeom 動的オフセット (-2=未解決)

// PositionVertexBuffer — UE4.25 実レイアウトを優先探索:
//   FPositionVertexBuffer : FVertexBuffer : FRenderResource なので
//   vtable 直後にメンバーが連続する:
//     +0x00 FStaticMeshVertexDataInterface* VertexData (heap, *(vdi+0)=image内vtable)
//     +0x08 uint8* Data (heap, *(vdi+8)==Data)
//     +0x10 uint32 Stride (12/16) / +0x14 uint32 NumVertices (3..5M)
//   見つからなければ旧シグネチャ (vtable@0/stride@8/count@C/vdi@10) にフォールバック
static int FindPositionVB(uint64_t lodr, uint32_t& outStride, uint32_t& outCount, uint64_t& outData) {
    uint8_t blk[0x400];
    if (!dma.Read(lodr, blk, sizeof(blk))) return -1;
    // ---- UE4.25 signature: {vdi, data, stride, count} ----
    for (int o = 0; o + 0x18 <= (int)sizeof(blk); o += 4) {
        uint64_t vdi  = *(uint64_t*)&blk[o];
        uint64_t data = *(uint64_t*)&blk[o + 8];
        int32_t stride = *(int32_t*)&blk[o + 0x10];
        int32_t count  = *(int32_t*)&blk[o + 0x14];
        if (!ok(vdi) || !ok(data)) continue;
        if (stride != 12 && stride != 16) continue;              // FVector (+sometimes pad)
        if (count < 3 || count > 5000000) continue;
        uint64_t vdiVt = dma.Read<uint64_t>(vdi);
        if (vdiVt < dma.base || vdiVt >= g_imgEnd) continue;     // vdi vtable must be in image
        if (dma.Read<uint64_t>(vdi + 8) != data) continue;       // vdi->Data == data
        // 先頭vertexを読んで妥当性 (有限float)
        float tv[3];
        if (!dma.Read(data, tv, sizeof(tv))) continue;
        if (!std::isfinite(tv[0]) || !std::isfinite(tv[1]) || !std::isfinite(tv[2])) continue;
        if (fabsf(tv[0]) > 1e8f || fabsf(tv[1]) > 1e8f || fabsf(tv[2]) > 1e8f) continue;
        outStride = stride; outCount = count; outData = data;
        return o;
    }
    // ---- legacy signature: {vtable, stride@8, count@C, vdi@10} ----
    for (int o = 0; o + 0x18 <= (int)sizeof(blk); o += 4) {
        uint64_t vt = *(uint64_t*)&blk[o];
        if (vt < dma.base || vt >= g_imgEnd) continue;           // vtable must be in image
        int32_t stride = *(int32_t*)&blk[o + 8];
        int32_t count  = *(int32_t*)&blk[o + 0xC];
        if (stride != 12 && stride != 16) continue;
        if (count < 3 || count > 5000000) continue;
        uint64_t vdi = *(uint64_t*)&blk[o + 0x10];
        if (!ok(vdi)) continue;
        uint64_t vdata = dma.Read<uint64_t>(vdi + 8);
        if (!ok(vdata)) continue;
        float tv[3];
        if (!dma.Read(vdata, tv, sizeof(tv))) continue;
        if (!std::isfinite(tv[0]) || !std::isfinite(tv[1]) || !std::isfinite(tv[2])) continue;
        if (fabsf(tv[0]) > 1e8f || fabsf(tv[1]) > 1e8f || fabsf(tv[2]) > 1e8f) continue;
        outStride = stride; outCount = count; outData = vdata;
        return o;
    }
    return -1;
}

// FRawStaticIndexBuffer — UE4.25 実レイアウト:
//   FIndexBuffer : FRenderResource なので vtable から IndexStorage まで 0x20..0x38 離れる。
//   IndexStorage は TResourceArray<uint8> { +0x00 FResourceArrayInterface* vtable,
//   +0x08 Data, +0x10 ArrayNum(bytes), +0x14 ArrayMax(bytes) }。
//   → 「Data/Num/Max」連続パターンで走査し、近傍 (+0x10..+0x38) に
//     CachedNumIndices (bytes == cached*2 or *4) がある箇所を採用する。
static int FindIndexBuffer(uint64_t lodr, uint32_t nverts,
                           uint32_t& outNumIdx, bool& out32, uint64_t& outData) {
    uint8_t blk[0x500];
    if (!dma.Read(lodr, blk, sizeof(blk))) return -1;
    for (int o = 0; o + 0x3C <= (int)sizeof(blk); o += 4) {
        uint64_t stor = *(uint64_t*)&blk[o];
        int32_t bytes = *(int32_t*)&blk[o + 8];
        int32_t maxB  = *(int32_t*)&blk[o + 0xC];
        if (!ok(stor)) continue;
        if (stor >= dma.base && stor < g_imgEnd) continue;       // heap ptr (not in image)
        if (bytes < 6 || bytes > 0x10000000) continue;
        if (bytes > maxB || maxB > 0x20000000) continue;
        // CachedNumIndices を近傍で探す
        for (int c = 0x10; c <= 0x38; c += 4) {
            int32_t cached = *(int32_t*)&blk[o + c];
            if (cached < 3 || cached % 3 != 0) continue;
            int esz;
            if (bytes == cached * 2) esz = 2;
            else if (bytes == cached * 4) esz = 4;
            else continue;
            // 先頭サンプルindexが全て < nverts かつ少なくとも1つ > 0
            uint8_t samp[64];
            int sn = cached * esz < 64 ? cached * esz : 64;
            if (!dma.Read(stor, samp, sn)) break;
            bool good = true; int nonzero = 0;
            if (esz == 2) {
                for (int i = 0; i + 2 <= sn; i += 2) {
                    uint16_t v = *(uint16_t*)&samp[i];
                    if (v >= nverts) { good = false; break; }
                    if (v > 0) nonzero++;
                }
            } else {
                for (int i = 0; i + 4 <= sn; i += 4) {
                    uint32_t v = *(uint32_t*)&samp[i];
                    if (v >= nverts) { good = false; break; }
                    if (v > 0) nonzero++;
                }
            }
            if (!good || !nonzero) continue;
            outNumIdx = cached; out32 = (esz == 4); outData = stor;
            return o;
        }
    }
    return -1;
}

// ============================================================
// データ駆動プローブ (Strinova改造LODResources対策):
//   レイアウトが標準と違う場合、シグネチャは一切効かない。
//   → lod0 内の全ヒープポインタに「先頭16頂点が finite な FVector雲か」を
//     試して position buffer を特定し、count はポインタ近傍の dword
//     (elem数 / bytes/12 / bytes/16) + 末尾vertex実読みで検証する。
//   → index buffer は残りヒープポインタに「u16/u32列が全て<nv」を試す。
// ============================================================
struct ProbeCand { int off; uint64_t ptr; uint8_t head[0x180]; int nFinite; float spread; };

// 頂点雲の妥当性 (16 verts): finite数 & 最大-|min| extent
static int ScoreCloud(const uint8_t* b, float& spread) {
    int fin = 0;
    float mn[3] = { 1e30f,1e30f,1e30f }, mx[3] = { -1e30f,-1e30f,-1e30f };
    for (int i = 0; i < 16; i++) {
        const float* v = (const float*)&b[i * 12];
        if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])
            || fabsf(v[0]) > 5e5f || fabsf(v[1]) > 5e5f || fabsf(v[2]) > 5e5f) continue;
        fin++;
        for (int a = 0; a < 3; a++) {
            if (v[a] < mn[a]) mn[a] = v[a];
            if (v[a] > mx[a]) mx[a] = v[a];
        }
    }
    spread = 0;
    if (fin >= 14)
        for (int a = 0; a < 3; a++) spread = std::max(spread, mx[a] - mn[a]);
    return fin;
}

// count解釈の候補を検証 (末尾/中間vertexが finite か)
static int VerifyVerts(uint64_t data, uint32_t nv, uint32_t stride) {
    if (nv < 3 || nv > 5000000) return 0;
    float tv[3]; int good = 0;
    if (dma.Read(data + (uint64_t)(nv - 1) * stride, tv, 12)
        && std::isfinite(tv[0]) && std::isfinite(tv[1]) && std::isfinite(tv[2])) good++;
    if (dma.Read(data + (uint64_t)(nv / 2) * stride, tv, 12)
        && std::isfinite(tv[0]) && std::isfinite(tv[1]) && std::isfinite(tv[2])) good++;
    return good;
}

static bool ProbeVB(uint64_t lodr, float boundsRadius,
                    uint32_t& outNV, uint32_t& outStride, uint64_t& outData) {
    uint8_t blk[0x600];
    if (!dma.Read(lodr, blk, sizeof(blk))) return false;
    // heap ptr 収集 (dedupe)
    std::vector<ProbeCand> cands;
    std::set<uint64_t> seen;
    for (int o = 0; o + 8 <= (int)sizeof(blk); o += 8) {
        uint64_t p = *(uint64_t*)&blk[o];
        if (!ok(p) || (p >= dma.base && p < g_imgEnd)) continue;
        if (!seen.insert(p).second) continue;
        ProbeCand c{}; c.off = o; c.ptr = p;
        cands.push_back(c);
        if (cands.size() >= 48) break;
    }
    if (cands.empty()) return false;
    // head scatter
    {
        auto s = dma.ScatterBegin();
        for (auto& c : cands) DMA::ScatterAdd(s, c.ptr, c.head, sizeof(c.head));
        DMA::ScatterExec(s); DMA::ScatterEnd(s);
    }
    // 位置バッファ候補: vdi経由も拾う (*(vdi+8)==data パターン)
    for (int o = 0; o + 16 <= (int)sizeof(blk); o += 8) {
        uint64_t vdi = *(uint64_t*)&blk[o];
        if (!ok(vdi) || (vdi >= dma.base && vdi < g_imgEnd)) continue;
        uint64_t d = dma.Read<uint64_t>(vdi + 8);
        if (!ok(d) || (d >= dma.base && d < g_imgEnd)) continue;
        if (seen.insert(d).second && cands.size() < 64) {
            ProbeCand c{}; c.off = o; c.ptr = d;
            if (dma.Read(d, c.head, sizeof(c.head))) cands.push_back(c);
            else seen.erase(d);
        }
    }
    // 各候補をスコア: 位置雲っぽさ + boundsRadius との整合
    int bestI = -1; float bestScore = -1;
    uint32_t bestNV = 0, bestStride = 12;
    for (int i = 0; i < (int)cands.size(); i++) {
        auto& c = cands[i];
        c.nFinite = ScoreCloud(c.head, c.spread);
        if (c.nFinite < 14 || c.spread < 1.0f) continue;
        // count 発見: ptr位置 ±0x30 の dword を n / n/12 / n/16 で解釈
        struct NV { uint32_t nv, st; };
        std::vector<NV> nvs;
        for (int q = std::max(0, c.off - 0x30); q <= c.off + 0x30 && q + 4 <= (int)sizeof(blk); q += 4) {
            int32_t n = *(int32_t*)&blk[q];
            if (n >= 3 && n <= 5000000) nvs.push_back({ (uint32_t)n, 12 });
            if (n >= 36 && n <= 60000000 && n % 12 == 0) nvs.push_back({ (uint32_t)(n / 12), 12 });
            if (n >= 48 && n <= 80000000 && n % 16 == 0) nvs.push_back({ (uint32_t)(n / 16), 16 });
        }
        // verify (先頭16で finite な nv に絞る: 極端な値はスキップ)
        int bestVer = 0; uint32_t candNV = 0, candST = 12;
        std::set<uint64_t> tried;
        for (auto& t : nvs) {
            if (t.nv < 16) continue;
            if (!tried.insert(((uint64_t)t.nv << 8) | t.st).second) continue;
            int v = VerifyVerts(c.ptr, t.nv, t.st);
            if (v > bestVer) { bestVer = v; candNV = t.nv; candST = t.st; }
        }
        if (!candNV) continue;
        // 96頂点の雲整合チェック (偽陽性: 巨大nvや非位置バッファを弾く)
        {
            std::vector<uint8_t> big((size_t)std::min(candNV, (uint32_t)96) * candST);
            if (!dma.Read(c.ptr, big.data(), big.size())) continue;
            int fin96 = 0; float r96 = 0;
            float bmn[3] = { 1e30f,1e30f,1e30f }, bmx[3] = { -1e30f,-1e30f,-1e30f };
            for (size_t i = 0; i < big.size() / candST; i++) {
                const float* v = (const float*)&big[i * candST];
                if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])
                    || fabsf(v[0]) > 5e5f || fabsf(v[1]) > 5e5f || fabsf(v[2]) > 5e5f) continue;
                fin96++;
                for (int a = 0; a < 3; a++) {
                    if (v[a] < bmn[a]) bmn[a] = v[a];
                    if (v[a] > bmx[a]) bmx[a] = v[a];
                }
            }
            if (fin96 < 80) continue;
            for (int a = 0; a < 3; a++) r96 = std::max(r96, bmx[a] - bmn[a]);
            if (boundsRadius > 0 && r96 > boundsRadius * 8.f) continue;
        }
        // スコア: 検証数 + boundsRadius整合 (cloud直径 ≈ 2r の程度)
        float score = (float)bestVer * 10.f;
        if (boundsRadius > 0) {
            float ratio = c.spread / (boundsRadius * 2.f);
            if (ratio > 0.05f && ratio < 20.f) score += 5.f - fabsf(logf(ratio));
        }
        if (score > bestScore) { bestScore = score; bestI = i; bestNV = candNV; bestStride = candST; }
    }
    if (bestI < 0) return false;
    outNV = bestNV; outStride = bestStride; outData = cands[bestI].ptr;
    Log("  [probe] PosVB nv=%u stride=%u data=0x%llx (blk+0x%X)\n",
        outNV, outStride, (unsigned long long)outData, cands[bestI].off);
    return true;
}

// nv既知で index buffer を総当たり検出
//   ptrがデータ直指の場合と、オブジェクト(ptr→{vtable,data,num,...})の間接の両方を試す
static bool ProbeIB(uint64_t lodr, uint32_t nv,
                    uint32_t& outNI, bool& outB32, uint64_t& outData) {
    uint8_t blk[0x600];
    if (!dma.Read(lodr, blk, sizeof(blk))) return false;
    // blk内のheap ptrを集め、各ptrについて「直=データ」と「obj→data」の両経路を構築
    for (int o = 0; o + 8 <= (int)sizeof(blk); o += 8) {
        uint64_t p = *(uint64_t*)&blk[o];
        if (!ok(p) || (p >= dma.base && p < g_imgEnd)) continue;
        // (a) p がオブジェクトなら内部に {data@+8/+0x10/+0x18, count@+0x10..+0x28}
        uint8_t obj[0x40] = { 0 };
        bool hasObj = dma.Read(p, obj, sizeof(obj));
        std::vector<std::pair<uint64_t, int>> dp;   // (data ptr, count source enum: 0=obj内,1=blk近傍)
        // 直: p自身がデータ
        dp.push_back({ p, 1 });
        if (hasObj) {
            // 先頭がimage vtableならオブジェクト確定 → data ptr候補
            uint64_t vt = *(uint64_t*)&obj[0];
            if (vt >= dma.base && vt < g_imgEnd) {
                for (int f = 0x08; f <= 0x18; f += 8) {
                    uint64_t d = *(uint64_t*)&obj[f];
                    if (ok(d) && !(d >= dma.base && d < g_imgEnd)) dp.push_back({ d, 0 });
                }
            }
        }
        for (auto& [dp_, src] : dp) {
            uint64_t dptr = dp_;
            uint8_t head[96];
            if (!dma.Read(dptr, head, sizeof(head))) continue;
            // u16 / u32 どちらの解釈が「全idx < nv」を満たすか
            auto scoreIdx = [&](int esz) -> bool {
                int n = (int)sizeof(head) / esz, nz = 0;
                for (int i = 0; i < n; i++) {
                    uint32_t v = (esz == 2) ? *(uint16_t*)&head[i * 2] : *(uint32_t*)&head[i * 4];
                    if (v >= nv) return false;
                    if (v > 0) nz++;
                }
                return nz >= 12;
            };
            for (int esz : { 2, 4 }) {
                if (!scoreIdx(esz)) continue;
                // count: obj内 dword群 (src=0) or blk近傍 (src=1)
                std::vector<int32_t> nums;
                if (src == 0) {
                    for (int q = 0x08; q + 4 <= (int)sizeof(obj); q += 4)
                        nums.push_back(*(int32_t*)&obj[q]);
                } else {
                    for (int q = std::max(0, o - 0x30); q <= o + 0x30 && q + 4 <= (int)sizeof(blk); q += 4)
                        nums.push_back(*(int32_t*)&blk[q]);
                }
                for (int32_t nb : nums) {
                    int ni = 0;
                    if (nb > 0 && nb % esz == 0 && (nb / esz) % 3 == 0 && nb / esz >= 12 && nb / esz < 0x4000000)
                        ni = nb / esz;
                    else if (nb >= 12 && nb < 0x4000000 && nb % 3 == 0)
                        ni = nb;
                    else continue;
                    uint32_t li = 0, mi = 0;
                    if (!dma.Read(dptr + (uint64_t)(ni - 1) * esz, &li, esz)) continue;
                    if (!dma.Read(dptr + (uint64_t)(ni / 2) * esz, &mi, esz)) continue;
                    if (li >= nv || mi >= nv) continue;
                    outNI = (uint32_t)ni; outB32 = (esz == 4); outData = dptr;
                    Log("  [probe] IB ni=%u b32=%d data=0x%llx (blk+0x%X src=%d)\n",
                        outNI, (int)outB32, (unsigned long long)outData, o, src);
                    return true;
                }
            }
        }
    }
    return false;
}

// RenderData ポインタを smesh+0x40..0x180 で探す (UStreamableRenderAsset直後、標準+0x48):
//  cand -> +0x00..+0x20 に TArray<LODR*> {ptr, n∈1..8, m<=16} → lod0 に image 内 vtable
static uint64_t FindRenderData(uint64_t smesh, uint64_t& outLod0) {
    uint8_t blk[0x400];
    for (uint64_t o = 0x40; o < 0x180; o += 8) {
        uint64_t cand = dma.Read<uint64_t>(smesh + o);
        if (!ok(cand) || (cand >= dma.base && cand < g_imgEnd)) continue;
        for (uint64_t ho = 0; ho <= 0x20; ho += 8) {
            auto ta = dma.Read<Hdr>(cand + ho);
            if (!ok(ta.p) || (ta.p >= dma.base && ta.p < g_imgEnd)) continue;
            if (ta.c < 1 || ta.c > 8 || ta.c > ta.m || ta.m > 16) continue;
            uint64_t lod0 = dma.Read<uint64_t>(ta.p);
            if (!ok(lod0) || (lod0 >= dma.base && lod0 < g_imgEnd)) continue;
            // lod0 の先頭 0x400 に image 内 vtable が無ければ偽陽性として捨てる
            if (!dma.Read(lod0, blk, sizeof(blk))) continue;
            bool hasVt = false;
            for (int q = 0; q + 8 <= (int)sizeof(blk); q += 4) {
                uint64_t v = *(uint64_t*)&blk[q];
                if (v >= dma.base && v < g_imgEnd) { hasVt = true; break; }
            }
            if (!hasVt) continue;
            outLod0 = lod0;
            return cand;
        }
    }
    return 0;
}

// UE 回転基底 (WorldToScreen と同じ直交基底) でボックスの8コーナー+12三角形を追加
static void AddBoxTris(MeshGeo& mg, FVector center, FRotator rot,
                       float hx, float hy, float hz, const FTransform* optXform) {
    float P = rot.Pitch * PI / 180.f, Y = rot.Yaw * PI / 180.f, R = rot.Roll * PI / 180.f;
    float SP = sinf(P), CP = cosf(P), SY = sinf(Y), CY = cosf(Y), SR = sinf(R), CR = cosf(R);
    FVector vX{ CP * CY, CP * SY, SP };
    FVector vY{ SR * SP * CY - CR * SY, SR * SP * SY + CR * CY, -SR * CP };
    FVector vZ{ -(CR * SP * CY + SR * SY), CY * SR - CR * SP * SY, CR * CP };
    uint32_t base = (uint32_t)mg.verts.size();
    if (base + 8 > 0xFFFFFFF) return;
    for (int i = 0; i < 8; i++) {
        float lx = (i & 1) ? hx : -hx;
        float ly = (i & 2) ? hy : -hy;
        float lz = (i & 4) ? hz : -hz;
        FVector p = center + vX * lx + vY * ly + vZ * lz;
        if (optXform)
            p = optXform->Translation + QuatRotate(optXform->Rotation, p * optXform->Scale3D);
        mg.verts.push_back(p);
    }
    static const uint32_t F[12][3] = {
        {0,4,6},{0,6,2},   // -X
        {1,3,7},{1,7,5},   // +X
        {0,1,5},{0,5,4},   // -Y
        {2,6,7},{2,7,3},   // +Y
        {0,2,3},{0,3,1},   // -Z
        {4,5,7},{4,7,6},   // +Z
    };
    for (auto& t : F) {
        mg.tris.push_back(base + t[0]);
        mg.tris.push_back(base + t[1]);
        mg.tris.push_back(base + t[2]);
    }
}

// UStaticMesh::BodySetup → UBodySetup::AggGeom (FKAggregateGeom) からローカル三角形生成
//   FKAggregateGeom: SphereElems@+0x00 / BoxElems@+0x10 / SphylElems@+0x20 / ConvexElems@+0x30
//   FKBoxElem stride 0x58: Center@+0x30 Rotation@+0x3C X/Y/Z@+0x48..0x50 (full extent)
//   FKConvexElem stride 0xB0: VertexData@+0x30 / IndexData@+0x40 / ElemBox@+0x50 / Transform@+0x70
//   RenderDataが取れないメッシュのフォールバック
// BodySetupポインタ直指定版 (BrushComponent等からも使える)
static bool ExtractAggGeom(uint64_t bs, MeshGeo& mg) {
    if (!ok(bs)) return false;
    if (g_aggOff == -2) {
        uint64_t bsCls = dma.Read<uint64_t>(bs + 0x10);
        int o = ok(bsCls) ? g_fn.FindPropOff(dma, bsCls, "AggGeom") : -1;
        g_aggOff = o >= 0 ? o : 0x28;
        Log("[+] UBodySetup::AggGeom = +0x%X\n", g_aggOff);
    }
    uint64_t agg = bs + g_aggOff;
    // ---- BoxElems ----
    {
        auto ta = dma.Read<Hdr>(agg + 0x10);
        if (ok(ta.p) && ta.c >= 1 && ta.c <= 256) {
            std::vector<uint8_t> buf((size_t)ta.c * 0x58);
            if (dma.Read(ta.p, buf.data(), buf.size())) {
                for (int i = 0; i < ta.c; i++) {
                    uint8_t* e = &buf[(size_t)i * 0x58];
                    FVector c = *(FVector*)(e + 0x30);
                    FRotator r = *(FRotator*)(e + 0x3C);
                    float hx = *(float*)(e + 0x48) * 0.5f;
                    float hy = *(float*)(e + 0x4C) * 0.5f;
                    float hz = *(float*)(e + 0x50) * 0.5f;
                    if (!std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.z)) continue;
                    if (hx <= 0.f || hy <= 0.f || hz <= 0.f) continue;
                    if (hx > 1e6f || hy > 1e6f || hz > 1e6f) continue;
                    AddBoxTris(mg, c, r, hx, hy, hz, nullptr);
                }
            }
        }
    }
    // ---- ConvexElems ----
    {
        auto ta = dma.Read<Hdr>(agg + 0x30);
        if (ok(ta.p) && ta.c >= 1 && ta.c <= 256) {
            std::vector<uint8_t> buf((size_t)ta.c * 0xB0);
            if (dma.Read(ta.p, buf.data(), buf.size())) {
                for (int i = 0; i < ta.c; i++) {
                    uint8_t* e = &buf[(size_t)i * 0xB0];
                    FTransform* xfm = (FTransform*)(e + 0x70);
                    Hdr va = *(Hdr*)(e + 0x30), ia = *(Hdr*)(e + 0x40);
                    int nv = va.c, ni = ia.c;
                    bool geomOk = ok(va.p) && ok(ia.p) &&
                        nv >= 4 && nv <= 10000 && ni >= 12 && ni <= 60000 && ni % 3 == 0;
                    bool done = false;
                    if (geomOk) {
                        // IndexData = TArray<int32> (Stf SDK 確定)。int32優先、
                        // 無効率が高ければ uint8 解釈にフォールバック
                        auto vsrc = dma.ReadArray<FVector>(va.p, nv);
                        auto isrc32 = dma.ReadArray<int32_t>(ia.p, ni);
                        if (vsrc.size() == (size_t)nv && isrc32.size() == (size_t)ni) {
                            int bad32 = 0;
                            for (int t = 0; t < ni; t++)
                                if (isrc32[t] < 0 || isrc32[t] >= nv) bad32++;
                            bool use32 = bad32 * 10 <= ni;   // 10%超無効なら別解釈
                            std::vector<uint8_t> isrc8;
                            if (!use32) isrc8 = dma.ReadArray<uint8_t>(ia.p, ni);
                            if (use32 || isrc8.size() == (size_t)ni) {
                                uint32_t base = (uint32_t)mg.verts.size();
                                bool okv = true;
                                for (int v = 0; v < nv; v++) {
                                    FVector p = vsrc[v];
                                    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
                                        okv = false; break;
                                    }
                                    mg.verts.push_back(
                                        xfm->Translation + QuatRotate(xfm->Rotation, p * xfm->Scale3D));
                                }
                                if (okv) {
                                    for (int t = 0; t + 3 <= ni; t += 3) {
                                        uint32_t a3, b3, c3;
                                        if (use32) { a3 = (uint32_t)isrc32[t]; b3 = (uint32_t)isrc32[t+1]; c3 = (uint32_t)isrc32[t+2]; }
                                        else       { a3 = isrc8[t]; b3 = isrc8[t+1]; c3 = isrc8[t+2]; }
                                        if (a3 >= (uint32_t)nv || b3 >= (uint32_t)nv || c3 >= (uint32_t)nv) continue;
                                        if (a3 == b3 || b3 == c3 || a3 == c3) continue;
                                        mg.tris.push_back(base + a3);
                                        mg.tris.push_back(base + b3);
                                        mg.tris.push_back(base + c3);
                                    }
                                    done = true;
                                }
                                else mg.verts.resize(base);
                            }
                        }
                    }
                    if (done) continue;
                    // ElemBox fallback: Min@+0x50 Max@+0x5C
                    FVector mn = *(FVector*)(e + 0x50), mx = *(FVector*)(e + 0x5C);
                    if (std::isfinite(mn.x) && std::isfinite(mn.y) && std::isfinite(mn.z) &&
                        std::isfinite(mx.x) && std::isfinite(mx.y) && std::isfinite(mx.z) &&
                        mx.x > mn.x && mx.y > mn.y && mx.z > mn.z) {
                        FVector c{ (mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f, (mn.z + mx.z) * 0.5f };
                        FRotator r{ 0.f, 0.f, 0.f };
                        AddBoxTris(mg, c, r,
                            (mx.x - mn.x) * 0.5f, (mx.y - mn.y) * 0.5f, (mx.z - mn.z) * 0.5f,
                            xfm);
                    }
                }
            }
        }
    }
    return mg.verts.size() >= 3 && mg.tris.size() >= 9;
}

// UStaticMesh::BodySetup 経由版
static bool ExtractFromBodySetup(uint64_t smesh, MeshGeo& mg) {
    uint64_t mcls = dma.Read<uint64_t>(smesh + 0x10);
    if (g_bsOff == -2) {
        int o = ok(mcls) ? g_fn.FindPropOff(dma, mcls, "BodySetup") : -1;
        g_bsOff = o >= 0 ? o : 0x88;
        Log("[+] UStaticMesh::BodySetup = +0x%X\n", g_bsOff);
    }
    uint64_t bs = dma.Read<uint64_t>(smesh + g_bsOff);
    return ExtractAggGeom(bs, mg);
}

// 失敗診断: 最初の3件のユニーク失敗メッシュについて
//   smesh+0x40..0x100 の非ゼロ qword (最大12件)、BodySetup があれば
//   AggGeom の Sphere/Box/Sphyl/Convex 個数、lodr があれば image 内 vtable 位置を残す
static std::set<uint64_t> g_diagSeen;
static void DiagSmesh(uint64_t smesh, const char* mname, const char* why, uint64_t lodr = 0) {
    if (g_diagSeen.count(smesh) || g_diagSeen.size() >= 3) return;
    g_diagSeen.insert(smesh);
    Log("  [diag] %s (0x%llx): %s\n", mname[0] ? mname : "?",
        (unsigned long long)smesh, why);
    uint8_t blk[0xC0];
    if (dma.Read(smesh + 0x40, blk, sizeof(blk))) {
        int shown = 0;
        for (int o = 0; o + 8 <= (int)sizeof(blk) && shown < 12; o += 8) {
            uint64_t v = *(uint64_t*)&blk[o];
            if (!v) continue;
            Log("    smesh+0x%03X = 0x%llx%s\n", 0x40 + o, (unsigned long long)v,
                (v >= dma.base && v < g_imgEnd) ? " [img]" : "");
            shown++;
        }
    }
    // BodySetup → AggGeom 要素数 (フォールバック可能か一目で分かるように)
    uint64_t bs = dma.Read<uint64_t>(smesh + (g_bsOff != -2 ? g_bsOff : 0x88));
    if (ok(bs)) {
        uint64_t agg = bs + (g_aggOff != -2 ? g_aggOff : 0x28);
        Log("    bodysetup=0x%llx AggGeom: sphere=%d box=%d sphyl=%d convex=%d\n",
            (unsigned long long)bs,
            dma.Read<int32_t>(agg + 0x08), dma.Read<int32_t>(agg + 0x18),
            dma.Read<int32_t>(agg + 0x28), dma.Read<int32_t>(agg + 0x38));
    }
    if (ok(lodr)) {
        uint8_t lb[0x400];
        if (dma.Read(lodr, lb, sizeof(lb))) {
            // 最大8個の image 内 vtable と直後の qword を出す
            // (Shipping で CPU側頂点バッファ解放→Data==0 でも判別できるように)
            int shown = 0;
            for (int o = 0; o + 0x28 <= (int)sizeof(lb) && shown < 8; o += 4) {
                uint64_t v = *(uint64_t*)&lb[o];
                if (v >= dma.base && v < g_imgEnd) {
                    Log("    lodr+0x%03X vtable=0x%llx  +8=0x%llx +10=0x%llx +18=0x%llx +20=0x%llx\n",
                        o, (unsigned long long)v,
                        (unsigned long long)*(uint64_t*)&lb[o + 8],
                        (unsigned long long)*(uint64_t*)&lb[o + 0x10],
                        (unsigned long long)*(uint64_t*)&lb[o + 0x18],
                        (unsigned long long)*(uint64_t*)&lb[o + 0x20]);
                    shown++;
                }
            }
        }
    }
}

// ============================================================
// main
// ============================================================
struct WMesh { std::vector<FVector> wverts; std::vector<uint32_t> wtris; };

int main() {
    g_log = fopen("mesh_dump.log", "w");
    Log("===== dump_mesh =====\n");
    if (!dma.Init("Strinova-Win64-Shipping.exe")) { Log("[!] attach failed\n"); return 1; }
    Log("[+] pid=%lu base=0x%llx\n", dma.pid, dma.base);

    LoadOffCfg();
    if (g_c2wOff) Log("[+] c2wOff from cfg = 0x%llX\n", (unsigned long long)g_c2wOff);

    // FNamePool 自動特定 (Off::GNames が誤値でも GObjects±4MB scan で拾う)
    if (!g_fn.Init(dma, Off::GNames, Off::GObjects, Log)) {
        Log("[!] FNamePool not found\n"); return 1;
    }
    g_imgEnd = g_fn.imgEnd;
    Log("[+] FNamePool @ 0x%llx  imgEnd=0x%llx\n",
        (unsigned long long)g_fn.pool, (unsigned long long)g_imgEnd);

    uint64_t world = dma.Read<uint64_t>(dma.base + Off::GWorld);
    // リフレクションで動的オフセット解決 (fallback=SDK値)
    uint64_t wcls = dma.Read<uint64_t>(world + 0x10);
    int offLevels  = ok(wcls) ? g_fn.FindPropOff(dma, wcls, "Levels") : -1;
    if (offLevels < 0) offLevels = (int)MO::World_Levels;
    int offPersist = ok(wcls) ? g_fn.FindPropOff(dma, wcls, "PersistentLevel") : -1;
    if (offPersist < 0) offPersist = (int)MO::World_PersistLvl;
    Log("[+] UWorld: Levels=+0x%X PersistentLevel=+0x%X\n", offLevels, offPersist);

    auto levels = dma.Read<Hdr>(world + offLevels);
    if (!ok(levels.p) || levels.c < 1 || levels.c > 256) { Log("[!] Levels\n"); return 1; }
    Log("[+] levels=%d\n", levels.c);

    std::vector<WMesh> out;
    uint64_t totalV = 0, totalT = 0, nComps = 0, nActors = 0, nSMC = 0, nISMC = 0;
    uint64_t nRDMesh = 0, nBSMesh = 0, nC2WFail = 0, nBadVert = 0, nNoSmesh = 0, nIsmcInst = 0, nBrush = 0;
    std::unordered_map<uint64_t, int> g_clsHist;   // UClass* → comp数
    int g_brushBsOff = -2;                          // BrushComponent::BrushBodySetup (-2=未解決)
    int rootOff = -1, attachOff = -1, smcMeshOff = -1, smBoundsOff = -1, smNavColOff = -1;
    int ismcDataOff = -1;
    int actorsOff = (int)MO::Level_Actors;
    bool loggedScanC2W = false;
    int c2wDiagLeft = 2;   // 先頭2SMCのブロックをhexdump

    // ComponentToWorld 取得: AttachParentチェーン合成 (Strinovaはc2wを非FTransformで保存)
    auto GetC2W = [&](uint64_t comp, FTransform& ft) -> bool {
        if (!g_scResolved) {
            uint64_t cls = dma.Read<uint64_t>(comp + 0x10);
            g_apOff = ok(cls) ? g_fn.FindPropOff(dma, cls, "AttachParent") : -1;
            g_rlOff = ok(cls) ? g_fn.FindPropOff(dma, cls, "RelativeLocation") : -1;
            g_rrOff = ok(cls) ? g_fn.FindPropOff(dma, cls, "RelativeRotation") : -1;
            g_rsOff = ok(cls) ? g_fn.FindPropOff(dma, cls, "RelativeScale3D") : -1;
            if (g_apOff < 0) g_apOff = 0x138;
            if (g_rlOff < 0) g_rlOff = 0x198;
            if (g_rrOff < 0) g_rrOff = 0x1A4;
            if (g_rsOff < 0) g_rsOff = 0x1B0;
            g_scResolved = true;
            Log("[+] USceneComp: AttachParent=+0x%X RelLoc=+0x%X RelRot=+0x%X RelScale=+0x%X\n",
                g_apOff, g_rlOff, g_rrOff, g_rsOff);
        }
        if (!GetWorldTransform(comp, ft)) return false;
        if (!loggedScanC2W) {
            loggedScanC2W = true;
            // 検証: 合成trans vs Bounds.Origin(+0x178 ワールド座標)
            float bnd[7] = { 0 };
            if (dma.Read(comp + 0x178, bnd, sizeof(bnd))) {
                float d = sqrtf((ft.Translation.x - bnd[0]) * (ft.Translation.x - bnd[0])
                              + (ft.Translation.y - bnd[1]) * (ft.Translation.y - bnd[1])
                              + (ft.Translation.z - bnd[2]) * (ft.Translation.z - bnd[2]));
                Log("[+] wtx T=(%.0f,%.0f,%.0f) boundsOrg=(%.0f,%.0f,%.0f) ext=(%.0f,%.0f,%.0f) r=%.0f d=%.0f\n",
                    ft.Translation.x, ft.Translation.y, ft.Translation.z,
                    bnd[0], bnd[1], bnd[2], bnd[3], bnd[4], bnd[5], bnd[6], d);
            }
        }
        return true;
    };

    // ULevel::Actors 配列検証。strict=先頭5要素に有効UObject(vtable in image)を要求
    auto ValidActorsArr = [&](uint64_t lvl, uint64_t off, Hdr& h, bool strict) -> bool {
        h = dma.Read<Hdr>(lvl + off);
        if (!ok(h.p) || h.c < 1 || h.c > 0x40000) return false;
        if (!strict) return true;
        if (h.c > h.m || h.m > 0x80000) return false;
        int n = h.c < 5 ? h.c : 5;
        for (int i = 0; i < n; i++) {
            uint64_t e = dma.Read<uint64_t>(h.p + i * 8);
            if (!ok(e)) continue;
            uint64_t vt = dma.Read<uint64_t>(e);
            if (vt >= dma.base && vt < g_imgEnd) return true;
        }
        return false;
    };

    for (int li = 0; li < levels.c; li++) {
        uint64_t lvl = dma.Read<uint64_t>(levels.p + li * 8);
        if (!ok(lvl)) continue;
        Hdr actors{};
        if (!ValidActorsArr(lvl, actorsOff, actors, false)) {
            bool found = false;
            for (uint64_t o = 0x80; o <= 0xD0; o += 8) {
                if ((int)o == actorsOff) continue;
                if (ValidActorsArr(lvl, o, actors, true)) {
                    actorsOff = (int)o;
                    Log("[+] ULevel::Actors = +0x%llX (auto-scan)\n",
                        (unsigned long long)o);
                    found = true;
                    break;
                }
            }
            if (!found) continue;
        }
        Log("level[%d] actors=%d (off=0x%X)\n", li, actors.c, actorsOff);
        auto alist = dma.ReadArray<uint64_t>(actors.p, actors.c);

        for (auto a : alist) {
            if (!ok(a)) continue;
            nActors++;
            if (rootOff < 0) {
                uint64_t acls = dma.Read<uint64_t>(a + 0x10);
                int o = ok(acls) ? g_fn.FindPropOff(dma, acls, "RootComponent") : -1;
                rootOff = o >= 0 ? o : (int)MO::Actor_RootComp;
                Log("[+] AActor::RootComponent = +0x%X\n", rootOff);
            }
            // component walk: root + AttachChildren recursive
            std::vector<uint64_t> comps, q;
            uint64_t root = dma.Read<uint64_t>(a + rootOff);
            if (!ok(root)) continue;
            if (attachOff < 0) {
                uint64_t rcls = dma.Read<uint64_t>(root + 0x10);
                int o = ok(rcls) ? g_fn.FindPropOff(dma, rcls, "AttachChildren") : -1;
                attachOff = o >= 0 ? o : (int)MO::SC_AttachChildren;
                Log("[+] USceneComponent::AttachChildren = +0x%X\n", attachOff);
            }
            q.push_back(root);
            std::set<uint64_t> cseen;
            while (!q.empty() && comps.size() < 64) {
                uint64_t c = q.back(); q.pop_back();
                if (!ok(c) || !cseen.insert(c).second) continue;
                comps.push_back(c);
                auto ch = dma.Read<Hdr>(c + attachOff);
                if (ok(ch.p) && ch.c > 0 && ch.c < 128) {
                    auto kids = dma.ReadArray<uint64_t>(ch.p, ch.c);
                    for (auto k : kids) q.push_back(k);
                }
            }
            nComps += comps.size();

            for (auto comp : comps) {
                {   // compクラスヒストグラム (UClass* でカウント→後で名前解決)
                    uint64_t cc = dma.Read<uint64_t>(comp + 0x10);
                    if (ok(cc)) g_clsHist[cc]++;
                }
                // ---- BrushComponent (ABrush geometry: マップ構造の壁/床) ----
                //   BrushBodySetup の AggGeom → ワールド三角形 (StaticMesh経由しない)
                if (g_fn.IsAClass(dma, comp, "BrushComponent")) {
                    if (g_brushBsOff < -1) {
                        uint64_t ccls = dma.Read<uint64_t>(comp + 0x10);
                        int o = ok(ccls) ? g_fn.FindPropOff(dma, ccls, "BrushBodySetup") : -1;
                        if (o < 0) o = ok(ccls) ? g_fn.FindPropOff(dma, ccls, "BodySetup") : -1;
                        g_brushBsOff = o;   // -1 のままならスキャン経路
                        Log("[+] BrushComponent::BrushBodySetup = +0x%X\n", g_brushBsOff);
                    }
                    uint64_t bs = 0;
                    if (g_brushBsOff >= 0) {
                        bs = dma.Read<uint64_t>(comp + g_brushBsOff);
                    } else {
                        // スキャン: comp+0x400..0x800 の ptr が BodySetup class か
                        for (uint64_t o = 0x400; o <= 0x800; o += 8) {
                            uint64_t p = dma.Read<uint64_t>(comp + o);
                            if (!ok(p) || (p >= dma.base && p < g_imgEnd)) continue;
                            if (g_fn.IsAClass(dma, p, "BodySetup")) { bs = p; g_brushBsOff = (int)o; Log("[+] BrushBodySetup found @+0x%llX (scan)\n", (unsigned long long)o); break; }
                        }
                    }
                    if (ok(bs)) {
                        MeshGeo bg{};
                        if (ExtractAggGeom(bs, bg)) {
                            FTransform ft{};
                            if (GetC2W(comp, ft)) {
                                WMesh m;
                                bool badV = false;
                                for (auto& v : bg.verts) {
                                    FVector w = ft.Translation + QuatRotate(ft.Rotation, v * ft.Scale3D);
                                    if (!std::isfinite(w.x) || !std::isfinite(w.y) || !std::isfinite(w.z)) { badV = true; break; }
                                    m.wverts.push_back(w);
                                }
                                if (!badV && m.wverts.size() >= 3) {
                                    m.wtris = bg.tris;
                                    totalV += m.wverts.size(); totalT += m.wtris.size() / 3;
                                    out.push_back(std::move(m));
                                    nBrush++;
                                }
                            }
                        }
                    }
                    continue;
                }
                bool isIsmc = g_fn.IsAClass(dma, comp, "InstancedStaticMeshComponent");
                if (isIsmc) nISMC++;
                if (!isIsmc && !g_fn.IsAClass(dma, comp, "StaticMeshComponent")) continue;
                nSMC++;
                if (smcMeshOff < 0) {
                    uint64_t ccls = dma.Read<uint64_t>(comp + 0x10);
                    int o = ok(ccls) ? g_fn.FindPropOff(dma, ccls, "StaticMesh") : -1;
                    smcMeshOff = o >= 0 ? o : (int)MO::SMC_StaticMesh;
                    Log("[+] UStaticMeshComponent::StaticMesh = +0x%X\n", smcMeshOff);
                }
                uint64_t smesh = dma.Read<uint64_t>(comp + smcMeshOff);
                if (!ok(smesh)) { nNoSmesh++; continue; }

                // ---- 同一 UStaticMesh* のローカルジオメトリ cache ----
                auto cit = g_meshCache.find(smesh);
                if (cit != g_meshCache.end() && !cit->second.ok) continue;
                if (cit == g_meshCache.end()) {
                    MeshGeo mg;
                    if (smBoundsOff < 0) {
                        uint64_t mcls = dma.Read<uint64_t>(smesh + 0x10);
                        int e = ok(mcls) ? g_fn.FindPropOff(dma, mcls, "ExtendedBounds") : -1;
                        smBoundsOff = e >= 0 ? e : (int)MO::SM_ExtendedBounds;
                        int nc = ok(mcls) ? g_fn.FindPropOff(dma, mcls, "NavCollision") : -1;
                        smNavColOff = nc >= 0 ? nc : (int)MO::SM_NavCollision;
                        Log("[+] UStaticMesh: ExtendedBounds=+0x%X NavCollision=+0x%X\n",
                            smBoundsOff, smNavColOff);
                    }
                    char mname[128] = { 0 };
                    g_fn.ClassName(dma, smesh, mname, sizeof(mname));
                    float eb[7] = { 0 };
                    dma.Read(smesh + smBoundsOff, eb, sizeof(eb)); // origin3 + ext3 + radius
                    mg.boundsRadius = eb[6];

                    uint64_t lodr = 0;
                    uint64_t rd = FindRenderData(smesh, lodr);
                    if (!ok(rd)) {
                        DiagSmesh(smesh, mname, "no RenderData");
                    }
                    else {
                        uint32_t vstride = 12, nv = 0;
                        uint64_t vdata = 0;
                        int pvbOff = FindPositionVB(lodr, vstride, nv, vdata);
                        if (pvbOff < 0 && !ProbeVB(lodr, mg.boundsRadius, nv, vstride, vdata)) {
                            DiagSmesh(smesh, mname, "no PosVB", lodr);
                        }
                        else {
                            uint32_t ni = 0; bool b32 = false; uint64_t idata = 0;
                            int ibOff = FindIndexBuffer(lodr, nv, ni, b32, idata);
                            if (ibOff < 0 && !ProbeIB(lodr, nv, ni, b32, idata)) {
                                DiagSmesh(smesh, mname, "no IndexBuffer", lodr);
                            }
                            else {
                                // ローカル頂点+index読み込み (cacheされるのはlocal space)
                                std::vector<uint8_t> vbuf((size_t)vstride * nv);
                                std::vector<uint8_t> ibuf((size_t)ni * (b32 ? 4 : 2));
                                bool readOk =
                                    dma.Read(vdata, vbuf.data(), vbuf.size()) &&
                                    dma.Read(idata, ibuf.data(), ibuf.size());
                                if (readOk) {
                                    mg.verts.reserve(nv);
                                    bool badV = false;
                                    for (uint32_t i = 0; i < nv; i++) {
                                        FVector v = *(FVector*)&vbuf[(size_t)i * vstride];
                                        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)
                                            || fabsf(v.x) > 1e8f || fabsf(v.y) > 1e8f || fabsf(v.z) > 1e8f) {
                                            badV = true; break;
                                        }
                                        mg.verts.push_back(v);
                                    }
                                    if (!badV && mg.verts.size() >= 3) {
                                        for (uint32_t i = 0; i + 3 <= ni; i += 3) {
                                            uint32_t a3, b3, c3;
                                            if (b32) { a3 = *(uint32_t*)&ibuf[i*4]; b3 = *(uint32_t*)&ibuf[i*4+4]; c3 = *(uint32_t*)&ibuf[i*4+8]; }
                                            else     { a3 = *(uint16_t*)&ibuf[i*2]; b3 = *(uint16_t*)&ibuf[i*2+2]; c3 = *(uint16_t*)&ibuf[i*2+4]; }
                                            if (a3 >= nv || b3 >= nv || c3 >= nv) continue;
                                            if (a3 == b3 || b3 == c3 || a3 == c3) continue;
                                            mg.tris.push_back(a3); mg.tris.push_back(b3); mg.tris.push_back(c3);
                                        }
                                    }
                                }
                                if (mg.verts.size() >= 3 && mg.tris.size() >= 9) {
                                    mg.ok = true; mg.src = 1;
                                }
                            }
                        }
                    }
                    // BodySetup::AggGeom フォールバック (RenderData系が取れないとき)
                    if (!mg.ok && ExtractFromBodySetup(smesh, mg)) {
                        mg.ok = true; mg.src = 2;
                    }
                    cit = g_meshCache.emplace(smesh, std::move(mg)).first;
                    if (!cit->second.ok) continue;
                    if (cit->second.src == 1) nRDMesh++;
                    else if (cit->second.src == 2) nBSMesh++;
                }
                const MeshGeo& geo = cit->second;

                // ---- ISMC: PerInstanceSMData を全インスタンス展開して1つのWMeshに結合 ----
                if (isIsmc) {
                    if (ismcDataOff < 0) {
                        uint64_t ccls = dma.Read<uint64_t>(comp + 0x10);
                        int o = ok(ccls) ? g_fn.FindPropOff(dma, ccls, "PerInstanceSMData") : -1;
                        ismcDataOff = o >= 0 ? o : 0x538;
                        Log("[+] ISMC::PerInstanceSMData = +0x%X\n", ismcDataOff);
                    }
                    Hdr instArr = dma.Read<Hdr>(comp + ismcDataOff);
                    if (!ok(instArr.p) || instArr.c < 1 || instArr.c > 4096) continue;
                    std::vector<float> mats((size_t)instArr.c * 16);
                    if (!dma.Read(instArr.p, mats.data(), mats.size() * 4)) continue;
                    FTransform ft{};
                    if (!GetC2W(comp, ft)) { nC2WFail++; continue; }
                    WMesh m;
                    for (int inst = 0; inst < instArr.c; inst++) {
                        float* M = &mats[(size_t)inst * 16];   // FMatrix row-major
                        uint32_t base = (uint32_t)m.wverts.size();
                        bool badInst = false;
                        for (auto& v : geo.verts) {
                            FVector iv{
                                v.x * M[0] + v.y * M[4] + v.z * M[8]  + M[12],
                                v.x * M[1] + v.y * M[5] + v.z * M[9]  + M[13],
                                v.x * M[2] + v.y * M[6] + v.z * M[10] + M[14] };
                            FVector w = ft.Translation + QuatRotate(ft.Rotation, iv * ft.Scale3D);
                            if (!std::isfinite(w.x) || !std::isfinite(w.y) || !std::isfinite(w.z)) {
                                badInst = true; break;
                            }
                            m.wverts.push_back(w);
                        }
                        if (badInst) { m.wverts.resize(base); continue; }
                        for (uint32_t t : geo.tris) m.wtris.push_back(base + t);
                    }
                    // 複数インスタンス合成なので centroid チェックはスキップ
                    if (m.wverts.size() >= 3 && m.wtris.size() >= 9) {
                        totalV += m.wverts.size(); totalT += m.wtris.size() / 3;
                        out.push_back(std::move(m));
                        nIsmcInst += instArr.c;
                    }
                    continue;
                }

                // transform — クラスキャッシュ → cfg → FindC2W 自己検証
                FTransform ft{};
                if (!GetC2W(comp, ft)) {
                    nC2WFail++;
                    if (c2wDiagLeft > 0) { DiagCompBlock(comp); c2wDiagLeft--; }
                    continue;
                }

                WMesh m;
                m.wverts.reserve(geo.verts.size());
                bool badVert = false;
                for (auto& v : geo.verts) {
                    FVector w = ft.Translation + QuatRotate(ft.Rotation, v * ft.Scale3D);
                    if (!std::isfinite(w.x) || !std::isfinite(w.y) || !std::isfinite(w.z)) { badVert = true; break; }
                    m.wverts.push_back(w);
                }
                if (badVert || m.wverts.size() < 3) { nBadVert++; continue; }
                m.wtris = geo.tris;   // cache build 時に検証済み

                // 検証: ワールド頂点の重心が実bounds中心(comp+0x178)に近いか
                //   comp原点(ft.Translation)はジオメトリ中心から遠い場合があるため
                //   UPrimitiveComponent::Bounds を主アンカーにする
                float cx = 0, cy = 0, cz = 0;
                for (auto& v : m.wverts) { cx += v.x; cy += v.y; cz += v.z; }
                cx /= m.wverts.size(); cy /= m.wverts.size(); cz /= m.wverts.size();
                float ax = ft.Translation.x, ay = ft.Translation.y, az = ft.Translation.z;
                float maxS = std::max({ fabsf(ft.Scale3D.x), fabsf(ft.Scale3D.y), fabsf(ft.Scale3D.z), 1.f });
                float maxD = std::max(5000.f,
                    geo.boundsRadius > 0 ? geo.boundsRadius * maxS * 4.f : 20000.f);
                float bnd[7] = { 0 };
                if (dma.Read(comp + 0x178, bnd, sizeof(bnd))
                    && std::isfinite(bnd[0]) && std::isfinite(bnd[6]) && bnd[6] > 1.f && bnd[6] < 1e6f) {
                    ax = bnd[0]; ay = bnd[1]; az = bnd[2];          // Bounds.Origin (世界空間)
                    maxD = std::max(maxD, bnd[6] * 3.f + 2000.f);   // 実bounds半径ベース
                }
                float dx = cx - ax, dy = cy - ay, dz = cz - az;
                float dc = sqrtf(dx*dx + dy*dy + dz*dz);
                if (dc > maxD) {
                    char mname[128] = { 0 };
                    g_fn.ClassName(dma, smesh, mname, sizeof(mname));
                    Log("  [skip] %s centroid %.0fm from comp pos (bad transform?)\n",
                        mname, dc / 100.f);
                    continue;
                }

                totalV += m.wverts.size(); totalT += m.wtris.size() / 3;
                out.push_back(std::move(m));
            }
        }
        Log("  progress: actors=%llu smc=%llu verts=%llu tris=%llu\n",
            (unsigned long long)nActors, (unsigned long long)nSMC,
            (unsigned long long)totalV, (unsigned long long)totalT);
    }

    Log("[+] done: actors=%llu comps=%llu smc=%llu ismc=%llu brush=%llu uniqMesh=%zu rdMesh=%llu bsMesh=%llu inst=%zu verts=%llu tris=%llu\n"
        "     [fail] c2w=%llu badVert=%llu noSmesh=%llu\n",
        (unsigned long long)nActors, (unsigned long long)nComps,
        (unsigned long long)nSMC, (unsigned long long)nISMC,
        (unsigned long long)nBrush,
        g_meshCache.size(), (unsigned long long)nRDMesh, (unsigned long long)nBSMesh,
        out.size(),
        (unsigned long long)totalV, (unsigned long long)totalT,
        (unsigned long long)nC2WFail, (unsigned long long)nBadVert, (unsigned long long)nNoSmesh);
    Log("     ismcInst=%llu\n", (unsigned long long)nIsmcInst);
    // compクラスヒストグラム (top 15)
    {
        std::vector<std::pair<uint64_t, int>> sv(g_clsHist.begin(), g_clsHist.end());
        std::sort(sv.begin(), sv.end(), [](auto& a, auto& b) { return a.second > b.second; });
        Log("[+] comp classes:\n");
        int shown = 0;
        for (auto& [cls, cnt] : sv) {
            if (shown++ >= 15) break;
            char nm[96] = "?";
            g_fn.Decode(dma, dma.Read<uint32_t>(cls + 0x18), nm, sizeof(nm));
            Log("    %-42s x%d\n", nm, cnt);
        }
    }

    // ---- write strinova_mesh.bin ----
    FILE* f = fopen("strinova_mesh.bin", "wb");
    if (!f) { Log("[!] can't write mesh.bin\n"); return 1; }
    uint32_t magic = 0x534D5348u; // 'SMSH'
    uint32_t nm = (uint32_t)out.size();
    fwrite(&magic, 4, 1, f); fwrite(&nm, 4, 1, f);
    for (auto& m : out) {
        uint32_t nv = (uint32_t)m.wverts.size(), nt = (uint32_t)(m.wtris.size() / 3);
        fwrite(&nv, 4, 1, f); fwrite(&nt, 4, 1, f);
        fwrite(m.wverts.data(), 12, nv, f);
        fwrite(m.wtris.data(), 12, nt, f);
    }
    fclose(f);
    Log("[+] wrote strinova_mesh.bin (%zu meshes)\n", out.size());
    return 0;
}
