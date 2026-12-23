#pragma once
// features.h — InputThread (kmboxボタン) / AimThread (角度空間+予測) / TriggerTick
#include "common.h"
#include <thread>
#include <unordered_map>
#include <vector>
#include <cmath>

// ---------- 入力スレッド ----------
inline void InputThread() {
    DWORD next = 0, kmTry = 0;
    while (g_running) {
        DWORD now0 = GetTickCount();
        if (!km.IsOpen() && now0 - kmTry > 3000) {
            kmTry = now0;
            if (km.Open(cfg.kmboxCom)) { km.EchoOff(); dbglog("[+] kmbox reconnected (%s)\n", cfg.kmboxCom); }
        }
        DWORD now = GetTickCount();
        if (now >= next) {
            next = now + cfg.aimPollMs;
            bool held = false;
            int m = cfg.aimBtnMask;
            static int disp = 0;
            for (int b = 0; b < 5; b++) {
                if (!km.IsOpen()) { g_btnState[b] = 0; continue; }
                if (m & (1 << b)) {
                    // 発動ボタンは毎回ポーリング (選択外は1個/cycle間引き→応答速度優先)
                    bool st = km.QueryButton(aimBtns[b]);
                    g_btnState[b] = st;
                    if (st) held = true;
                } else if (b == disp) {
                    g_btnState[b] = km.QueryButton(aimBtns[b]);
                }
            }
            if (++disp >= 5) disp = 0;
            if (!held && (m & 0x20))
                held = (GetAsyncKeyState(cfg.aimKey) & 0x8000) != 0;
            if (!held && !(m & 0x3F) && !km.IsOpen())
                held = (GetAsyncKeyState(cfg.aimKey) & 0x8000) != 0;
            g_aimHeld = held;
            if (cfg.rcsEnabled) {
                bool lh = km.IsOpen() ? km.QueryButton("left")
                        : (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                g_leftHeld = lh;
            } else g_leftHeld = false;
        }
        Sleep(1);
    }
}

// ---------- AimThread: 角度空間エイム + 予測 ----------
//   delta-hawk/AFG方式: カメラ→ターゲット角度差(度)をpx/deg換算で移動
//   → W2S/校正/解像度に非依存。予測 = 部位 + vel × (Lead ms + 距離/弾速)
struct PredState { FVector loc{}; uint64_t t = 0; FVector vel{}; };

inline void AimThread() {
    float accX = 0, accY = 0;
    float aYaw = 0, aPitch = 0, aFov = 90.f;
    float jitPhase = 0.f;
    uint64_t lastEmit = 0;
    uint64_t stick = 0;
    std::unordered_map<uint64_t, PredState> pred;
    uint64_t last = GetTickCount64();
    while (g_running) {
        uint64_t now = GetTickCount64();
        float dt = (float)(now - last); last = now;
        if (dt > 100.f) dt = 100.f;
        bool aimOn = g_attached.load() && cfg.aimEnabled && g_aimHeld.load();
        bool rcsOn = cfg.rcsEnabled && g_leftHeld.load();
        if (!aimOn && !rcsOn) {
            stick = 0; pred.clear(); accX = accY = 0;
            g_aimDValid = false;
            Sleep(4); continue;
        }

        // ---- 0. POV + ControlRotation 先読み ----
        // ControlRotation = マウスデルタが1:1効く実回転。
        // カメラPOVは反動/カメラスムースの合成 → POV基準だとその層と
        // フィードバックが喧嘩して追いaimが振動する → ctrlRot基準にする。
        FVector camL{}; FRotator camR{}; float fov = 90.f; FRotator ctrlR{};
        float yawScale = 0.f, pitchScale = 0.f, mouseSens = 0.f;
        bool povOk = false;
        uint64_t pov = g.CamPov();
        uint64_t cra = g.CtrlRotAddr();
        uint64_t ysa = g.YawScaleAddr(), psa = g.PitchScaleAddr();
        uint64_t msa = g.MouseSensAddr();
        if (pov) {
            auto s = g.dma->ScatterBegin();
            DMA::ScatterAdd(s, pov,       &camL,  sizeof(FVector));
            DMA::ScatterAdd(s, pov + 0xC, &camR,  sizeof(FRotator));
            DMA::ScatterAdd(s, pov + 0x18, &fov,  4);
            if (cra) DMA::ScatterAdd(s, cra, &ctrlR, sizeof(FRotator));
            if (ysa) DMA::ScatterAdd(s, ysa, &yawScale, 4);
            if (psa) DMA::ScatterAdd(s, psa, &pitchScale, 4);
            if (msa) DMA::ScatterAdd(s, msa, &mouseSens, 4);
            DMA::ScatterExec(s);
            DMA::ScatterEnd(s);
            povOk = std::isfinite(camL.x) && std::isfinite(camR.Yaw)
                 && fov > 5.f && fov < 170.f;
            g_yawScale = yawScale; g_pitchScale = pitchScale;
        }
        if (!povOk) {
            std::lock_guard<std::mutex> lk(g.mtx);
            camL = g.view.camLoc; camR = g.view.camRot; fov = g.view.fov;
            povOk = std::isfinite(camL.x) && std::isfinite(camR.Yaw);
        }
        // aim基準回転: ctrlRot優先、POVと30°以上乖離したらPOVフォールバック
        FRotator useR = camR;
        bool usingCtrl = false;
        if (cra && std::isfinite(ctrlR.Yaw) && std::isfinite(ctrlR.Pitch)) {
            float dY = ctrlR.Yaw - camR.Yaw, dP = ctrlR.Pitch - camR.Pitch;
            while (dY > 180.f) dY -= 360.f; while (dY < -180.f) dY += 360.f;
            while (dP > 180.f) dP -= 360.f; while (dP < -180.f) dP += 360.f;
            if (fabsf(dY) < 30.f && fabsf(dP) < 30.f) { useR = ctrlR; usingCtrl = true; }
        }

        // ---- 適応感度推定 (エンドツーエンド実測) ----
        // InputYawScaleはUE4エンジン定数で、ゲーム側のsens乗算
        // (UPlayerInput::MouseSensitivity/独自sens/ADS倍率)を含まない。
        // 送信count→実測ControlRotation変化の比を連続回帰すれば
        // 全乗算を含む実効 counts/deg が求まる。
        //   汚染対策: ①方向一致必須 ②振幅0.02°..8° ③2tick分の送信で回収
        //   (マウス→回転の遅延を吸収) ④原点在通る回帰 Σcnt/Σdeg (対称ノイズに強い)
        //   ⑤減衰0.995 (~1.6s半減) でゲーム内感度変更にも自動追従
        static float pendX = 0, pendY = 0;        // 評価待ち送信count (emitで加算)
        static float estDegX = 0, estCntX = 0, estDegY = 0, estCntY = 0;
        static float signX = 0.f, signY = 0.f;    // 送信極性EMA: >0=通常 <0=反転
        // 40ms移動窓: USB遅延(10-30ms)で送信countと回転がずれるため、
        // 2tick窓では対応が取れず est が永遠に収束しなかった。
        // 同期間の Σcount vs Σdeg を比べれば遅延は窓端で相殺される
        static float winCntX = 0, winCntY = 0;
        static FRotator winR{}; static uint64_t winT = 0; static bool winOk = false;
        winCntX += pendX; winCntY += pendY; pendX = pendY = 0;
        if (usingCtrl && std::isfinite(ctrlR.Yaw)) {
            if (!winOk) { winR = ctrlR; winT = now; winOk = true; }
            else if (now - winT >= 40) {
                float dY = ctrlR.Yaw - winR.Yaw, dP = ctrlR.Pitch - winR.Pitch;
                while (dY > 180.f) dY -= 360.f; while (dY < -180.f) dY += 360.f;
                while (dP > 180.f) dP -= 360.f; while (dP < -180.f) dP += 360.f;
                float sx = winCntX, sy = winCntY;
                // 極性追跡: 一致=+deg, 不一致=-deg の重み付けEMA (0.98/窓)
                if (sx != 0.f && fabsf(dY) > 0.5f && fabsf(dY) < 30.f)
                    signX = signX * 0.98f
                          + (((dY > 0) == (sx > 0)) ? 1.f : -1.f) * fabsf(dY);
                if (sy != 0.f && fabsf(dP) > 0.5f && fabsf(dP) < 30.f)
                    signY = signY * 0.98f
                          + (((dP > 0) == (sy > 0)) ? 1.f : -1.f) * fabsf(dP);
                // cpd回帰: 方向一致サンプルのみ Σcnt/Σdeg (原点在通る推定)
                if (sx != 0.f && fabsf(dY) > 0.5f && fabsf(dY) < 30.f
                    && ((dY > 0) == (sx > 0))) {
                    estDegX = estDegX * 0.99f + fabsf(dY);
                    estCntX = estCntX * 0.99f + fabsf(sx);
                }
                if (sy != 0.f && fabsf(dP) > 0.5f && fabsf(dP) < 30.f
                    && ((dP > 0) == (sy > 0))) {
                    estDegY = estDegY * 0.99f + fabsf(dP);
                    estCntY = estCntY * 0.99f + fabsf(sy);
                }
                winR = ctrlR; winT = now; winCntX = winCntY = 0;
            }
        } else { winOk = false; }
        // 極性: 一致蓄積が正なら+1, 負なら反転-1 (収束前の0は通常扱い)
        float sgnX = signX < 0.f ? -1.f : 1.f;
        float sgnY = signY < 0.f ? -1.f : 1.f;
        // 推定値: 十分なサンプル量(400count)集まった時のみ有効
        float estCpdX = estCntX > 400.f ? estCntX / (estDegX > 0.001f ? estDegX : 0.001f) : 0.f;
        float estCpdY = estCntY > 400.f ? estCntY / (estDegY > 0.001f ? estDegY : 0.001f) : 0.f;
        g_cpdEstX = estCpdX; g_cpdEstY = estCpdY;
        // メモリ積算係数: 1/(yawScale × mouseSens × axisSens) と推定値の照合
        //   一致すれば乗算チェーン完結、ズレれば差分=ゲーム独自sensの存在示唆
        float axS = g.AxisSensX(), ayS = g.AxisSensY();
        static bool s_sensLogged = false;
        if (!s_sensLogged && estCpdX > 0.01f) {
            s_sensLogged = true;
            float asX = axS > 0.0001f ? axS : 1.f;
            float asY = ayS > 0.0001f ? ayS : 1.f;
            float mX = (yawScale > 0.0001f && mouseSens > 0.0001f)
                       ? 1.f / (yawScale * mouseSens * asX) : 0.f;
            float mY = (pitchScale > 0.0001f && mouseSens > 0.0001f)
                       ? 1.f / (pitchScale * mouseSens * asY) : 0.f;
            dbglog("[sens] mem-cpd=%.2f/%.2f  est=%.2f/%.2f  ratio=%.3f/%.3f "
                   "(ys=%.4f ms=%.4f ax=%.4f ay=%.4f)\n",
                   mX, mY, estCpdX, estCpdY,
                   mX > 0.f ? mX / estCpdX : 0.f, mY > 0.f ? mY / estCpdY : 0.f,
                   yawScale, mouseSens, axS, ayS);
        }
        float memCpdX = (yawScale > 0.0001f && mouseSens > 0.0001f)
                        ? 1.f / (yawScale * mouseSens * (axS > 0.0001f ? axS : 1.f)) : 0.f;
        float memCpdY = (pitchScale > 0.0001f && mouseSens > 0.0001f)
                        ? 1.f / (pitchScale * mouseSens * (ayS > 0.0001f ? ayS : 1.f)) : 0.f;
        // 確定したらcfgの校正値へ書き戻し → 再起動後も有効
        if (estCpdX > 0.01f && fabsf(estCpdX - cfg.countsPerDegX) > cfg.countsPerDegX * 0.05f)
            cfg.countsPerDegX = estCpdX;
        if (estCpdY > 0.01f && fabsf(estCpdY - cfg.countsPerDegY) > cfg.countsPerDegY * 0.05f)
            cfg.countsPerDegY = estCpdY;

        // ---- 感度校正 (km.moveのcount→回転degを実測) ----
        // km.moveのcountは画面pxではない。ゲーム感度でcount→degが決まるので
        // 実測しないと送量が常に誤り → オーバーシュート → 振動 (ガクガクの主因)
        //
        // ±80count往復 × 4ラウンド → 中央値採用:
        //   反転で加速/ドリフトを相殺、0.5°未満(クランプ/無効)・45°超(暴走)は棄却
        static int calAxis = -1, calStep = 0, calRound = 0, calN = 0;
        static float calAcc[8];
        static uint64_t calT = 0;
        static FRotator calR{};
        auto medianOf = [](float* a, int n) {
            if (n <= 0) return 0.f;
            for (int i = 0; i < n; i++)
                for (int j = i + 1; j < n; j++)
                    if (a[j] < a[i]) { float t = a[i]; a[i] = a[j]; a[j] = t; }
            return (n & 1) ? a[n / 2] : (a[n / 2 - 1] + a[n / 2]) * 0.5f;
        };
        if (cfg.calibReq) {
            cfg.calibReq = false;
            if (cra) { calAxis = 0; calStep = 0; calRound = 0; calN = 0;
                       dbglog("[cal] start (hands off the mouse)\n"); }
            else dbglog("[cal] ControlRotation undetected\n");
        }
        bool calActive = (calAxis >= 0);
        if (calActive && cra && std::isfinite(ctrlR.Yaw)) {
            int mv = calAxis ? 80 : 0, mh = calAxis ? 0 : 80;   // yaw=axis0,pitch=axis1
            if (calStep == 0) {
                calR = ctrlR;
                km.Move(mh, mv);
                pendX += (float)mh; pendY += (float)mv;   // 推定器にも流す
                calT = now; calStep = 1;
            } else if (calStep == 1 && now - calT > 150) {
                float d = calAxis ? ctrlR.Pitch - calR.Pitch
                                  : ctrlR.Yaw   - calR.Yaw;
                while (d > 180.f) d -= 360.f; while (d < -180.f) d += 360.f;
                if (fabsf(d) > 0.5f && fabsf(d) < 45.f) {
                    calAcc[calN % 8] = 80.f / fabsf(d); calN++;
                    dbglog("[cal] %s r%d: 80cnt -> %.2fdeg (%.2f cpd)\n",
                           calAxis ? "pitch" : "yaw", calRound, d, 80.f / fabsf(d));
                } else {
                    dbglog("[cal] %s r%d rejected d=%.2f (clamp/no-effect)\n",
                           calAxis ? "pitch" : "yaw", calRound, d);
                }
                km.Move(-mh, -mv);
                pendX -= (float)mh; pendY -= (float)mv;   // 復帰移動も推定器へ
                calT = now; calStep = 2;
            } else if (calStep == 2 && now - calT > 150) {
                calStep = 0;
                if (++calRound >= 4) {
                    float med = medianOf(calAcc, calN < 8 ? calN : 8);
                    if (calAxis == 0) {
                        if (med > 0.f) cfg.countsPerDegX = med;
                        dbglog("[cal] yaw done: cpdX=%.2f (n=%d)\n", med, calN);
                        calAxis = 1; calStep = 0; calRound = 0; calN = 0;
                    } else {
                        if (med > 0.f) cfg.countsPerDegY = med;
                        dbglog("[cal] pitch done: cpdY=%.2f (n=%d)\n", med, calN);
                        dbglog("[cal] done cpdX=%.2f cpdY=%.2f\n",
                               cfg.countsPerDegX, cfg.countsPerDegY);
                        calAxis = -1;
                    }
                }
            }
        }

        // ---- 1. ターゲット選択 — 生角度 (30Hz陈旧sxではなく) ----
        uint64_t tpawn = 0;
        FVector fbAim{}, fbPos{}, fbVel{};
        FVector fbCamL{}; FRotator fbCamR{}; float fbFov = 90.f;
        bool fbOk = false;
        {
            std::lock_guard<std::mutex> lk(g.mtx);
            auto pickBone = [](const Entity& t, int bi) {
                switch (bi) {
                    case 0: return t.head;
                    case 1: return t.hasChest ? t.head + (t.chest - t.head) * 0.3f
                                              : t.head;
                    case 2: return t.hasChest ? t.chest : t.head;
                    default: return t.hasPelvis ? t.pelvis : t.pos;
                }
            };
            auto angErr = [&](const FVector& w, float& eY, float& eP) {
                FVector dv{ w.x - camL.x, w.y - camL.y, w.z - camL.z };
                float hyp = sqrtf(dv.x*dv.x + dv.y*dv.y);
                if (hyp*hyp + dv.z*dv.z < 100.f) return false;
                eY = atan2f(dv.y, dv.x) * 57.2957795f - useR.Yaw;
                eP = atan2f(dv.z, hyp)  * 57.2957795f - useR.Pitch;
                while (eY > 180.f) eY -= 360.f; while (eY < -180.f) eY += 360.f;
                return true;
            };
            const Entity* t = nullptr;
            if (cfg.aimSticky && stick) {
                for (auto& e : g.ents)
                    if (e.pawn == stick && e.alive() && !e.isMe
                        && (cfg.aimAllTeams || g.view.myTeam == -1 || e.team != g.view.myTeam)) { t = &e; break; }
            }
            if (!t) {
                // FOVゲート: px→deg換算 (aimFovPxをそのまま度へ)
                float ppdX = (float)g.outW / (fov > 30.f ? fov : 30.f);
                float fovDeg = cfg.aimFovPx / (ppdX > 1.f ? ppdX : 1.f);
                float bestE = fovDeg;
                for (auto& e : g.ents) {
                    if (!e.alive() || e.isMe) continue;
                    if (!std::isfinite(e.head.x)) continue;
                    if (!cfg.aimAllTeams
                        && g.view.myTeam != -1 && e.team == g.view.myTeam) continue;
                    if (cfg.aimVisOnly && !e.visible) continue;
                    float eY, eP;
                    if (!angErr(pickBone(e, cfg.aimBoneIdx), eY, eP)) continue;
                    float de = sqrtf(eY*eY + eP*eP);
                    if (de < bestE) { bestE = de; t = &e; }
                }
            }
            if (t) {
                tpawn = t->pawn;
                fbPos = t->pos; fbVel = t->vel;
                fbAim = pickBone(*t, cfg.aimBoneIdx);
                fbCamL = camL; fbCamR = useR; fbFov = fov;
                fbOk = std::isfinite(fbAim.x);
                // 診断: 狙い点 vs 部位座標 — 「頭にしか」問題の切り分け
                static uint64_t s_aiDbg = 0;
                if (now - s_aiDbg > 3000) {
                    s_aiDbg = now;
                    dbglog("[aim] bi=%d t=%llx aim=(%.0f,%.0f,%.0f) head=(%.0f,%.0f,%.0f) "
                           "chest=(%.0f,%.0f,%.0f) hc=%d pelv=(%.0f,%.0f,%.0f) hp=%d "
                           "pos=(%.0f,%.0f,%.0f)\n",
                           cfg.aimBoneIdx, t->pawn, fbAim.x, fbAim.y, fbAim.z,
                           t->head.x, t->head.y, t->head.z,
                           t->chest.x, t->chest.y, t->chest.z, (int)t->hasChest,
                           t->pelvis.x, t->pelvis.y, t->pelvis.z, (int)t->hasPelvis,
                           t->pos.x, t->pos.y, t->pos.z);
                }
            }
        }
        if (!tpawn) {
            stick = 0; pred.clear(); g_aimDValid = false;
            if (!rcsOn) { accX = accY = 0; Sleep(4); continue; }
        } else stick = tpawn;

        // ---- 2. 高速DMA: 対象root座標のみ ----
        // 狙い点 = 30Hzスナップショットの骨点 + fresh root移動差分
        //   → 骨配列を300Hzで読むと書き込み途中(ティアリング)で狙い点が揺れる。
        //   骨オフセットは綺麗なスナップショットから、移動だけ新鮮に追従する。
        Game::AimInfo ai{};
        {
            std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.aimInfo_.find(tpawn);
            if (it != g.aimInfo_.end()) ai = it->second;
        }
        bool hasT = false;
        if (tpawn && ai.root && povOk) {
            FVector eloc{};
            auto s = g.dma->ScatterBegin();
            DMA::ScatterAdd(s, ai.root + Off::SC_RelativeLocation, &eloc, sizeof(FVector));
            DMA::ScatterExec(s);
            DMA::ScatterEnd(s);

            if (std::isfinite(eloc.x) && fbOk) {
                // ベース骨点 + root移動差分 → 新鮮な狙い点
                FVector aw = fbAim + (eloc - fbPos);
                // 狙い点の時間平滑: 骨スナップショットは30Hz更新なので
                // アニメーション揺れがそのまま段差として現れガクつく。
                // 0.45ブレンドで段差を吸収 (~16msで90%追従、遅延は実質無し)
                // ターゲット変更時はリセットして旧位置への引きずりを防ぐ
                {
                    static uint64_t smTgt = 0;
                    static FVector awSm{};
                    if (tpawn != smTgt) { smTgt = tpawn; awSm = aw; }
                    awSm.x += (aw.x - awSm.x) * 0.45f;
                    awSm.y += (aw.y - awSm.y) * 0.45f;
                    awSm.z += (aw.z - awSm.z) * 0.45f;
                    aw = awSm;
                }

                // ---- 3. 予測 ----
                float leadT = cfg.aimPredMs / 1000.f;
                if (leadT > 0.f) {
                    auto& ps = pred[tpawn];
                    if (ps.t) {
                        float sdt = (now - ps.t) / 1000.f;
                        if (sdt >= 0.03f && sdt < 0.5f) {
                            FVector v{ (eloc.x - ps.loc.x) / sdt,
                                       (eloc.y - ps.loc.y) / sdt,
                                       (eloc.z - ps.loc.z) / sdt };
                            float v2 = v.x*v.x + v.y*v.y + v.z*v.z;
                            if (v2 < 1.44e6f) {           // >1200cm/s=テレポート除外
                                ps.vel.x += (v.x - ps.vel.x) * 0.20f;
                                ps.vel.y += (v.y - ps.vel.y) * 0.20f;
                                ps.vel.z += (v.z - ps.vel.z) * 0.20f;
                            } else ps.vel = { 0, 0, 0 };
                            ps.loc = eloc; ps.t = now;
                        } else if (sdt >= 0.5f) { ps.loc = eloc; ps.t = now; ps.vel = { 0,0,0 }; }
                    } else { ps.loc = eloc; ps.t = now; }
                    if (cfg.aimBulletSpd > 1.f) {
                        float dx = aw.x - camL.x, dy = aw.y - camL.y, dz = aw.z - camL.z;
                        leadT += sqrtf(dx*dx + dy*dy + dz*dz) / (cfg.aimBulletSpd * 100.f);
                    }
                    aw.x += ps.vel.x * leadT;
                    aw.y += ps.vel.y * leadT;
                    aw.z += ps.vel.z * leadT;
                }

                // ---- 4. 角度誤差 ----
                {
                    FVector dv{ aw.x - camL.x, aw.y - camL.y, aw.z - camL.z };
                    float hyp = sqrtf(dv.x*dv.x + dv.y*dv.y);
                    float dlen = sqrtf(hyp*hyp + dv.z*dv.z);
                    if (dlen > 10.f) {
                        aYaw   = atan2f(dv.y, dv.x) * 57.2957795f - useR.Yaw;
                        aPitch = atan2f(dv.z, hyp)  * 57.2957795f - useR.Pitch;
                        while (aYaw > 180.f) aYaw -= 360.f;
                        while (aYaw < -180.f) aYaw += 360.f;
                        while (aPitch > 180.f) aPitch -= 360.f;
                        while (aPitch < -180.f) aPitch += 360.f;
                        hasT = true;
                        float gx, gy;
                        if (WorldToScreen(aw, camL, camR, fov,
                                          g.screenW, g.screenH, gx, gy)) {
                            g.ToDraw(gx, gy); g_aimDX = gx; g_aimDY = gy;
                        }
                        aFov = fov;
                    }
                }
            }
        }
        if (!hasT && fbOk) {
            // フォールバック経路は30Hz座標+velリード
            FVector fa = fbAim + fbVel * (cfg.aimPredMs / 1000.f);
            FVector dv{ fa.x - fbCamL.x, fa.y - fbCamL.y, fa.z - fbCamL.z };
            float hyp = sqrtf(dv.x*dv.x + dv.y*dv.y);
            float dlen = sqrtf(hyp*hyp + dv.z*dv.z);
            if (dlen > 10.f) {
                aYaw   = atan2f(dv.y, dv.x) * 57.2957795f - fbCamR.Yaw;
                aPitch = atan2f(dv.z, hyp)  * 57.2957795f - fbCamR.Pitch;
                while (aYaw > 180.f) aYaw -= 360.f;
                while (aYaw < -180.f) aYaw += 360.f;
                while (aPitch > 180.f) aPitch -= 360.f;
                while (aPitch < -180.f) aPitch += 360.f;
                aFov = fbFov;
                hasT = true;
            }
        }

        float aimMx = 0, aimMy = 0;
        if (hasT) {
            g_aimDValid = true;
            if (fabsf(aYaw) > 0.05f || fabsf(aPitch) > 0.05f) {
                float aspect = (float)g.outW / (float)(g.outH > 0 ? g.outH : 1);
                float vfov = 2.f * atanf(tanf(aFov * 0.5f * PI / 180.f) / aspect)
                             * 180.f / PI;
                float ppdX = (float)g.outW / (aFov > 30.f ? aFov : 30.f);
                float ppdY = (float)g.outH / (vfov > 20.f ? vfov : 20.f);
                // count/deg 決定の優先順位:
                //   1. 適応推定 (送信count→実測degの連続回帰 = 全乗算含む実効値)
                //   2. メモリ積算 1/(scale×mouseSens×axisSens)
                //   3. InputYawScale実測 (deg=count×scale → cpd=1/scale)
                //   4. Calibrate実測値 / 5. px/deg近似
                float cpdX = (estCpdX > 0.01f) ? estCpdX
                           : (memCpdX > 0.01f && memCpdX < 500.f) ? memCpdX
                           : (yawScale > 0.0001f && yawScale < 100.f)
                             ? 1.f / yawScale
                             : (cfg.countsPerDegX > 0.01f ? cfg.countsPerDegX : ppdX);
                float cpdY = (estCpdY > 0.01f) ? estCpdY
                           : (memCpdY > 0.01f && memCpdY < 500.f) ? memCpdY
                           : (pitchScale > 0.0001f && pitchScale < 100.f)
                             ? 1.f / pitchScale
                             : (cfg.countsPerDegY > 0.01f ? cfg.countsPerDegY : ppdY);
                // aimOffY: cpdが異常小さいと除算で巨大オフセット→上にぶっとぶ
                // 45°以内にクランプして暴走を防止
                float offYdeg = cfg.aimOffY / cpdY;
                if (offYdeg > 45.f) offYdeg = 45.f;
                if (offYdeg < -45.f) offYdeg = -45.f;
                aPitch -= offYdeg;
                // classic smooth: step = err / smooth (smooth=1で即吸着)
                // 極性は実測で自動追跡 (km正Y=up/downやゲームY反転を吸収)
                float errX = aYaw * cpdX * sgnX, errY = aPitch * cpdY * sgnY;
                float sm = cfg.aimSmooth; if (sm < 1.f) sm = 1.f;
                aimMx = errX / sm; aimMy = errY / sm;
                // 暴走ガード: cpd誤収束/ティアリングでerrが爆発しても
                // 1エミットあたりの送信countを±200に制限
                if (aimMx > 200.f) aimMx = 200.f; if (aimMx < -200.f) aimMx = -200.f;
                if (aimMy > 200.f) aimMy = 200.f; if (aimMy < -200.f) aimMy = -200.f;
                if (cfg.aimHumanize) {
                    jitPhase += 0.15f;
                    float wob = 1.f + sinf(jitPhase) * cfg.aimJitter * 0.2f;
                    aimMx *= wob; aimMy *= wob;
                }
            }
        } else {
            g_aimDValid = false;
        }
        static float rcsAcc = 0;
        rcsAcc += (cfg.rcsEnabled && g_leftHeld.load())
                  ? cfg.rcsPx * (dt / 33.3f) : 0.f;
        // KmBox B Pro: <8msの連続moveは取りこぼす → 8ms間隔で発行
        if (now - lastEmit >= 8) {
            lastEmit = now;
            if (cfg.aimWrite && usingCtrl && hasT && aimOn) {
                // メモリ書き込みaim: ControlRotationへ直接回転を書き込む。
                // KMBox経路(マウス感度・8ms量子化・USBポーリング)を完全に迂回するため
                // ティアリング/遅延由来のガクつきは構造的に発生しない。
                // スムーズさは角度空間で err/smooth だけ回転して自前補間する。
                float sm = cfg.aimSmooth; if (sm < 1.f) sm = 1.f;
                FRotator nr = useR;             // useR == 現行ControlRotation
                nr.Yaw   += aYaw   / sm;
                nr.Pitch += aPitch / sm;
                if (nr.Pitch > 89.f)  nr.Pitch = 89.f;
                if (nr.Pitch < -89.f) nr.Pitch = -89.f;
                while (nr.Yaw > 180.f)  nr.Yaw -= 360.f;
                while (nr.Yaw < -180.f) nr.Yaw += 360.f;
                g.dma->Write(cra, &nr, sizeof(FRotator));
                // RCSはwrite modeでもKMBox経由が必要な場合はそのまま発行
                int iy2 = (int)(accY + rcsAcc);
                if (iy2) { km.Move(0, iy2); accY = 0; }
                rcsAcc = 0;
            } else {
                // 校正実行中はaimbotの移動を出さない (測定値を汚染しない)
                float mX = calActive ? 0.f : aimMx;
                float mY = calActive ? 0.f : aimMy;
                accX += mX; accY += mY + rcsAcc;
                rcsAcc = 0;
                int ix = (int)accX, iy = (int)accY;
                if (ix || iy) {
                    // 送信countを推定器の評価待ちへ (write modeでは送信しない)
                    pendX += (float)ix; pendY += (float)iy;
                    if (cfg.ferrumProxy && ferrum.IsOpen()) {
                        // Ferrum Mouse Proxy: アトミック積算のみ (pumpスレッドが分散注入)
                        ferrum.Accumulate(ix, iy);
                    } else {
                        km.Move(ix, iy);
                    }
                    accX -= (float)ix; accY -= (float)iy;
                }
            }
        }
        if (!hasT && !(cfg.rcsEnabled && g_leftHeld.load())) {
            accX = accY = 0; rcsAcc = 0; Sleep(4); continue;
        }
        Sleep(2);
    }
}

// ---------- トリガーボット (readerスレッドから呼ぶ, 非ブロッキング) ----------
inline void TriggerTick(bool aimHeld) {
    static bool firing = false;
    static uint64_t onSince = 0, plan = 0;
    // Ferrum proxy稼働中はkm.left()が無効 → フレームのbuttonsビットで注入
    auto lDown = [] {
        if (cfg.ferrumProxy && ferrum.IsOpen()) ferrum.ClickDown();
        else km.LeftDown();
    };
    auto lUp = [] {
        if (cfg.ferrumProxy && ferrum.IsOpen()) ferrum.ClickUp();
        else km.LeftUp();
    };
    if (!cfg.trigEnabled || (cfg.trigOnlyAiming && !aimHeld)) {
        if (firing) { lUp(); firing = false; }
        onSince = 0; plan = 0;
        return;
    }
    float tcx = g.outW * 0.5f, tcy = g.outH * 0.5f;
    bool onTarget = false;
    {
        std::lock_guard<std::mutex> lk(g.mtx);
        for (auto& e : g.ents) {
            if (!e.onScreen || !e.alive() || e.isMe) continue;
            if (g.view.myTeam != -1 && e.team == g.view.myTeam) continue;
            if (cfg.trigVisOnly && !e.visible) continue;
            float dHead = hypotf(e.sx - tcx, e.sy - tcy);
            float dMid  = hypotf((e.sx + e.fx) * 0.5f - tcx,
                                 (e.sy + e.fy) * 0.5f - tcy);
            if (dHead < cfg.trigRadiusPx || dMid < cfg.trigRadiusPx * 2.f) {
                onTarget = true; break;
            }
        }
    }
    uint64_t now = GetTickCount64();
    if (onTarget) {
        if (!onSince) {          // ロックオン開始 → 遅延は1回だけ決定
            onSince = now;
            plan = cfg.trigDelayMs
                 + (cfg.trigJitterMs > 0 ? rand() % (cfg.trigJitterMs + 1) : 0);
        }
        if (!firing && now - onSince >= plan) {
            lDown(); firing = true;
        }
    } else {
        onSince = 0; plan = 0;
        if (firing) { lUp(); firing = false; }
    }
}
