#pragma once
// game.h — Strinova DMA リーダコア
//   UWorld → GameInstance → LocalPlayer → PC → pawn/cam → PlayerArray → 各pawn
//   scatter DMA バッチ読み + ポインタキャッシュ + 動的オフセット検出 + 骨格名解決
//
//   エンティティは「ワールド座標のみ」を保持 — スクリーン変換は描画層の責務
//   (sx/sy/fx/fy は aimbot/trigger のターゲット選択向け互換値として残す)
#include "log.h"
#include "dma.h"
#include "math.h"
#include "offsets.h"
#include "fname.h"
#include "physx.h"
#include <vector>
#include <string>
#include <set>
#include <mutex>
#include <unordered_map>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cmath>

struct TArrayHdr { uint64_t ptr; uint32_t count; uint32_t max; };

// ---- 骨格データ: USkeletalMesh::RefSkeleton (FMeshBoneInfo) から解決 ----
//   parent[i] = 骨iの親インデックス → 正しいスケルトン接続
//   byName    = 骨名 → インデックス (aim部位・主要関節特定用)
struct SkelData {
    bool ok = false;
    std::vector<int> parent;                       // ボーン数
    std::unordered_map<std::string, int> byName;
    int head = -1, neck = -1, chest = -1, pelvis = -1;
};

struct Entity {
    uint64_t pawn = 0, mesh = 0, root = 0;
    uint64_t t = 0;                 // スナップショット時刻 (ms) — 描画補間用
    FVector  pos;                   // 足元 (root component)
    FVector  head;                  // 頭ワールド座標
    // healthMax=0 = HP未読み取り (不明)。100にするとalive()がhealth>0で死体扱いになる罠
    float    health = 0, healthMax = 0.f;
    float    armor = 0, armorMax = 0;   // アーマー/シールド合計
    int      team   = -1;
    int      lifeState = 0;         // 1-3=生存, 4=ダウン, 5=死亡
    bool     paper   = false;       // 弦化(2D)中
    bool     visible = false;
    float    lastRT  = 0;
    uint8_t  renderedFlag = 0;
    bool     rtFrozen = false;
    float    yaw = 0.f;
    bool     hasYaw = false;
    std::string name;
    FVector  chest, pelvis, foot;
    bool     hasFoot = false, hasChest = false, hasPelvis = false;
    bool     isMe = false;
    FVector  vel;
    std::vector<FVector> bonesW;    // 全ボーンワールド座標
    const SkelData* skel = nullptr; // 骨格 (nullptr = 未解決)
    // ---- aim/trigger向け互換のスクリーン値 (reader tick時点。描画はesp側で再計算) ----
    float    sx = 0, sy = 0;        // head
    float    fx = 0, fy = 0;        // feet
    float    chx = 0, chy = 0;      // chest
    float    plx = 0, ply = 0;      // pelvis
    bool     onScreen = false;
    // HP読めたならhp>0、読めなければlifeStateの4/5のみ除外。
    // lifeStateが読み壊れ(巨大int/float bits)でも4/5に偶然一致すると
    // 生きてる敵が死体扱い→ESPから消える → 範囲外は生存扱い
    bool     alive() const {
        if (healthMax >= 10.f && healthMax <= 1000.f) return health > 0.f;
        if (lifeState >= 0 && lifeState <= 5) return lifeState != 4 && lifeState != 5;
        return true;
    }
};

struct ViewState {
    FVector  camLoc;
    FRotator camRot;
    float    fov = 90.f;
    int      myTeam = -1;
    FVector  myPos;
};

class Game {
public:
    DMA* dma;
    int screenW = 1920, screenH = 1080;   // W2S空間 = ゲーム描画解像度
    int outW   = 1920, outH   = 1080;     // 描画空間 = モニタ解像度
    float calX = 1.f, calY = 1.f;
    float zOff = 0.f;
    int   visMode = 0;

    // W2S(ゲーム解像度) → モニタ描画座標変換
    void ToDraw(float& x, float& y) const {
        x = outW * 0.5f + (x - screenW * 0.5f) * (outW / (float)screenW) * calX;
        y = outH * 0.5f + (y - screenH * 0.5f) * (outH / (float)screenH) * calY;
    }

    ViewState view;
    std::vector<Entity> ents;
    std::mutex mtx;

    float headZ = 80.f;
    bool  teamCheck = true;
    int   lastCandCount = 0;
    int   lastShownCount = 0;

private:
    uint64_t world_ = 0, gameState_ = 0, myPawn_ = 0;

    struct CacheEnt { Entity e; int age; uint64_t tick; };
    std::unordered_map<uint64_t, CacheEnt> cache_;

    // pawn生存中は不変なポインタ郡 — フル解決は1回だけ
    struct PawnInfo {
        uint64_t ps = 0, pawn = 0, root = 0, mesh = 0, lsc = 0, asc = 0;
        uint64_t attrPtr = 0; uint32_t attrCount = 0;
        uint64_t attr0 = 0, attr1 = 0;
        uint64_t bonePtr = 0; uint32_t boneCnt = 0;
        uint64_t boneArrOff = 0;    // ComponentSpaceTransformsArray[0] のmesh内offset
        uint64_t readIdxOff = 0;    // CurrentReadComponentTransforms のoffset
        uint64_t c2wOff = 0;        // per-pawn (mesh comp差異対応)
        uint64_t lastWalk = 0;
        int      fails = 0;
        std::string name;
        const SkelData* skel = nullptr;
        int      bHead = -1, bNeck = -1, bChest = -1, bPelvis = -1;
    };
    static bool okp(uint64_t p) { return p > 0x10000 && p < 0x800000000000; }
    std::unordered_map<uint64_t, PawnInfo> pinfo_;

    // 動的検出のキャッシュ (永続化対象)
    uint64_t c2wOff_ = 0;
    uint64_t lastRtOff_ = 0;
    uint64_t yawOff_ = 0;
    int      boneArr_ = -1;
    bool     rtTried_ = false;
    uint64_t nameOff_ = 0;
    bool     nameTried_ = false;
    std::unordered_map<uint64_t, uint64_t> rtFresh_;
    struct PhysXCache { bool vis; float t; };
    std::unordered_map<uint64_t, PhysXCache> physxCache_;
    bool physxStaleWarned_ = false;

    uint64_t pc_ = 0, cam_ = 0;
    uint64_t ctrlRotOff_ = 0;   // PlayerController::ControlRotation 動的検出
    uint64_t yawScaleOff_ = 0, pitchScaleOff_ = 0;  // InputYawScale/InputPitchScale
    // PlayerInput経路の実効感度係数:
    //   deg = count × MouseSensitivity(uinput) × AxisSens × InputYawScale(pc)
    uint64_t playerInputOff_ = 0;   // pc+off → UPlayerInput*
    uint64_t uinputObj_ = 0;        // UPlayerInput 実体
    uint64_t mouseSensOff_ = 0;     // uinput+off → MouseSensitivity float
    float    axisSensX_ = 0, axisSensY_ = 0;   // AxisProperties["MouseX/Y"].Sensitivity
    bool sensTried_ = false;
    uint64_t worldWalkT_ = 0;
    uint64_t myRoot_ = 0, myPs_ = 0, cachedPawn_ = 0;

