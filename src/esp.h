#pragma once
// esp.h — ESP描画層 (商用級)
//   読み取り(~30Hz)のワールド座標スナップショットを描画レートで補間 →
//   「生」のカメラで毎フレームW2S → カメラ振り・対象移動ともに滑らかでラグなし。
//   骨格はSkelData.parent[]の階層で正確に接続 (従来の最近傍近似は廃止)。
#include "common.h"
#include "imgui.h"
#include <vector>
#include <unordered_map>
#include <cmath>
#include <algorithm>

// ---------- 描画ヘルパー ----------
inline ImU32 toU32(const float c[4]) {
    return IM_COL32((int)(c[0]*255), (int)(c[1]*255), (int)(c[2]*255), (int)(c[3]*255));
}
// 輪郭付きテキスト
inline void DrawText(ImDrawList* dl, float x, float y, ImU32 col, const char* txt) {
    const ImU32 sh = IM_COL32(0, 0, 0, 200);
    dl->AddText({ x - 1, y }, sh, txt);
    dl->AddText({ x + 1, y }, sh, txt);
    dl->AddText({ x, y - 1 }, sh, txt);
    dl->AddText({ x, y + 1 }, sh, txt);
    dl->AddText({ x, y }, col, txt);
}
inline ImU32 FadeAlpha(ImU32 c, int a) {
    if (a > 255) a = 255; if (a < 0) a = 0;
    return (c & 0x00FFFFFFu) | ((ImU32)(((c >> 24) & 0xFF) * a / 255) << 24);
}
inline ImU32 HpColor(float f) {
    if (f < 0) f = 0; if (f > 1) f = 1;
    int r = (int)(255 * (1.f - f) + 60);
    int g = (int)(255 * f + 60);
    if (r > 255) r = 255; if (g > 255) g = 255;
    return IM_COL32(r, g, 70, 230);
}

class Esp {
    // ---- スナップショット補間バッファ (pawn→prev/cur) ----
    struct Lerp { Entity prev, cur; };
    std::unordered_map<uint64_t, Lerp> m_;

public:
    void Reset() { m_.clear(); }