    // ---- 骨格解決 (FName + SkeletalMesh::RefSkeleton) ----
    FNameDecoder fnd;
    bool fndInit = false;
    bool smOffTried = false;
    bool skelNamesDumped_ = false;                     // 骨名一覧ダンプ済み
    int  smOff = -1;                                   // USkeletalMeshComponent::SkeletalMesh
    std::unordered_map<uint64_t, SkelData> skels_;     // key = USkeletalMesh ptr

public:
    bool UpdateWorld() {
        uint64_t world = dma->Read<uint64_t>(dma->base + Off::GWorld);
        if (!world) return false;
        world_ = world;

        uint64_t now = GetTickCount64();
        if (!pc_ || !cam_ || now - worldWalkT_ > 3000) {
            if (!WalkWorld(world)) { pc_ = cam_ = 0; return false; }
            worldWalkT_ = now;
        }

        auto s = dma->ScatterBegin();
        uint64_t pawn = 0, myRoot = 0, myPs = 0;
        uint64_t pov = cam_ + Off::CM_POV;
        uint8_t team = 0;
        DMA::ScatterAdd(s, pc_ + Off::PC_AckPawn, &pawn, 8);
        DMA::ScatterAdd(s, pov,        &view.camLoc, sizeof(FVector));
        DMA::ScatterAdd(s, pov + 0xC,  &view.camRot, sizeof(FRotator));
        DMA::ScatterAdd(s, pov + 0x18, &view.fov,    sizeof(float));
        if (myRoot_ && myPs_) {
            DMA::ScatterAdd(s, myRoot_ + Off::SC_RelativeLocation, &view.myPos, sizeof(FVector));
            DMA::ScatterAdd(s, myPs_   + Off::PS_TeamID,           &team, 1);
        }
        DMA::ScatterExec(s);
        myPawn_ = pawn;
        if (myPs_ && pawn == cachedPawn_) view.myTeam = team;

        // ControlRotation動的検出 (1回): pc_内でcamRotに一致するFRotatorを探す
        //   aimbotはPOV(=ctrl+反動合成)ではなくマウスが実際に駆動する
        //   ControlRotation基準で誤差を計るべき — 反動層との振動を防ぐ
        if (pc_ && !ctrlRotOff_ && std::isfinite(view.camRot.Yaw)) {
            uint8_t blk[0x300];
            if (dma->Read(pc_ + 0x150, blk, sizeof(blk))) {
                for (int o = 0; o <= (int)sizeof(blk) - 12; o += 4) {
                    float p = *(float*)&blk[o], y = *(float*)&blk[o + 4];
                    if (!std::isfinite(p) || !std::isfinite(y)) continue;
                    if (fabsf(p - view.camRot.Pitch) < 1.f
                        && fabsf(y - view.camRot.Yaw) < 1.f) {
                        ctrlRotOff_ = 0x150 + o;
                        dbglog("[+] ControlRotation = pc+0x%llX\n",
                               (unsigned long long)ctrlRotOff_);
                        break;
                    }
                }
            }
        }
        // InputYawScale/InputPitchScale 動的検出 (1回):
        //   回転deg = mouseCount × InputYawScale → counts/deg = 1/scale
        //   UClassのプロパティ名でオフセットを引く (感度値はゲームが書き込む)
        if (pc_ && (!sensTried_ || !uinputObj_)) {
            if (!fndInit) {
                fndInit = fnd.Init(*dma, Off::GNames, Off::GObjects, dbglog);
            }
            if (fndInit) {
                uint64_t cls = dma->Read<uint64_t>(pc_ + 0x10);
                if (FNameDecoder::okPtr(cls)) {
                    if (!sensTried_) {
                        sensTried_ = true;
                        int yo = fnd.FindPropOff(*dma, cls, "InputYawScale");
                        int po = fnd.FindPropOff(*dma, cls, "InputPitchScale");
                        yawScaleOff_   = yo > 0 ? (uint64_t)yo : 0;
                        pitchScaleOff_ = po > 0 ? (uint64_t)po : 0;
                        dbglog("[+] InputYawScale = pc+0x%llX  InputPitchScale = pc+0x%llX\n",
                               (unsigned long long)yawScaleOff_,
                               (unsigned long long)pitchScaleOff_);
                    }
                    if (uinputObj_) { /* 既取得 */ } else {
                    // ---- PlayerInput → MouseSensitivity / AxisProperties ----
                    // deg = count × MouseSensitivity × AxisSens × InputYawScale
                    // (× ゲーム独自sens?) — 全乗算をメモリから直接組み立てる
                    int piOff = fnd.FindPropOff(*dma, cls, "PlayerInput");
                    if (piOff > 0) {
                        playerInputOff_ = (uint64_t)piOff;
                        uint64_t piObj = dma->Read<uint64_t>(pc_ + playerInputOff_);
                        dbglog("[+] PlayerInput = pc+0x%llX -> 0x%llx\n",
                               (unsigned long long)playerInputOff_,
                               (unsigned long long)piObj);
                        if (FNameDecoder::okPtr(piObj)) {
                            uinputObj_ = piObj;
                            uint64_t picls = dma->Read<uint64_t>(piObj + 0x10);
                            char cn[128];
                            if (fnd.ClassName(*dma, piObj, cn, sizeof(cn)))
                                dbglog("[+] PlayerInput class = %s\n", cn);
                            int mo = fnd.FindPropOff(*dma, picls, "MouseSensitivity");
                            mouseSensOff_ = mo > 0 ? (uint64_t)mo : 0;
                            dbglog("[+] MouseSensitivity = uinput+0x%llX\n",
                                   (unsigned long long)mouseSensOff_);
                            // AxisProperties: TMap<FName, FAxisProperties>
                            //   TMap+0=TSet+0=TSparseArray{Data+0,Num+8}
                            //   element stride 0x20: FName(8) + FAxisProp(16) + hash(8)
                            //   FAxisProperties: DeadZone+0 Sensitivity+4 Exponent+8 Invert+C
                            int axo = fnd.FindPropOff(*dma, picls, "AxisProperties");
                            if (axo > 0) {
                                uint64_t data = dma->Read<uint64_t>(piObj + axo);
                                int32_t num = dma->Read<int32_t>(piObj + axo + 8);
                                if (FNameDecoder::okPtr(data) && num > 0 && num < 256) {
                                    std::vector<uint8_t> els((size_t)num * 0x20);
                                    if (dma->Read(data, els.data(), (DWORD)els.size())) {
                                        for (int i = 0; i < num; i++) {
                                            uint8_t* el = els.data() + i * 0x20;
                                            char kn[128];
                                            if (!fnd.Decode(*dma, *(uint32_t*)el, kn, sizeof(kn))) continue;
                                            float sens = *(float*)(el + 0x08 + 4);
                                            dbglog("  [axis] %s sens=%.4f\n", kn, sens);
                                            if (!strcmp(kn, "MouseX")) axisSensX_ = sens;
                                            if (!strcmp(kn, "MouseY")) axisSensY_ = sens;
                                        }
                                    }
                                }
                            }
                            // 全FloatPropertyダンプ — Strinova独自sensの名前を探す
                            dbglog("[uinput] FloatProperty dump:\n");
                            fnd.DumpProps(*dma, picls, dbglog, "FloatProperty", nullptr, 150);
                        }
                        // PlayerControllerサブクラス側の sens 系floatも探す
                        dbglog("[pc] 'sens' props:\n");
                        fnd.DumpProps(*dma, cls, dbglog, nullptr, "sens");
                        dbglog("[pc] 'aim' props:\n");
                        fnd.DumpProps(*dma, cls, dbglog, nullptr, "aim");
                        dbglog("[pc] 'mouse' props:\n");
                        fnd.DumpProps(*dma, cls, dbglog, nullptr, "mouse");
                    }
                    }   // !uinputObj_
                }
            }
        }
        if (!pawn) { cachedPawn_ = 0; DMA::ScatterEnd(s); return true; }

        if (pawn != cachedPawn_ || !myRoot_ || !myPs_) {
            if (pawn != cachedPawn_) { myRoot_ = 0; myPs_ = 0; }
            VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
            DMA::ScatterAdd(s, pawn + Off::A_RootComponent,   &myRoot, 8);
            DMA::ScatterAdd(s, pawn + Off::APawn_PlayerState, &myPs,   8);
            DMA::ScatterExec(s);
            if (myRoot) {
                myRoot_ = myRoot; myPs_ = myPs; cachedPawn_ = pawn;
                VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
                DMA::ScatterAdd(s, myRoot + Off::SC_RelativeLocation, &view.myPos, sizeof(FVector));
                if (myPs) DMA::ScatterAdd(s, myPs + Off::PS_TeamID, &team, 1);
                DMA::ScatterExec(s);
                if (myPs) view.myTeam = team;
            }
        }
        DMA::ScatterEnd(s);
        return true;
    }

private:
    bool WalkWorld(uint64_t world) {
        auto s = dma->ScatterBegin();
        uint64_t gi = 0, gs = 0;
        DMA::ScatterAdd(s, world + Off::W_GameInstance, &gi, 8);
        DMA::ScatterAdd(s, world + Off::W_GameState,    &gs, 8);
        DMA::ScatterExec(s);
        if (!gi || !gs) { DMA::ScatterEnd(s); return false; }
        gameState_ = gs;

        uint64_t lpArr = 0;
        VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
        DMA::ScatterAdd(s, gi + Off::GI_LocalPlayers, &lpArr, 8);
        DMA::ScatterExec(s);
        if (!lpArr) { DMA::ScatterEnd(s); return false; }

        uint64_t local = 0;
        VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
        DMA::ScatterAdd(s, lpArr, &local, 8);
        DMA::ScatterExec(s);
        if (!local) { DMA::ScatterEnd(s); return false; }

        uint64_t pc = 0;
        VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
        DMA::ScatterAdd(s, local + Off::LP_Controller, &pc, 8);
        DMA::ScatterExec(s);
        if (!pc) { DMA::ScatterEnd(s); return false; }
        pc_ = pc;

        uint64_t cam = 0;
        VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
        DMA::ScatterAdd(s, pc + Off::PC_CameraManager, &cam, 8);
        DMA::ScatterExec(s);
        DMA::ScatterEnd(s);
        if (!cam) return false;
        cam_ = cam;
        myRoot_ = 0; myPs_ = 0; cachedPawn_ = 0;
        return true;
    }

    // ---- USkeletalMeshComponent → SkeletalMesh → RefSkeleton(FMeshBoneInfo[]) ----
    //   FMeshBoneInfo = { FName Name(8B); int32 ParentIndex; FColor Color } = 0x10
    //   骨名+親indexを得て正しい骨格階層を構築。skeleton解決はSkeletalMesh毎1回。
    const SkelData* ResolveSkel(uint64_t mesh, uint32_t boneCnt) {
        if (!fndInit) {
            fndInit = fnd.Init(*dma, Off::GNames, Off::GObjects, dbglog);
            if (!fndInit) dbglog("[!] FNamePool init failed — skeleton names unavailable\n");
        }
        if (!fndInit || !mesh || boneCnt < 10 || boneCnt > 400) return nullptr;
        if (!smOffTried) {
            smOffTried = true;
            uint64_t cls = dma->Read<uint64_t>(mesh + 0x10);
            if (FNameDecoder::okPtr(cls))
                smOff = fnd.FindPropOff(*dma, cls, "SkeletalMesh");
            dbglog("[skel] SkeletalMesh prop = +0x%X\n", smOff);
        }
        if (smOff <= 0) return nullptr;
        uint64_t sm = dma->Read<uint64_t>(mesh + smOff);
        if (!FNameDecoder::okPtr(sm)) {
            static bool w1 = false;
            if (!w1) { w1 = true; dbglog("[skel] SkeletalMesh ptr bad (mesh+0x%X)\n", smOff); }
            return nullptr;
        }
        auto it = skels_.find(sm);
        if (it != skels_.end()) return it->second.ok ? &it->second : nullptr;

        SkelData sd;
        // USkeletalMesh内を走査: TArray{ptr,cnt} で cnt==boneCnt のものが
        // RefSkeletonの先頭 TArray<FMeshBoneInfo> (ほぼ一意に特定できる)
        // FMeshBoneInfo = FName(8) + int32 ParentIndex [+ FColor] → stride 0x10 or 0x0C
        std::vector<uint8_t> blk(0x600);
        if (dma->Read(sm + 0x30, blk.data(), blk.size())) {
            for (int o = 0; o <= (int)blk.size() - 0x10; o += 8) {
                uint64_t ptr = *(uint64_t*)&blk[o];
                int32_t  cnt = *(int32_t*)&blk[o + 8];
                if (!FNameDecoder::okPtr(ptr) || cnt != (int32_t)boneCnt) continue;
                for (int stride : { 0x10, 0x0C }) {
                    std::vector<uint8_t> recs((size_t)cnt * stride);
                    if (!dma->Read(ptr, recs.data(), recs.size())) continue;
                    auto rd = [&](int i, uint32_t& ni, int32_t& pa) {
                        ni = *(uint32_t*)&recs[(size_t)i * stride];
                        pa = *(int32_t*)(&recs[(size_t)i * stride + 8]);
                    };
                    uint32_t n0; int32_t p0; rd(0, n0, p0);
                    if (p0 != -1) break;                    // 骨0は必ずroot(parent=-1)
                    char nm[128];
                    if (!fnd.Decode(*dma, n0, nm, sizeof(nm))) continue;
                    sd.parent.resize(cnt);
                    sd.byName.reserve(cnt);
                    int bad = 0, named = 0;
                    for (int i = 0; i < cnt; i++) {
                        uint32_t ni; int32_t pa; rd(i, ni, pa);
                        if (pa < -1 || pa >= cnt) { bad++; pa = -1; }
                        sd.parent[i] = pa;
                        char bn[128];
                        if (fnd.Decode(*dma, ni, bn, sizeof(bn))) {
                            sd.byName.emplace(bn, i);
                            named++;
                        }
                    }
                    // 妥当性: 親index違反 <25% かつ 名前解決 >50%
                    if (bad > cnt / 4 || named < cnt / 2) {
                        sd.parent.clear(); sd.byName.clear(); continue;
                    }
                    // 部位検出: 完全一致 → 部分一致(大小無視) → 親チェーンfallback
                    auto named2 = [&](const char* n) {
                        auto i2 = sd.byName.find(n);
                        return i2 != sd.byName.end() ? i2->second : -1;
                    };
                    // subを含む骨 (wantMax=true で最大index=最上位spine等)
                    auto contains = [&](const char* sub, bool wantMax = false) -> int {
                        std::string ls = sub;
                        for (auto& c : ls) c = (char)tolower((unsigned char)c);
                        int found = -1;
                        for (auto& [n, i] : sd.byName) {
                            std::string ln = n;
                            for (auto& c : ln) c = (char)tolower((unsigned char)c);
                            if (ln.find(ls) == std::string::npos) continue;
                            if (!wantMax) return (int)i;
                            if (found < 0 || (int)i > found) found = (int)i;
                        }
                        return found;
                    };
                    sd.head   = named2("head");        if (sd.head < 0) sd.head = contains("head");
                    sd.neck   = named2("neck_01");     if (sd.neck < 0) sd.neck = contains("neck");
                    sd.chest  = named2("spine_03");
                    if (sd.chest < 0) sd.chest = named2("spine_02");
                    if (sd.chest < 0) sd.chest = named2("spine_01");
                    if (sd.chest < 0) sd.chest = contains("spine", true);
                    sd.pelvis = named2("pelvis");      if (sd.pelvis < 0) sd.pelvis = contains("pelvis");
                    if (sd.pelvis < 0) sd.pelvis = contains("hips");
                    if (sd.pelvis < 0) sd.pelvis = contains("hip");
                    // 親チェーンfallback: neckの親≈chest, headの親≈neck, rootの子≈pelvis
                    if (sd.neck < 0 && sd.head >= 0) sd.neck = sd.parent[sd.head];
                    if (sd.chest < 0 && sd.neck >= 0) sd.chest = sd.parent[sd.neck];
                    if (sd.pelvis < 0 && cnt > 1) sd.pelvis = 1;   // 骨1=通常pelvis
                    if (sd.head < 0 && sd.neck >= 0) {
                        // head = neckの子 (neck→head が1対1で繋がる)
                        for (int i = 0; i < cnt; i++)
                            if (sd.parent[i] == sd.neck) { sd.head = i; break; }
                    }
                    sd.ok = true;
                    dbglog("[skel] resolved sm=0x%llx ref=+0x%X stride=0x%X bones=%d "
                           "head=%d neck=%d chest=%d pelvis=%d\n",
                           (unsigned long long)sm, 0x30 + o, stride, cnt,
                           sd.head, sd.neck, sd.chest, sd.pelvis);
                    // 初回だけ骨名ダンプ (命名規則把握用)
                    if (!skelNamesDumped_) {
                        skelNamesDumped_ = true;
                        dbglog("[skel] names:");
                        int n2 = 0;
                        for (auto& [nm2, i2] : sd.byName) {
                            dbglog(" %s", nm2.c_str());
                            if (++n2 >= 40) break;
                        }
                        dbglog("\n");
                    }
                    break;
                }
                if (sd.ok) break;
            }
        }
        auto& ref = skels_[sm];
        ref = std::move(sd);
        if (!ref.ok) dbglog("[skel] RefSkeleton not found on sm=0x%llx (boneCnt=%u)\n",
                            (unsigned long long)sm, boneCnt);
        return ref.ok ? &ref : nullptr;
    }

public:
    void UpdateEntities() {
        TArrayHdr arr = dma->Read<TArrayHdr>(gameState_ + Off::GS_PlayerArray);
        if (!arr.ptr || !arr.count || arr.count > 64) return;
        auto pstates = dma->ReadArray<uint64_t>(arr.ptr, arr.count);
        int candCount = (int)arr.count;
        std::vector<Entity> built;
        for (auto& kv : cache_) kv.second.age++;

        uint64_t now = GetTickCount64();

        // ---- pass A: PlayerState -> pawn+team (pawnは再スポーンで変わるので毎回) ----
        struct Cand { uint64_t ps = 0, pawn = 0; uint8_t team = 0, flags2d = 0; };
        std::vector<Cand> cands(pstates.size());
        auto s = dma->ScatterBegin();
        for (size_t i = 0; i < pstates.size(); i++) {
            if (!pstates[i]) continue;
            cands[i].ps = pstates[i];
            DMA::ScatterAdd(s, pstates[i] + Off::PS_PawnPrivate, &cands[i].pawn, 8);
            DMA::ScatterAdd(s, pstates[i] + Off::PS_TeamID,      &cands[i].team, 1);
        }
        DMA::ScatterExec(s);

        // ---- pass W: 未解決pawnのみフルウォーク (pinfo_キャッシュで通常スキップ) ----
        std::vector<int> needWalk;
        for (size_t i = 0; i < cands.size(); i++) {
            auto& c = cands[i];
            if (!c.pawn) continue;
            auto it = pinfo_.find(c.pawn);
            bool stale = it == pinfo_.end()
                      || !it->second.root
                      || it->second.fails >= 3
                      || now - it->second.lastWalk > 30000;
            if (stale) needWalk.push_back((int)i);
            else it->second.ps = c.ps;
        }
        if (!needWalk.empty()) {
            std::vector<PawnInfo> nw(needWalk.size());
            VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
            for (size_t k = 0; k < needWalk.size(); k++) {
                auto& c = cands[needWalk[k]]; auto& w = nw[k];
                w.pawn = c.pawn; w.ps = c.ps;
                DMA::ScatterAdd(s, c.pawn + Off::A_RootComponent,       &w.root,    8);
                DMA::ScatterAdd(s, c.pawn + Off::AC_Mesh,               &w.mesh,    8);
                DMA::ScatterAdd(s, c.pawn + Off::CY_LifeStateComponent, &w.lsc,     8);
                DMA::ScatterAdd(s, c.pawn + Off::CY_AbilitySystem,      &w.asc,     8);
                DMA::ScatterAdd(s, c.pawn + Off::CY_Flags2D,            &cands[needWalk[k]].flags2d, 1);
            }
            DMA::ScatterExec(s);

            struct W2 { uint64_t attrPtr = 0; uint32_t attrCnt = 0;
                        uint64_t bonePtr[3]{}; uint32_t boneCnt[3]{}; };
            std::vector<W2> w2(needWalk.size());
            VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
            for (size_t k = 0; k < needWalk.size(); k++) {
                auto& w = nw[k]; auto& x = w2[k];
                if (w.asc) {
                    DMA::ScatterAdd(s, w.asc + Off::ASC_SpawnedAttributes,     &x.attrPtr, 8);
                    DMA::ScatterAdd(s, w.asc + Off::ASC_SpawnedAttributes + 8, &x.attrCnt, 4);
                }
                if (w.mesh) {
                    for (int ci = 0; ci < 3; ci++) {
                        DMA::ScatterAdd(s, w.mesh + Off::SK_BoneCandidates[ci],     &x.bonePtr[ci], 8);
                        DMA::ScatterAdd(s, w.mesh + Off::SK_BoneCandidates[ci] + 8, &x.boneCnt[ci], 4);
                    }
                }
            }
            DMA::ScatterExec(s);

            std::vector<std::array<uint64_t, 32>> abufs(needWalk.size());
            VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
            for (size_t k = 0; k < needWalk.size(); k++) {
                uint32_t ac = w2[k].attrCnt < 32 ? w2[k].attrCnt : 32;
                if (w2[k].attrPtr && ac)
                    DMA::ScatterAdd(s, w2[k].attrPtr, abufs[k].data(), ac * 8);
            }
            DMA::ScatterExec(s);

            // W4: 各attrsetの +0x60..0x100 ブロック (HealthMax@0x90 でlife set特定)
            std::vector<std::array<uint8_t, 0xA0>> ablk(needWalk.size() * 32);
            VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
            for (size_t k = 0; k < needWalk.size(); k++) {
                uint32_t ac = w2[k].attrCnt < 32 ? w2[k].attrCnt : 32;
                for (uint32_t j = 0; j < ac; j++) {
                    if (okp(abufs[k][j]))
                        DMA::ScatterAdd(s, abufs[k][j] + 0x60,
                                        ablk[k * 32 + j].data(), 0xA0);
                }
            }
            DMA::ScatterExec(s);

            // ボーン候補のcomponent-space判別 (全pawn共通で1回だけ)
            // ※静的キャッシュ(CachedComponentSpaceTransforms)を除外するため
            //   2回読んで実際にアニメーションしてる配列を優先する
            int& s_boneArr = boneArr_;
            if (s_boneArr == -1) {
                s_boneArr = -2;
                struct Cand {
                    uint64_t ptr = 0; uint32_t cnt = 0; int mid = 0;
                    std::vector<FTransform> snap;
                };
                Cand cand[3]; bool have[3]{};
                for (size_t k = 0; k < needWalk.size(); k++) {
                    for (int ci = 0; ci < 3; ci++) {
                        if (have[ci]) continue;
                        uint64_t ptr = w2[k].bonePtr[ci]; uint32_t cnt = w2[k].boneCnt[ci];
                        if (ptr < 0x10000 || ptr > 0x800000000000 || cnt < 15 || cnt > 300) continue;
                        auto bones = dma->ReadArray<FTransform>(ptr, cnt);
                        if (bones.empty()) continue;
                        float maxZ = 0; int badQ = 0, mid = 0;
                        for (auto& b : bones) {
                            float qn = b.Rotation.x*b.Rotation.x + b.Rotation.y*b.Rotation.y
                                     + b.Rotation.z*b.Rotation.z + b.Rotation.w*b.Rotation.w;
                            if (fabsf(qn - 1.f) > 0.2f) badQ++;
                            float z = b.Translation.z;
                            if (z > maxZ) maxZ = z;
                            if (z > 30.f && z < 210.f) mid++;
                        }
                        dbglog("    [scan] mesh+0x%llX cnt=%u mid=%d maxZ=%.0f badQ=%d\n",
                               (unsigned long long)Off::SK_BoneCandidates[ci],
                               cnt, mid, maxZ, badQ);
                        if (badQ >= (int)cnt / 4) continue;
                        cand[ci] = { ptr, cnt, mid, std::move(bones) };
                        have[ci] = true;
                    }
                    if (have[0] && have[1] && have[2]) break;
                }
                // 70ms後に再読み → 動いたtransform数でアニメ中配列を判定
                Sleep(70);
                int bestCi = -1, bestMoved = -1, bestMid = 0;
                for (int ci = 0; ci < 3; ci++) {
                    if (!have[ci]) continue;
                    auto cur = dma->ReadArray<FTransform>(cand[ci].ptr, cand[ci].cnt);
                    int moved = 0;
                    if (cur.size() == cand[ci].snap.size()) {
                        for (size_t i = 0; i < cur.size(); i++) {
                            auto& a = cand[ci].snap[i].Translation;
                            auto& b = cur[i].Translation;
                            float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
                            if (dx*dx + dy*dy + dz*dz > 0.0004f) moved++;
                        }
                    }
                    dbglog("    [scan] mesh+0x%llX moved=%d/%u\n",
                           (unsigned long long)Off::SK_BoneCandidates[ci],
                           moved, cand[ci].cnt);
                    if (moved > bestMoved ||
                        (moved == bestMoved && cand[ci].mid > bestMid)) {
                        bestMoved = moved; bestMid = cand[ci].mid; bestCi = ci;
                    }
                }
                if (bestCi >= 0) s_boneArr = bestCi;
                if (s_boneArr >= 0)
                    dbglog("[+] bone array = mesh+0x%llX (moved=%d mid=%d)\n",
                           (unsigned long long)Off::SK_BoneCandidates[s_boneArr],
                           bestMoved, bestMid);
                else
                    dbglog("[!] no component-space bone array found\n");
            }

            // pinfo_へ書き込み
            for (size_t k = 0; k < needWalk.size(); k++) {
                auto& w = nw[k]; auto& x = w2[k];
                auto& pi = pinfo_[w.pawn];
                uint64_t prevC2W = pi.c2wOff, prevMesh = pi.mesh;
                uint64_t prevBAO = pi.boneArrOff, prevRIO = pi.readIdxOff;
                pi = w;
                if (w.mesh == prevMesh) {
                    pi.c2wOff = prevC2W; pi.boneArrOff = prevBAO; pi.readIdxOff = prevRIO;
                }   // mesh変更→全部再検出
                pi.attrPtr = x.attrPtr; pi.attrCount = x.attrCnt;
                if (s_boneArr >= 0) {
                    pi.bonePtr = x.bonePtr[s_boneArr];
                    pi.boneCnt = x.boneCnt[s_boneArr];
                }
                // ComponentSpaceTransformsArray[2] 検出:
                // cnt/max一致する連続2 TArray + 直後の {0,1} int32ペアが
                // {CurrentEditable, CurrentRead}。read idxで正しいバッファを選ぶ
                if (pi.mesh && !pi.boneArrOff) {
                    std::vector<uint8_t> mblk(0x800);
                    if (dma->Read(pi.mesh + 0x300, mblk.data(), mblk.size())) {
                        for (int o = 0; o <= (int)mblk.size() - 0x80; o += 8) {
                            uint64_t p0 = *(uint64_t*)&mblk[o];
                            int32_t  c0 = *(int32_t*)&mblk[o + 8];
                            int32_t  m0 = *(int32_t*)&mblk[o + 12];
                            uint64_t p1 = *(uint64_t*)&mblk[o + 0x10];
                            int32_t  c1 = *(int32_t*)&mblk[o + 0x18];
                            int32_t  m1 = *(int32_t*)&mblk[o + 0x1C];
                            if (!okp(p0) || !okp(p1) || p0 == p1) continue;
                            if (c0 != c1 || m0 != m1) continue;
                            if (c0 < 15 || c0 > 300 || m0 < c0 || m0 > 400) continue;
                            // 配列0の中身を検証 (FTransform quat正規)
                            auto b0 = dma->ReadArray<FTransform>(p0, c0);
                            if (b0.empty()) continue;
                            int badQ = 0;
                            for (auto& b : b0) {
                                float qn = b.Rotation.x*b.Rotation.x + b.Rotation.y*b.Rotation.y
                                         + b.Rotation.z*b.Rotation.z + b.Rotation.w*b.Rotation.w;
                                if (!std::isfinite(qn) || fabsf(qn - 1.f) > 0.2f) badQ++;
                            }
                            if (badQ > c0 / 4) continue;
                            pi.boneArrOff = 0x300 + o;
                            pi.boneCnt = (uint32_t)c0;
                            // Editable,Read の {0,1}ペアを2TArray直後+0x20..0x60から探す
                            for (int io = o + 0x20;
                                 io + 8 <= o + 0x80 && io + 8 <= (int)mblk.size(); io += 4) {
                                int32_t a = *(int32_t*)&mblk[io];
                                int32_t b = *(int32_t*)&mblk[io + 4];
                                if ((a == 0 || a == 1) && (b == 0 || b == 1) && a != b) {
                                    // 宣言順: Editable先、Read後 → Readはio+4
                                    pi.readIdxOff = 0x300 + io + 4;
                                    break;
                                }
                            }
                            dbglog("[+] bones: pawn=0x%llx arrOff=0x%llX cnt=%d "
                                   "readIdx@0x%llX\n",
                                   (unsigned long long)pi.pawn,
                                   (unsigned long long)pi.boneArrOff, c0,
                                   (unsigned long long)pi.readIdxOff);
                            break;
                        }
                    }
                }
                // life set: HealthMax(0x90)が妥当かつHealth(0x80/0x84)がmax以下
                {
                    uint32_t ac = x.attrCnt < 32 ? x.attrCnt : 32;
                    for (uint32_t j = 0; j < ac; j++) {
                        if (!okp(abufs[k][j])) continue;
                        uint8_t* blk = ablk[k * 32 + j].data();
                        float hB = *(float*)(blk + (Off::AS_HealthB - 0x60));
                        float hC = *(float*)(blk + (Off::AS_Health - 0x60));
                        float hm = *(float*)(blk + (Off::AS_HealthMax - 0x60));
                        if (hm >= 50.f && hm <= 2000.f &&
                            hB >= 0.f && hB <= hm * 1.5f &&
                            hC >= 0.f && hC <= hm * 1.5f) {
                            pi.attr0 = abufs[k][j];
                            break;
                        }
                    }
                }
                // 骨格解決 (mesh+骨数確定後。失敗してもnullptrのまま)
                if (pi.mesh && pi.boneCnt)
                    pi.skel = ResolveSkel(pi.mesh, pi.boneCnt);
                if (pi.skel) {
                    pi.bHead = pi.skel->head; pi.bNeck = pi.skel->neck;
                    pi.bChest = pi.skel->chest; pi.bPelvis = pi.skel->pelvis;
                }
                pi.lastWalk = now; pi.fails = 0;
            }
        }

        // ---- pass D: 動的値を1回のscatterで全員分読む (毎フレーム) ----
        uint64_t& s_c2wOff = c2wOff_;
        uint64_t& s_lastRtOff = lastRtOff_;
        uint64_t& s_yawOff = yawOff_;
        bool& s_rtTried = rtTried_;
        struct Dyn {
            FVector  loc{};
            float    yaw = 0;
            int      lifeState = 0;
            uint8_t  rendered = 0, flags2d = 0;
            FTransform meshC2W{};
            uint64_t boneArrPtr = 0;   // 毎tick再解決 (TArray realloc対策)
            // ComponentSpaceTransformsArray[2] メタ: {ptr,cnt}
            struct { uint64_t ptr = 0; int32_t cnt = 0; } arr0, arr1;
            int32_t  readIdx = 0;
            float    lastRT = 0;
            float    hpCur = 0, hpMax = 0, arCur = 0, arMax = 0;
            float    exCur = 0, exMax = 0;
            std::vector<FTransform> bones;
        };
        std::vector<int> idx;
        static std::unordered_map<uint64_t, uint64_t> s_dropLog;
        for (size_t i = 0; i < cands.size(); i++) {
            auto& c = cands[i];
            if (!c.pawn) {
                // pawn=0: リスポーン待ち等で通常だが、特定敵が常時不可視の
                // 原因切り分け用に診断 (10s/pawnスロットル)
                auto lt = s_dropLog.find(c.ps);
                if (lt == s_dropLog.end() || now - lt->second > 10000) {
                    s_dropLog[c.ps] = now;
                    dbglog("[drop] ps=%llx pawn=0 (no pawn linked)\n",
                           (unsigned long long)c.ps);
                }
                continue;
            }
            auto it = pinfo_.find(c.pawn);
            if (it == pinfo_.end() || !it->second.root) {
                auto lt = s_dropLog.find(c.pawn);
                if (lt == s_dropLog.end() || now - lt->second > 10000) {
                    s_dropLog[c.pawn] = now;
                    dbglog("[drop] ps=%llx pawn=%llx team=%d %s (root未解決→ESP対象外)\n",
                           (unsigned long long)c.ps,
                           (unsigned long long)c.pawn, (int)c.team,
                           it == pinfo_.end() ? "no-pinfo" : "root=0");
                }
                continue;
            }
            idx.push_back((int)i);
        }
        // 2段階: D1=小さい値全員 / D2=画面内&生存のみボーン+C2W
        std::vector<Dyn> det(idx.size());
        VMMDLL_Scatter_Clear(s, dma->pid, VMMDLL_FLAG_NOCACHE);
        for (size_t k = 0; k < idx.size(); k++) {
            auto& pi = pinfo_[cands[idx[k]].pawn];
            auto& d  = det[k];
            DMA::ScatterAdd(s, pi.root + Off::SC_RelativeLocation, &d.loc, sizeof(FVector));
            if (s_yawOff)
                DMA::ScatterAdd(s, pi.root + s_yawOff, &d.yaw, 4);
            DMA::ScatterAdd(s, pi.pawn + Off::CY_Flags2D,          &d.flags2d, 1);
            if (pi.lsc)  DMA::ScatterAdd(s, pi.lsc + Off::LS_RunningStateType, &d.lifeState, 4);
            if (pi.mesh) {
                DMA::ScatterAdd(s, pi.mesh + Off::SK_RecentlyRendered, &d.rendered, 1);
                if (s_lastRtOff)
                    DMA::ScatterAdd(s, pi.mesh + s_lastRtOff, &d.lastRT, 4);
                if (pi.boneArrOff) {
                    // ダブルバッファ: 両TArrayのメタ + read indexを毎tick読む
                    DMA::ScatterAdd(s, pi.mesh + pi.boneArrOff,        &d.arr0, 0x10);
                    DMA::ScatterAdd(s, pi.mesh + pi.boneArrOff + 0x10, &d.arr1, 0x10);
                    if (pi.readIdxOff)
                        DMA::ScatterAdd(s, pi.mesh + pi.readIdxOff, &d.readIdx, 4);
                } else if (boneArr_ >= 0 && pi.boneCnt >= 15 && pi.boneCnt <= 300) {
                    DMA::ScatterAdd(s, pi.mesh + Off::SK_BoneCandidates[boneArr_],
                                    &d.boneArrPtr, 8);
                }
            }
            if (pi.attr0) {
                DMA::ScatterAdd(s, pi.attr0 + Off::AS_Health,        &d.hpCur,  4);
                DMA::ScatterAdd(s, pi.attr0 + Off::AS_HealthMax,     &d.hpMax,  4);
                DMA::ScatterAdd(s, pi.attr0 + Off::AS_Armor,         &d.arCur,  4);
                DMA::ScatterAdd(s, pi.attr0 + Off::AS_ArmorMax,      &d.arMax,  4);
                DMA::ScatterAdd(s, pi.attr0 + Off::AS_ExtraArmor,    &d.exCur,  4);
                DMA::ScatterAdd(s, pi.attr0 + Off::AS_ExtraArmorMax, &d.exMax,  4);
            }
        }
        DMA::ScatterExec(s);

        // ボーン+C2Wが必要なpawn判定 (画面内±400px & 生存)
        std::vector<bool> needB(idx.size(), false);
        float myRT = 0;
        {
            for (size_t k = 0; k < idx.size(); k++) {
                auto& c = cands[idx[k]]; auto& d = det[k];
                auto& pi = pinfo_[c.pawn];
                if (c.pawn == myPawn_) { myRT = d.lastRT; continue; }
                if (!pi.mesh || !pi.bonePtr) continue;
                if (d.hpMax >= 10.f && d.hpMax <= 1000.f && d.hpCur <= 0.f) continue;
                if (!std::isfinite(d.loc.x)) continue;
                float psx, psy;
                if (WorldToScreen(d.loc, view.camLoc, view.camRot, view.fov,
                                  screenW, screenH, psx, psy)) {
                    needB[k] = (psx > -400.f && psx < screenW + 400.f &&
                                psy > -400.f && psy < screenH + 400.f);
                }
            }
        }
        {
            bool any = false;
            for (size_t k = 0; k < idx.size(); k++) {
                if (!needB[k]) continue;
                any = true;
                auto& pi = pinfo_[cands[idx[k]].pawn];
                auto& d  = det[k];
                DMA::ScatterAdd(s, pi.mesh + (pi.c2wOff ? pi.c2wOff :
                                    s_c2wOff ? s_c2wOff : Off::SK_CompToWorld),
                                &d.meshC2W, sizeof(FTransform));
                if (pi.boneArrOff) {
                    // read indexが指すバッファ = 現在フレームの有効ポーズ
                    auto& A = (d.readIdx == 1) ? d.arr1 : d.arr0;
                    auto& B = (d.readIdx == 1) ? d.arr0 : d.arr1;
                    uint64_t bp = A.ptr; uint32_t bc = (uint32_t)A.cnt;
                    if (!bp || bc < 15 || bc > 300) { bp = B.ptr; bc = (uint32_t)B.cnt; }
                    if (bp && bc >= 15 && bc <= 300) {
                        pi.bonePtr = bp; pi.boneCnt = bc;
                    }
                } else if (d.boneArrPtr) {
                    pi.bonePtr = d.boneArrPtr;  // 最新ptrでrealloc追従
                }
                if (pi.bonePtr && pi.boneCnt >= 15 && pi.boneCnt <= 300) {
                    d.bones.resize(pi.boneCnt);
                    DMA::ScatterAdd(s, pi.bonePtr, d.bones.data(),
                                    pi.boneCnt * sizeof(FTransform));
                }
            }
            if (any) DMA::ScatterExec(s);
        }
        DMA::ScatterEnd(s);

        // ComponentToWorld検証/検出 — pawn毎 (mesh comp差異・変更に対応)
        for (size_t k = 0; k < idx.size(); k++) {
            if (!needB[k] && cands[idx[k]].pawn != myPawn_) continue;  // meshC2W未読
            auto& pi = pinfo_[cands[idx[k]].pawn];
            auto& d  = det[k];
            if (!pi.mesh || !std::isfinite(d.loc.x)) continue;
            {
                auto& q = d.meshC2W.Rotation;
                float qn = q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w;
                if (std::isfinite(qn) && fabsf(qn - 1.f) < 0.1f) {
                    if (!pi.c2wOff)
                        pi.c2wOff = s_c2wOff ? s_c2wOff : Off::SK_CompToWorld;
                    continue;   // 現行offsetで有効
                }
            }
            // 無効 → このpawnのmesh+0x100..0x300を走査して再検出
            uint8_t blk[0x200];
            if (!dma->Read(pi.mesh + 0x100, blk, sizeof(blk))) continue;
            for (int o = 0; o <= (int)sizeof(blk) - 0x30; o += 4) {
                auto& t = *(FTransform*)&blk[o];
                float qn = t.Rotation.x*t.Rotation.x + t.Rotation.y*t.Rotation.y
                         + t.Rotation.z*t.Rotation.z + t.Rotation.w*t.Rotation.w;
                if (!std::isfinite(qn) || fabsf(qn - 1.f) > 0.1f) continue;
                float sn = t.Scale3D.x*t.Scale3D.x + t.Scale3D.y*t.Scale3D.y
                         + t.Scale3D.z*t.Scale3D.z;
                if (!std::isfinite(sn) || fabsf(sn - 3.f) > 0.3f) continue;
                float dx = t.Translation.x - d.loc.x,
                      dy = t.Translation.y - d.loc.y,
                      dz = t.Translation.z - d.loc.z;
                if (dx*dx + dy*dy + dz*dz > 150.f*150.f) continue;
                pi.c2wOff = 0x100 + o;
                if (!s_c2wOff) {
                    s_c2wOff = pi.c2wOff;
                    dbglog("[+] ComponentToWorld = mesh+0x%llX\n",
                           (unsigned long long)s_c2wOff);
                }
                dbglog("[+] c2w re-detect pawn=0x%llx mesh+0x%llX\n",
                       (unsigned long long)pi.pawn,
                       (unsigned long long)pi.c2wOff);
                // このtickにも反映
                dma->Read(pi.mesh + pi.c2wOff, &d.meshC2W, sizeof(FTransform));
                break;
            }
        }

        // LastRenderTime動的検出 (1回だけ)
        if (!s_rtTried) {
            s_rtTried = true;
            auto it = pinfo_.find(myPawn_);
            if (it != pinfo_.end() && it->second.mesh) {
                uint64_t m = it->second.mesh;
                float a[160], b[160];
                if (dma->Read(m + 0x200, a, sizeof(a))) {
                    Sleep(300);
                    if (dma->Read(m + 0x200, b, sizeof(b))) {
                        for (int i = 0; i < 160; i++) {
                            float dd = b[i] - a[i];
                            if (a[i] > 10.f && a[i] < 1e7f &&
                                dd > 0.05f && dd < 1.0f) {
                                s_lastRtOff = 0x200 + (uint64_t)i * 4;
                                dbglog("[+] LastRenderTime = mesh+0x%llX (t=%.0f)\n",
                                       (unsigned long long)s_lastRtOff, a[i]);
                                break;
                            }
                        }
                        if (!s_lastRtOff)
                            dbglog("[!] LastRenderTime not found — flag fallback\n");
                    }
                }
            }
        }

        // yaw動的検出 (1回だけ)
        if (!s_yawOff) {
            auto it = pinfo_.find(myPawn_);
            if (it != pinfo_.end() && it->second.root) {
                uint8_t blk[0x300];
                if (dma->Read(it->second.root + 0x100, blk, sizeof(blk))) {
                    float cp = view.camRot.Pitch, cy = view.camRot.Yaw;
                    auto yawEq = [&](float a, float b) {
                        float d = a - b;
                        while (d > 180.f) d -= 360.f;
                        while (d < -180.f) d += 360.f;
                        return fabsf(d) < 2.f;
                    };
                    for (int o = 0; o <= (int)sizeof(blk) - 12; o += 4) {
                        float* f = (float*)&blk[o];
                        if (!std::isfinite(f[0]) || !std::isfinite(f[1]) ||
                            !std::isfinite(f[2])) continue;
                        if (f[0] < -95.f || f[0] > 95.f) continue;
                        if (f[1] < -370.f || f[1] > 370.f) continue;
                        if (fabsf(f[0] - cp) < 2.f && yawEq(f[1], cy)) {
                            s_yawOff = 0x100 + o + 4;
                            dbglog("[+] yaw = root+0x%llX (rot=%.0f,%.0f,%.0f cam=%.0f,%.0f)\n",
                                   (unsigned long long)s_yawOff,
                                   f[0], f[1], f[2], cp, cy);
                            break;
                        }
                    }
                    if (!s_yawOff)
                        dbglog("[!] yaw not found (cam %.0f,%.0f)\n", cp, cy);
                }
            }
        }

        // 名フィールド動的検出 (1回だけ)
        uint64_t& s_nameOff = nameOff_;
        bool& s_nameTried = nameTried_;
        if (!s_nameTried && cands.size() >= 3) {
            s_nameTried = true;
            std::vector<std::array<uint8_t, 0x440>> pblk(cands.size());
            {
                auto s2 = dma->ScatterBegin();
                for (size_t i = 0; i < cands.size(); i++)
                    if (cands[i].ps)
                        DMA::ScatterAdd(s2, cands[i].ps + 0x200,
                                        pblk[i].data(), 0x440);
                DMA::ScatterExec(s2);
                DMA::ScatterEnd(s2);
            }
            for (int o = 0; o <= 0x440 - 16 && !s_nameOff; o += 4) {
                int okc = 0;
                for (size_t i = 0; i < cands.size(); i++) {
                    if (!cands[i].ps) continue;
                    uint64_t ptr = *(uint64_t*)&pblk[i][o];
                    int32_t cnt  = *(int32_t*)&pblk[i][o + 8];
                    if (okp(ptr) && cnt >= 2 && cnt <= 40) okc++;
                }
                if (okc < 3) continue;
                std::set<std::wstring> seen; int good = 0;
                for (size_t i = 0; i < cands.size() && good < 5; i++) {
                    if (!cands[i].ps) continue;
                    uint64_t ptr = *(uint64_t*)&pblk[i][o];
                    int32_t cnt  = *(int32_t*)&pblk[i][o + 8];
                    if (!okp(ptr) || cnt < 2 || cnt > 40) continue;
                    std::vector<wchar_t> w(cnt);
                    if (!dma->Read(ptr, w.data(), cnt * 2)) continue;
                    w[cnt - 1] = 0;
                    int pr = 0, tot = 0;
                    for (int j = 0; w[j]; j++) { tot++; if (w[j] >= 0x20 && w[j] < 0xFFFE) pr++; }
                    if (tot < 1 || pr * 100 / (tot ? tot : 1) < 80) continue;
                    seen.insert(std::wstring(w.data()));
                    good++;
                }
                if (good >= 3 && (int)seen.size() >= 2) {
                    s_nameOff = 0x200 + o;
                    dbglog("[+] name field = ps+0x%llX (%d players ok, %zu distinct)\n",
                           (unsigned long long)s_nameOff, good, seen.size());
                    break;
                }
            }
            if (!s_nameOff) dbglog("[!] name field not found\n");
        }

        // D3: 名読み (pinfo.name空のみ)
        if (s_nameOff) {
            std::vector<uint64_t> nptr(idx.size(), 0);
            std::vector<int32_t>  ncnt(idx.size(), 0);
            std::vector<bool>     nneed(idx.size(), false);
            {
                auto s3 = dma->ScatterBegin();
                for (size_t k = 0; k < idx.size(); k++) {
                    auto& pi = pinfo_[cands[idx[k]].pawn];
                    if (pi.name.empty() && cands[idx[k]].ps) {
                        nneed[k] = true;
                        DMA::ScatterAdd(s3, cands[idx[k]].ps + s_nameOff,     &nptr[k], 8);
                        DMA::ScatterAdd(s3, cands[idx[k]].ps + s_nameOff + 8, &ncnt[k], 4);
                    }
                }
                DMA::ScatterExec(s3);
                DMA::ScatterEnd(s3);
            }
            for (size_t k = 0; k < idx.size(); k++) {
                if (!nneed[k] || !okp(nptr[k]) || ncnt[k] < 2 || ncnt[k] > 40) continue;
                std::vector<wchar_t> w(ncnt[k]);
                if (!dma->Read(nptr[k], w.data(), ncnt[k] * 2)) continue;
                w[ncnt[k] - 1] = 0;
                char mb[128];
                int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), -1,
                                            mb, sizeof(mb) - 1, nullptr, nullptr);
                if (n > 1) pinfo_[cands[idx[k]].pawn].name = mb;
            }
        }

        // ---- エンティティ組み立て ----
        int bonesCollapsed = 0, bonesUsed = 0;
        for (size_t k = 0; k < idx.size(); k++) {
            Entity e;
            auto& c = cands[idx[k]]; auto& d = det[k];
            auto& pi = pinfo_[c.pawn];
            e.t = now;
            e.pawn = c.pawn; e.mesh = pi.mesh; e.root = pi.root;
            e.pos = d.loc;
            e.team = c.team;
            e.lifeState = d.lifeState;
            e.lastRT = d.lastRT; e.renderedFlag = d.rendered;
            e.yaw = d.yaw; e.hasYaw = (s_yawOff != 0);
            e.name = pi.name;
            e.isMe = (c.pawn == myPawn_);
            e.skel = pi.skel;
            {
                auto it = cache_.find(e.pawn);
                if (it != cache_.end() && it->second.tick) {
                    float dt = (now - it->second.tick) / 1000.f;
                    if (dt > 0.001f && dt < 1.f)
                        e.vel = (e.pos - it->second.e.pos) * (1.f / dt);
                }
            }
            e.paper = (d.flags2d & 0x7) != 0;
            bool visFlag = (d.rendered & 0x20) != 0;
            bool visRT   = s_lastRtOff && myRT > 0 && fabsf(d.lastRT - myRT) < 0.8f;
            {
                auto cit = cache_.find(e.pawn);
                if (cit != cache_.end() && s_lastRtOff) {
                    float prevRT = cit->second.e.lastRT;
                    if (fabsf(d.lastRT - prevRT) > 0.001f) rtFresh_[e.pawn] = now;
                    uint64_t fresh = rtFresh_[e.pawn];
                    e.rtFrozen = fresh && (now - fresh) > 1200;
                }
            }
            bool visRTF = !e.rtFrozen;
            e.visible = pi.mesh == 0
                || (visMode == 0 ? visFlag
                  : visMode == 1 ? visRT
                  : visMode == 2 ? visFlag && visRT
                  : visMode == 4 ? visRTF
                                 : visRTF);
            if (!std::isfinite(d.loc.x) || (d.loc.x == 0 && d.loc.y == 0 && d.loc.z == 0)) {
                pi.fails++;
                // 構築はされるがpos壊れでW2S失敗→不可視 の診断
                static std::unordered_map<uint64_t, uint64_t> s_bpLog;
                auto lt = s_bpLog.find(c.pawn);
                if (lt == s_bpLog.end() || now - lt->second > 10000) {
                    s_bpLog[c.pawn] = now;
                    dbglog("[badpos] pawn=%llx root=%llx loc=(%.1f,%.1f,%.1f) fails=%d "
                           "(位置読み失敗→描画不能)\n",
                           (unsigned long long)c.pawn, (unsigned long long)pi.root,
                           d.loc.x, d.loc.y, d.loc.z, pi.fails);
                }
            } else pi.fails = 0;

            // ボーン → ワールド座標 (component-space→c2w変換)
            bool headOk = false;
            if (!d.bones.empty()) {
                auto& bones = d.bones;
                float rawMaxZ = -1e9f;
                for (auto& b : bones)
                    if (b.Translation.z > rawMaxZ) rawMaxZ = b.Translation.z;
                auto& q = d.meshC2W.Rotation;
                float qn = q.x*q.x+q.y*q.y+q.z*q.z+q.w*q.w;
                bool c2wOk = std::isfinite(qn) && fabsf(qn-1.f) < 0.1f;
                static bool s_warned = false;
                static bool s_warned2 = false;
                if (!c2wOk) {
                    // c2w不明→mesh回転が掛けられず骨位置は全て不正。潔くスキップ
                    if (!s_warned) {
                        s_warned = true;
                        dbglog("[!] CompToWorld invalid — bones skipped until re-detect\n");
                    }
                    d.bones.clear();
                    goto noBones;
                }
                if (rawMaxZ < 60.f) {
                    if (!s_warned2) {
                        s_warned2 = true;
                        dbglog("[!] bone array looks bone-space (maxZ=%.0f) — fallback box\n",
                               rawMaxZ);
                    }
                    d.bones.clear();
                    bonesCollapsed++;
                    goto noBones;
                }
                auto toWorld = [&](const FTransform& b) {
                    FVector r = BoneWorldPos(b, d.meshC2W);
                    r.z += zOff;
                    return r;
                };
                // 骨名での部位特定 (骨格解決済なら正確) → 高さヒューリスティックにフォールバック
                int hi = pi.bHead, ci = pi.bChest, pi2 = pi.bPelvis, fi = -1;
                bool headUnresolved = (hi < 0);   // 骨名解決失敗時のみmax-Z追跡
                float hz = -1.f, fz = 1e9f;
                float fzAny = 1e9f; int fiAny = -1;
                for (size_t bi = 0; bi < bones.size(); bi++) {
                    auto& t = bones[bi].Translation;
                    float xy2 = t.x*t.x + t.y*t.y;
                    if (xy2 > 1600.f) continue;
                    // 名解決失敗時: 真の最高Z骨を追跡 (hi<0ガードだと最初の骨で止まるバグ)
                    if (headUnresolved && t.z > hz && t.z < 250.f) { hi = (int)bi; hz = t.z; }
                    if (t.z < fzAny) { fiAny = (int)bi; fzAny = t.z; }
                    if (t.z >= -10.f && t.z < 60.f && t.z < fz) { fi = (int)bi; fz = t.z; }
                }
                if (fi < 0) fi = fiAny;
                // 部位は常に身長比推定:
                //   原点基準ではなく 足元〜頭の全スパンで比率 — Strinovaの
                //   コンポーネント原点はカプセル中心(+100cm付近)なので
                //   refZ*0.72 だと頭-23cmの位置(=首〜上胸)しか指せず
                //   「頭にしか吸い付かない」ように見えていた
                if (hi >= 0 && hi < (int)bones.size()) {
                    float headZc = bones[hi].Translation.z;
                    float footZc = (fi >= 0 && fi < (int)bones.size())
                                   ? bones[fi].Translation.z : headZc - 170.f;
                    float span = headZc - footZc;
                    if (span > 30.f) {
                        float cz = footZc + span * 0.72f;
                        float pz = footZc + span * 0.50f;
                        float cd = 1e9f, pd = 1e9f;
                        int cBest = -1, pBest = -1;
                        for (size_t bi = 0; bi < bones.size(); bi++) {
                            auto& t = bones[bi].Translation;
                            float xy2b = t.x*t.x + t.y*t.y;
                            if (xy2b > 900.f) continue;
                            if (fabsf(t.z - cz) < cd) { cd = fabsf(t.z - cz); cBest = (int)bi; }
                            if (fabsf(t.z - pz) < pd) { pd = fabsf(t.z - pz); pBest = (int)bi; }
                        }
                        if (cBest >= 0) ci = cBest;
                        if (pBest >= 0) pi2 = pBest;
                    }
                }
                if (hi >= 0 && hi < (int)bones.size()) {
                    e.head = toWorld(bones[hi]); headOk = true; bonesUsed++;
                }
                if (ci >= 0 && ci < (int)bones.size()) {
                    e.chest = toWorld(bones[ci]); e.hasChest = true;
                }
                if (pi2 >= 0 && pi2 < (int)bones.size()) {
                    e.pelvis = toWorld(bones[pi2]); e.hasPelvis = true;
                }
                if (fi >= 0) { e.foot = toWorld(bones[fi]); e.hasFoot = true; }
                e.bonesW.reserve(bones.size());
                for (auto& b : bones) e.bonesW.push_back(toWorld(b));
                // 部位座標の健全性 — 骨配列ティアリングで桁外れ値が混入すると
                // aimが上空/異常位置へ一瞬スナップ(ぶっとぶ)するのを防ぐ。
                // rootから5m超の部位は破棄 → 下のfallbackが身長比で埋める
                {
                    auto saneW = [&](const FVector& w) {
                        float dx = w.x - d.loc.x, dy = w.y - d.loc.y, dz = w.z - d.loc.z;
                        return std::isfinite(w.x) && dx*dx + dy*dy + dz*dz < 25.f;
                    };
                    if (headOk    && !saneW(e.head))   headOk = false;
                    if (e.hasChest  && !saneW(e.chest))  e.hasChest = false;
                    if (e.hasPelvis && !saneW(e.pelvis)) e.hasPelvis = false;
                    if (e.hasFoot   && !saneW(e.foot))   e.hasFoot = false;
                }
            }
noBones:
            if (!headOk)
                e.head = d.loc + FVector{ 0, 0, headZ + zOff };
            // 部位フォールバック: 骨が無い/部位解決失敗でも身長比で推定。
            // 未設定だと pickBone が head に落ちて「頭にしか吸い付かない」になる
            // head基準の相対オフセット (locがカプセル中心でも足元でも正しい位置になる)
            if (!e.hasChest) {
                e.chest = e.head + FVector{ 0, 0, -(headZ + zOff) * 0.30f };
                e.hasChest = true;
            }
            if (!e.hasPelvis) {
                e.pelvis = e.head + FVector{ 0, 0, -(headZ + zOff) * 0.52f };
                e.hasPelvis = true;
            }

            // ---- PhysXレイキャスト可視判定 (visMode==4) ----
            if (visMode == 4) {
                if (g_map.loaded && !e.isMe) {
                    auto& pc = physxCache_[e.pawn];
                    if (now - pc.t > 120.f) {
                        pc.t = now;
                        bool h1 = g_map.HasLineOfSight(view.camLoc, e.head);
                        bool h2 = e.hasChest
                            ? g_map.HasLineOfSight(view.camLoc, e.chest)
                            : g_map.HasLineOfSight(view.camLoc, e.pos);
                        pc.vis = h1 || h2;
                    }
                    e.visible = pc.vis;
                }
                if (g_map.loaded && e.isMe && !physxStaleWarned_
                    && !g_map.ContainsXZ(e.pos, 3000.f)) {
                    physxStaleWarned_ = true;
                    dbglog("[!] mesh.bin looks stale — re-run dump_mesh.exe on this map\n");
                }
            }

            if (d.hpMax >= 10.f && d.hpMax <= 2000.f) {
                e.health = d.hpCur; e.healthMax = d.hpMax;
            }
            if (d.arMax >= 1.f && d.arMax <= 2000.f) {
                e.armor = d.arCur; e.armorMax = d.arMax;
            }
            if (d.exMax >= 1.f && d.exMax <= 2000.f) {
                e.armor += d.exCur; e.armorMax += d.exMax;
            }

            // aim/trigger向けの暫定スクリーン座標 (esp描画は別経路で毎フレーム計算)
            FVector feetW = e.hasFoot ? e.foot : e.pos - FVector{ 0, 0, 88.f - zOff };
            bool h = WorldToScreen(e.head, view.camLoc, view.camRot, view.fov,
                                   screenW, screenH, e.sx, e.sy);
            bool f = WorldToScreen(feetW,  view.camLoc, view.camRot, view.fov,
                                   screenW, screenH, e.fx, e.fy);
            e.onScreen = h && f;
            ToDraw(e.sx, e.sy); ToDraw(e.fx, e.fy);
            if (e.hasChest) {
                e.hasChest = WorldToScreen(e.chest, view.camLoc, view.camRot,
                                           view.fov, screenW, screenH, e.chx, e.chy);
                if (e.hasChest) ToDraw(e.chx, e.chy);
            }
            if (e.hasPelvis) {
                e.hasPelvis = WorldToScreen(e.pelvis, view.camLoc, view.camRot,
                                            view.fov, screenW, screenH, e.plx, e.ply);
                if (e.hasPelvis) ToDraw(e.plx, e.ply);
            }
            built.push_back(e);
            if (e.pawn) cache_[e.pawn] = { e, 0, GetTickCount64() };
        }

        // ---- 検出値の自動再検証 ----
        {
            static int c2wBadFrames = 0, boneBadFrames = 0;
            if (c2wOff_) {
                int bad = 0, tot = 0;
                for (size_t k = 0; k < idx.size(); k++) {
                    auto& d2 = det[k];
                    auto& q2 = d2.meshC2W.Rotation;
                    float qn2 = q2.x*q2.x + q2.y*q2.y + q2.z*q2.z + q2.w*q2.w;
                    if (qn2 == 0.f) continue;
                    tot++;
                    if (!std::isfinite(qn2) || fabsf(qn2 - 1.f) >= 0.1f) bad++;
                }
                if (tot && bad == tot) {
                    if (++c2wBadFrames > 60) {
                        dbglog("[!] c2wOff=0x%llX invalid — resetting for re-detect\n",
                               (unsigned long long)c2wOff_);
                        c2wOff_ = 0; c2wBadFrames = 0;
                    }
                } else c2wBadFrames = 0;
            }
            if (boneArr_ >= 0 && bonesCollapsed > 0 && bonesUsed == 0) {
                if (++boneBadFrames > 60) {
                    dbglog("[!] boneArr=%d produces collapsed arrays — rescanning\n",
                           boneArr_);
                    boneArr_ = -1; boneBadFrames = 0;
                }
            } else if (bonesUsed > 0) boneBadFrames = 0;
        }

        // ---- cache merge: pinfo未解決エンティティを前値で維持 ----
        for (size_t i = 0; i < cands.size(); i++) {
            auto& c = cands[i];
            if (!c.pawn) continue;
            auto pit = pinfo_.find(c.pawn);
            if (pit != pinfo_.end() && pit->second.root) continue;
            auto it = cache_.find(c.pawn);
            if (it == cache_.end() || it->second.age >= 15) continue;
            Entity e = it->second.e;
            e.t = now;
            FVector feetW = e.hasFoot ? e.foot : e.pos - FVector{ 0, 0, 88.f - zOff };
            bool h = WorldToScreen(e.head, view.camLoc, view.camRot, view.fov,
                                   screenW, screenH, e.sx, e.sy);
            bool f = WorldToScreen(feetW,  view.camLoc, view.camRot, view.fov,
                                   screenW, screenH, e.fx, e.fy);
            e.onScreen = h && f;
            ToDraw(e.sx, e.sy); ToDraw(e.fx, e.fy);
            built.push_back(e);
        }
        for (auto it = cache_.begin(); it != cache_.end();) {
            if (it->second.age >= 15) {
                rtFresh_.erase(it->first);
                it = cache_.erase(it);
            } else ++it;
        }
        // 腐ったpawnの掃除 (pinfo_/physxCache_ が永久蓄積→不安定化を防ぐ)
        {
            static uint64_t sweepT = 0;
            if (now - sweepT > 5000) {
                sweepT = now;
                static std::unordered_map<uint64_t, bool> live;
                live.clear();
                for (auto& c : cands) if (c.pawn) live[c.pawn] = true;
                for (auto it = pinfo_.begin(); it != pinfo_.end();) {
                    if (!live.count(it->first) && it->second.fails >= 3)
                        it = pinfo_.erase(it);
                    else ++it;
                }
                for (auto it = physxCache_.begin(); it != physxCache_.end();) {
                    if (!live.count(it->first)) it = physxCache_.erase(it);
                    else ++it;
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(mtx);
            ents.swap(built);
            lastCandCount = candCount;
            lastShownCount = (int)ents.size();
            aimInfo_.clear();
            for (auto& e2 : ents) {
                auto it = pinfo_.find(e2.pawn);
                if (it == pinfo_.end() || !it->second.root) continue;
                auto& pi = it->second;
                aimInfo_[e2.pawn] = { pi.root, pi.mesh, pi.bonePtr, pi.boneCnt,
                                      pi.c2wOff ? pi.c2wOff :
                                          (s_c2wOff ? s_c2wOff : Off::SK_CompToWorld),
                                      pi.boneArrOff, pi.readIdxOff,
                                      pi.bHead, pi.bNeck, pi.bChest, pi.bPelvis };
            }
        }
    }

    // AimThread用 (g.mtx保護下でアクセス)
    struct AimInfo { uint64_t root = 0, mesh = 0, bonePtr = 0;
                     uint32_t boneCnt = 0; uint64_t c2wOff = 0;
                     uint64_t boneArrOff = 0, readIdxOff = 0;
                     int head = -1, neck = -1, chest = -1, pelvis = -1; };
    std::unordered_map<uint64_t, AimInfo> aimInfo_;
    uint64_t CamPov() const { return cam_ ? cam_ + Off::CM_POV : 0; }
    uint64_t CtrlRotAddr() const { return pc_ && ctrlRotOff_ ? pc_ + ctrlRotOff_ : 0; }
    uint64_t YawScaleAddr() const   { return pc_ && yawScaleOff_   ? pc_ + yawScaleOff_   : 0; }
    uint64_t PitchScaleAddr() const { return pc_ && pitchScaleOff_ ? pc_ + pitchScaleOff_ : 0; }
    uint64_t MouseSensAddr() const { return uinputObj_ && mouseSensOff_ ? uinputObj_ + mouseSensOff_ : 0; }
    float AxisSensX() const { return axisSensX_; }
    float AxisSensY() const { return axisSensY_; }

    void SaveDetected(const char* path) {
        FILE* f = fopen(path, "w");
        if (!f) return;
        fprintf(f, "c2wOff=%llx\nlastRtOff=%llx\nyawOff=%llx\nboneArr=%d\nnameOff=%llx\nctrlRotOff=%llx\nyawScaleOff=%llx\npitchScaleOff=%llx\nplayerInputOff=%llx\nmouseSensOff=%llx\naxisSensX=%g\naxisSensY=%g\n",
                (unsigned long long)c2wOff_, (unsigned long long)lastRtOff_,
                (unsigned long long)yawOff_, boneArr_,
                (unsigned long long)nameOff_,
                (unsigned long long)ctrlRotOff_,
                (unsigned long long)yawScaleOff_,
                (unsigned long long)pitchScaleOff_,
                (unsigned long long)playerInputOff_,
                (unsigned long long)mouseSensOff_,
                axisSensX_, axisSensY_);
        fclose(f);
    }
    void LoadDetected(const char* path) {
        FILE* f = fopen(path, "r");
        if (!f) return;
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            unsigned long long v; int iv;
            if (sscanf(line, "c2wOff=%llx", &v) == 1)      c2wOff_ = v;
            else if (sscanf(line, "lastRtOff=%llx", &v) == 1) lastRtOff_ = v;
            else if (sscanf(line, "yawOff=%llx", &v) == 1)      yawOff_ = v;
            else if (sscanf(line, "boneArr=%d", &iv) == 1)      boneArr_ = iv;
            else if (sscanf(line, "nameOff=%llx", &v) == 1)   { nameOff_ = v; nameTried_ = true; }
            else if (sscanf(line, "ctrlRotOff=%llx", &v) == 1) ctrlRotOff_ = v;
            else if (sscanf(line, "yawScaleOff=%llx", &v) == 1)   { yawScaleOff_ = v; sensTried_ = true; }
            else if (sscanf(line, "pitchScaleOff=%llx", &v) == 1) pitchScaleOff_ = v;
            else if (sscanf(line, "playerInputOff=%llx", &v) == 1) playerInputOff_ = v;
            else if (sscanf(line, "mouseSensOff=%llx", &v) == 1)   mouseSensOff_ = v;
            else if (sscanf(line, "axisSensX=%f", &axisSensX_) == 1) {}
            else if (sscanf(line, "axisSensY=%f", &axisSensY_) == 1) {}
        }
        fclose(f);
        if (lastRtOff_) rtTried_ = true;
    }
    uint64_t DetectSig() const {
        return c2wOff_ ^ (lastRtOff_ << 1) ^ (yawOff_ << 2)
             ^ (nameOff_ << 4) ^ ((uint64_t)(boneArr_ + 8) << 3);
    }
    bool HasC2W() const { return c2wOff_ != 0; }
};