    // cam: 描画スレッドが直読みした最新POV (reader周期に依らない)
    void Frame(ImDrawList* dl, const ViewState& cam,
               float ox, float oy, int monW, int monH, DWORD bootT)
    {
        std::vector<Entity> snap;
        {
            std::lock_guard<std::mutex> lk(g.mtx);
            snap = g.ents;
        }
        uint64_t now = GetTickCount64();
        const float maxA = cfg.espInterp > 0.5f ? cfg.espInterp : 1.2f;

        auto w2s = [&](const FVector& w, float& x, float& y) -> bool {
            bool ok = WorldToScreen(w, cam.camLoc, cam.camRot, cam.fov,
                                    g.screenW, g.screenH, x, y);
            if (ok) { g.ToDraw(x, y); x += ox; y += oy; }
            return ok;
        };
        float scx = ox + monW * 0.5f, scy = oy + monH * 0.5f;

        ImU32 uVis = toU32(cfg.colVis), uHid = toU32(cfg.colHid);
        ImU32 uTeam = toU32(cfg.colTeam), uPaper = toU32(cfg.colPaper);
        ImU32 uSkel = toU32(cfg.colSkel), uFov = toU32(cfg.colFov);
        float th = cfg.espThick;

        // オフスクリーン矢印 / レーダー用に補間済みposを保持
        struct Ren { const Entity* e; FVector pos; float dist; ImU32 col; bool team; };
        std::vector<Ren> rens;
        rens.reserve(snap.size());

        if (cfg.espEnabled) {
            for (auto& e : snap) {
                if (e.isMe) continue;
                bool team = (cam.myTeam != -1 && e.team == cam.myTeam);
                bool alive = e.alive();
                if (team && !cfg.drawTeammates) continue;
                if (!alive && !cfg.drawDead) continue;

                // ---- 補間 ----
                auto& L = m_[e.pawn];
                if (L.cur.pawn != e.pawn || L.cur.t == 0) L.prev = e;
                else if (e.t != L.cur.t) { L.prev = L.cur; }
                L.cur = e;
                float span = (float)(L.cur.t - L.prev.t);
                float a = span > 0.f ? (float)(now - L.cur.t) / span : 1.f;
                if (a < 0.f) a = 0.f;
                if (a > maxA) a = maxA;
                auto lw = [&](const FVector& A, const FVector& B) {
                    return A + (B - A) * a;
                };
                FVector pos  = lw(L.prev.pos, L.cur.pos);
                FVector head = lw(L.prev.head, L.cur.head);
                FVector feet = L.cur.hasFoot ? lw(L.prev.foot, L.cur.foot)
                                             : pos - FVector{ 0, 0, 88.f };
                float dist = pos.Dist(cam.myPos) / 100.f;
                ImU32 col = e.paper ? uPaper : team ? uTeam
                          : e.visible ? uVis : uHid;
                rens.push_back({ &e, pos, dist, col, team });

                // ---- 描画 ----
                if (!alive) {
                    // 死体: グレー薄箱 + [X]
                    float hx, hy, fx2, fy2;
                    if (w2s(head, hx, hy) && w2s(feet, fx2, fy2)) {
                        float hh = fy2 - hy, ww = hh * 0.45f;
                        ImU32 dc = IM_COL32(160,160,160,120);
                        dl->AddRect({ hx - ww/2, hy }, { hx + ww/2, fy2 }, dc, 0, 0, 1.2f);
                        DrawText(dl, hx - 6, hy - 14, IM_COL32(200,200,200,160), "X");
                    }
                    continue;
                }

                float hx, hy, fx2, fy2;
                bool ho = w2s(head, hx, hy);
                bool fo = w2s(feet, fx2, fy2);
                if (ho && fo) {
                    float hh = fy2 - hy;
                    float ww = hh * 0.45f;
                    if (hh > 2.f) {
                        // 距離フェード
                        ImU32 c2 = col;
                        if (cfg.espFade) {
                            int fa = dist < 12.f ? 255
                                   : dist > 90.f ? 80
                                   : (int)(255.f - (dist - 12.f) * 175.f / 78.f);
                            c2 = FadeAlpha(col, fa);
                        }
                        const ImU32 shc = FadeAlpha(IM_COL32(0,0,0,200),
                                                    (int)((c2 >> 24) & 0xFF));
                        // スナップライン
                        if (cfg.espSnap)
                            dl->AddLine({ scx, oy + (float)monH },
                                        { fx2, fy2 }, FadeAlpha(c2, 170), 1.4f);
                        // 箱内フィル
                        if (cfg.espFill && cfg.espBox)
                            dl->AddRectFilled({ hx - ww/2, hy }, { hx + ww/2, fy2 },
                                              FadeAlpha(c2, 24));
                        // スケルトン (骨格階層) — 箱の下に重ねないよう先に描く
                        if (cfg.espSkel && e.skel && !e.bonesW.empty()) {
                            size_t nb = e.bonesW.size();
                            std::vector<ImVec2> pts(nb, { -1e9f, -1e9f });
                            for (size_t i = 0; i < nb; i++) {
                                FVector bw = (i < L.prev.bonesW.size() &&
                                              L.prev.bonesW.size() == e.bonesW.size())
                                    ? lw(L.prev.bonesW[i], e.bonesW[i]) : e.bonesW[i];
                                float bx, by;
                                if (w2s(bw, bx, by)) pts[i] = { bx, by };
                            }
                            ImU32 sc = FadeAlpha(uSkel, (int)((c2 >> 24) & 0xFF));
                            auto& par = e.skel->parent;
                            for (size_t i = 0; i < nb && i < par.size(); i++) {
                                int p = par[i];
                                if (p < 0 || p >= (int)nb) continue;
                                if (pts[i].x < -1e8f || pts[p].x < -1e8f) continue;
                                dl->AddLine(pts[i], pts[p], sc, 1.4f);
                            }
                            if (cfg.espBones)
                                for (size_t i = 0; i < nb; i++)
                                    if (pts[i].x > -1e8f)
                                        dl->AddCircleFilled(pts[i], 1.6f, sc);
                        }
                        // 箱
                        if (cfg.espBox) {
                            if (cfg.espCorner) {
                                float l = ww * 0.35f;
                                float x0 = hx - ww/2, x1 = hx + ww/2;
                                float y0 = hy, y1 = fy2;
                                for (int pass = 0; pass < 2; pass++) {
                                    ImU32 c3 = pass ? c2 : shc;
                                    float  t3 = pass ? th : th + 1.6f;
                                    dl->AddLine({x0,y0},{x0+l,y0},c3,t3); dl->AddLine({x0,y0},{x0,y0+l},c3,t3);
                                    dl->AddLine({x1,y0},{x1-l,y0},c3,t3); dl->AddLine({x1,y0},{x1,y0+l},c3,t3);
                                    dl->AddLine({x0,y1},{x0+l,y1},c3,t3); dl->AddLine({x0,y1},{x0,y1-l},c3,t3);
                                    dl->AddLine({x1,y1},{x1-l,y1},c3,t3); dl->AddLine({x1,y1},{x1,y1-l},c3,t3);
                                }
                            } else {
                                dl->AddRect({ hx - ww/2, hy }, { hx + ww/2, fy2 },
                                            shc, 0, 0, th + 1.6f);
                                dl->AddRect({ hx - ww/2, hy }, { hx + ww/2, fy2 },
                                            c2, 0, 0, th);
                            }
                        }
                        // 頭サークル (実頭ボーン位置)
                        if (cfg.espHeadCircle) {
                            float r = ww * 0.22f;
                            dl->AddCircle({ hx, hy + r * 0.4f }, r,
                                          IM_COL32(0,0,0,160), 0, th + 1.2f);
                            dl->AddCircle({ hx, hy + r * 0.4f }, r, c2, 0, th);
                        }
                        // HPバー (左側) + アーマー (さらに左)
                        if (cfg.espHp) {
                            float hpF = e.healthMax > 0 ? e.health / e.healthMax : 0.f;
                            if (hpF > 1.f) hpF = 1.f; if (hpF < 0.f) hpF = 0.f;
                            float bx0 = hx - ww/2 - 8, bx1 = hx - ww/2 - 3;
                            dl->AddRectFilled({ bx0 - 1, fy2 - hh - 1 },
                                              { bx1 + 1, fy2 + 1 }, IM_COL32(0,0,0,190));
                            if (hpF > 0.01f)
                                dl->AddRectFilled({ bx0, fy2 - hh * hpF },
                                                  { bx1, fy2 }, HpColor(hpF));
                            if (e.armorMax > 0) {
                                float af = e.armor / e.armorMax;
                                if (af > 1.f) af = 1.f; if (af < 0.f) af = 0.f;
                                float ax0 = bx0 - 6, ax1 = bx0 - 1;   // HPと同じ太さ
                                dl->AddRectFilled({ ax0 - 1, fy2 - hh - 1 },
                                                  { ax1 + 1, fy2 + 1 },
                                                  IM_COL32(0,0,0,190));
                                if (af > 0.01f)
                                    dl->AddRectFilled({ ax0, fy2 - hh * af },
                                                      { ax1, fy2 },
                                                      IM_COL32(90,170,255,230));
                            }
                            char hb[24];
                            snprintf(hb, sizeof(hb), "%.0f", e.health);
                            DrawText(dl, bx0 - 24, fy2 - hh * hpF - 8,
                                     IM_COL32(255,255,255,230), hb);
                        }
                        // 距離 (箱下中央)
                        if (cfg.espDist) {
                            char buf[32];
                            snprintf(buf, sizeof(buf), "%.0fm", dist);
                            float tw = ImGui::CalcTextSize(buf).x;
                            DrawText(dl, hx - tw * 0.5f, fy2 + 2,
                                     IM_COL32(255,255,255,235), buf);
                        }
                        // 名前 (箱上)
                        float topTxt = hy - 18;
                        if (cfg.espName && !e.name.empty()) {
                            float tw = ImGui::CalcTextSize(e.name.c_str()).x;
                            DrawText(dl, hx - tw * 0.5f, topTxt,
                                     IM_COL32(255,255,190,255), e.name.c_str());
                            topTxt -= 16;
                        }
                        // 警戒中 "!"
                        if (cfg.espThreat && e.hasYaw) {
                            float ea = atan2f(cam.myPos.y - pos.y,
                                              cam.myPos.x - pos.x)
                                     - e.yaw * 0.0174533f;
                            while (ea >  PI) ea -= PI * 2.f;
                            while (ea < -PI) ea += PI * 2.f;
                            if (fabsf(ea) < 0.61f)
                                DrawText(dl, hx + ww/2 + 4, hy + 2,
                                         IM_COL32(255,80,80,255), "!");
                        }
                        // デバッグタグ
                        if (cfg.debugHud) {
                            char db[160];
                            snprintf(db, sizeof(db), "t=%d%s hp=%.0f/%.0f ls=%d rt=%.0f%s%s%s",
                                     e.team, team ? " TM" : "",
                                     e.health, e.healthMax, e.lifeState,
                                     e.lastRT,
                                     e.rtFrozen ? " FRZ" : "",
                                     e.visible ? " VIS" : " hid",
                                     e.skel ? "" : " noskel");
                            DrawText(dl, hx + ww/2 + 6, hy + 14,
                                     team ? IM_COL32(80,255,120,220)
                                          : IM_COL32(255,255,0,220), db);
                        }
                    }
                }
            }
        }

        // ---- 画面外矢印 ----
        if (cfg.espEnabled && cfg.espOffscreen) {
            float R2 = (float)(monH < monW ? monH : monW) * 0.42f;
            float yawR = cam.camRot.Yaw * 0.0174533f;
            for (auto& r : rens) {
                auto& e = *r.e;
                float dx = r.pos.x - cam.myPos.x, dy = r.pos.y - cam.myPos.y;
                float sx_, sy_;
                if (w2s(r.pos, sx_, sy_) &&
                    sx_ > 0 && sx_ < ox + monW && sy_ > 0 && sy_ < oy + monH)
                    continue;                                   // 画面内なら矢印不要
                if (dx * dx + dy * dy < 100.f) continue;
                float rel = atan2f(dy, dx) - yawR;
                while (rel >  PI) rel -= PI * 2.f;
                while (rel < -PI) rel += PI * 2.f;
                float ix = scx + sinf(rel) * R2;
                float iy = scy - cosf(rel) * R2;
                float ra = atan2f(iy - scy, ix - scx);
                float ux = cosf(ra), uy = sinf(ra);
                float px_ = -uy, py_ = ux;
                dl->AddTriangleFilled(
                    { ix + ux * 9.f,  iy + uy * 9.f  },
                    { ix + px_ * 6.f, iy + py_ * 6.f },
                    { ix - px_ * 6.f, iy - py_ * 6.f }, r.col);
                char db2[16];
                snprintf(db2, sizeof(db2), "%.0fm", r.dist);
                DrawText(dl, ix - 12, iy + 10, IM_COL32(255,255,255,200), db2);
            }
        }

        // ---- 円形レーダー ----
        if (cfg.espEnabled && cfg.radarOn) {
            float R   = cfg.radarSize;
            float rcx = ox + monW - R - 30.f;
            float rcy = oy + R + 30.f;
            dl->AddCircleFilled({ rcx, rcy }, R, IM_COL32(12,14,20,170), 0);
            dl->AddCircleFilled({ rcx, rcy }, R * 0.5f, IM_COL32(18,20,28,120), 0);
            dl->AddCircle({ rcx, rcy }, R, IM_COL32(255,255,255,170), 0, 1.5f);
            dl->AddCircle({ rcx, rcy }, R * 0.5f, IM_COL32(255,255,255,60), 0, 1.f);
            dl->AddLine({ rcx - R, rcy }, { rcx + R, rcy }, IM_COL32(255,255,255,50));
            dl->AddLine({ rcx, rcy - R }, { rcx, rcy + R }, IM_COL32(255,255,255,50));
            dl->AddTriangleFilled({ rcx, rcy - R - 6 }, { rcx - 4, rcy - R - 1 },
                                  { rcx + 4, rcy - R - 1 }, IM_COL32(255,255,255,160));
            dl->AddTriangleFilled({ rcx, rcy - 7 }, { rcx - 5, rcy + 5 },
                                  { rcx + 5, rcy + 5 }, IM_COL32(120,200,255,240));
            float aa = (cam.camRot.Yaw - 90.f) * 0.0174533f;
            float ca = cosf(aa), sa = sinf(aa);
            for (auto& r : rens) {
                auto& e = *r.e;
                if (r.team && !cfg.drawTeammates) continue;
                float rx = r.pos.x - cam.myPos.x, ry = r.pos.y - cam.myPos.y;
                float d2 = sqrtf(rx * rx + ry * ry);
                if (d2 > cfg.radarRange || d2 < 1.f) continue;
                float sx = rx * ca - ry * sa;
                float sy = rx * sa + ry * ca;
                float px = rcx + sx / cfg.radarRange * R;
                float py = rcy + sy / cfg.radarRange * R;
                dl->AddCircleFilled({ px, py }, 4.f, IM_COL32(0,0,0,150));
                dl->AddCircleFilled({ px, py }, 3.2f, r.col);
                float hx2, hy2;
                if (e.hasYaw) {
                    float fr = e.yaw * 0.0174533f;
                    float fx3 = cosf(fr), fy3 = sinf(fr);
                    hx2 = fx3 * ca - fy3 * sa;
                    hy2 = fx3 * sa + fy3 * ca;
                } else {
                    float vx = e.vel.x, vy = e.vel.y;
                    float vl = vx * vx + vy * vy;
                    if (vl < 50.f * 50.f) { hx2 = hy2 = 0; }
                    else { vl = sqrtf(vl); vx /= vl; vy /= vl;
                           hx2 = vx * ca - vy * sa; hy2 = vx * sa + vy * ca; }
                }
                if (hx2 || hy2)
                    dl->AddLine({ px, py }, { px + hx2 * 7.f, py + hy2 * 7.f },
                                r.col, 1.5f);
            }
            char rb[32];
            snprintf(rb, sizeof(rb), "%.0fm", cfg.radarRange / 100.f);
            DrawText(dl, rcx - R, rcy + R + 2, IM_COL32(255,255,255,180), rb);
        }

        // ---- グローバル描画 ----
        if (cfg.espFov)
            dl->AddCircle({ scx, scy }, cfg.aimFovPx, uFov, 0, 1.5f);
        if (cfg.espCross)
            dl->AddCircleFilled({ scx, scy }, 2.5f, IM_COL32(255,255,255,220));
        if (g_aimDValid.load() && g_aimHeld.load()) {
            float ax = ox + g_aimDX.load(), ay = oy + g_aimDY.load();
            dl->AddCircle({ ax, ay }, 6.f, IM_COL32(255,80,80,255), 0, 2.f);
            dl->AddLine({ ax - 10, ay }, { ax + 10, ay }, IM_COL32(255,80,80,255), 1.5f);
            dl->AddLine({ ax, ay - 10 }, { ax, ay + 10 }, IM_COL32(255,80,80,255), 1.5f);
        }

        if (cfg.debugHud) {
            char hud[256];
            snprintf(hud, sizeof(hud),
                     "dma:%s  km:%s  ents:%d/%d  team:%d  aim:%s\ncam:(%.0f,%.0f,%.0f) fov:%.0f  [Insert]=menu [End]=panic",
                     g_attached ? "OK" : "--",
                     km.IsOpen() ? cfg.kmboxCom : "--",
                     g.lastShownCount, g.lastCandCount, cam.myTeam,
                     g_aimHeld ? "HELD" : "-",
                     cam.camLoc.x, cam.camLoc.y, cam.camLoc.z, cam.fov);
            DrawText(dl, ox + 8, oy + 8, IM_COL32(255,255,255,220), hud);
        }

        // ---- 起動6秒: モニタ識別マーカー ----
        if (GetTickCount() - bootT < 6000) {
            // main側でモニタ枠は描く (mons情報が必要なため)
        }

        // ---- 補間バッファ老化掃除 ----
        for (auto it = m_.begin(); it != m_.end();) {
            if (now - it->second.cur.t > 1500) it = m_.erase(it);
            else ++it;
        }
    }
};

inline Esp g_esp;
