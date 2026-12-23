#pragma once
// 共有設定 + グローバル宣言
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <Windows.h>
#include "dma.h"
#include "kmbox.h"
#include "ferrum.h"
#include "game.h"

struct Config {
    // ---- aimbot ----
    bool  aimEnabled    = true;
    int   aimKey        = VK_RBUTTON;  // ローカルキーフォールバック
    int   aimBtnMask    = 1;           // bit0-4=kmboxボタン bit5=ローカルキー
    int   aimPollMs     = 15;
    int   aimBoneIdx    = 0;           // 0=head 1=neck 2=chest 3=pelvis
    float aimFovPx      = 120.f;
    float aimSmooth     = 6.f;         // smooth除数: 1=即吸着, 大=滑らか (step=err/smooth)
    bool  aimWrite      = false;       // ControlRotation直接書き込みaim (KMBox迂回)
    bool  ferrumProxy   = false;       // Ferrum Mouse Proxyでマウス移動 (km.moveの代わり)
    int   ferrumWindow  = 128;         // proxyバッファ microframes (128=16ms)
    const char* ferrumCom = "COM6";    // Ferrum App仮想ポート
    float countsPerDegX = 0.f;         // 校正値: 1度あたりのマウスcount (0=未校正)
    float countsPerDegY = 0.f;
    bool  calibReq      = false;       // ランタイム校正要求 (cfg非保存)
    float aimSpeed      = 22.f;        // (legacy: cfg互換のみ)
    float aimSpeedX     = 0.18f;       // (legacy: cfg互換のみ)
    float aimSpeedY     = 0.15f;       // (legacy: cfg互換のみ)
    float aimMaxStep    = 45.f;        // (legacy: cfg互換のみ)
    bool  aimSticky     = true;
    int   aimPrio       = 0;           // 0=照準最近 1=距離最近 2=HP最低
    float aimBoostFar   = 0.f;         // (legacy: cfg互換のみ)
    float aimOffY       = 0.f;         // 狙い位置オフセットpx
    float aimPredMs     = 80.f;        // 予測リード ms
    float aimBulletSpd  = 0.f;         // 弾速 m/s (0=hitscan)
    bool  aimHumanize   = false;
    float aimJitter     = 0.5f;
    bool  aimVisOnly    = false;
    bool  aimAllTeams   = false;       // チームフィルタ無効
    bool  rcsEnabled    = false;
    float rcsPx         = 3.f;
    // ---- triggerbot ----
    bool  trigEnabled   = true;
    float trigRadiusPx  = 10.f;
    int   trigDelayMs   = 60;
    bool  trigOnlyAiming = false;
    int   trigJitterMs  = 0;
    bool  trigVisOnly   = false;
    // ---- ESP ----
    bool  espEnabled  = true;
    bool  espBox      = true;
    bool  espCorner   = true;          // コーナーボックス
    bool  espSnap     = true;
    bool  espHp       = true;
    bool  espDist     = true;
    bool  espName     = true;
    bool  espOffscreen = false;
    bool  espThreat   = false;
    bool  espBones    = false;         // 主要関節ドット
    bool  espSkel     = true;          // スケルトン線 (骨格階層)
    bool  espSkelLine = true;          // (cfg互換 — espSkelと同義扱い)
    bool  espHeadCircle = true;
    bool  espFov      = true;
    bool  espCross    = true;
    bool  espFill     = true;
    bool  espFade     = true;
    float espThick    = 2.0f;
    float espSmooth   = 0.55f;         // (legacy — 補間方式に置換)
    float espInterp   = 1.2f;          // 補間係数上限 (>1 = 僅かに外挿)
    int   visMode     = 0;             // 0=flag 1=lastRT 2=both 3=rt-freeze 4=physx
    bool  drawTeammates = false;
    bool  drawDead    = false;         // 死体ESP ([X]グレー箱)
    // ---- radar ----
    bool  radarOn   = false;
    float radarRange = 3000.f;
    float radarSize  = 160.f;
    // ---- colors ----
    float colVis[4]   = { 1.f, .20f, .20f, 1.f  };
    float colHid[4]   = { 1.f, .90f, .20f, .75f };
    float colTeam[4]  = { .30f,.60f, 1.f,  .8f  };
    float colPaper[4] = { .63f,.31f, 1.f,  .8f  };
    float colFov[4]   = { 1.f, 1.f,  1.f,  .25f };
    float colSkel[4]  = { 1.f, 1.f,  1.f,  .9f  };  // スケルトン
    float colAccent[4]= { .15f,.55f, .95f, 1.f  };
    // ---- misc ----
    int   screenW = 1920, screenH = 1080;
    int   gameW = 0, gameH = 0;
    float calX = 1.f, calY = 1.f;
    float zOff = 0.f;
    bool  autoRes = true;
    int   monitorIdx = 0;
    bool  debugHud = true;
    bool  fuserTest = false;
    int   menuKey  = VK_INSERT;
    int   panicKey = VK_END;
    const char* process = "Strinova-Win64-Shipping.exe";
    const char* kmboxCom = "COM5";
};
extern Config cfg;

// ---- 共有グローバル (main.cppで定義) ----
extern Game   g;
extern KMBox  km;
extern FerrumProxy ferrum;
extern std::atomic<bool>  g_running;
extern std::atomic<bool>  g_attached;
extern std::atomic<bool>  g_aimHeld;
extern std::atomic<float> g_aimDX, g_aimDY;
extern std::atomic<bool>  g_aimDValid;
extern std::atomic<bool>  g_leftHeld;
extern std::atomic<int>   g_btnState[5];
extern std::atomic<float> g_yawScale, g_pitchScale;   // InputYawScale実測値 (0=未取得)
extern std::atomic<float> g_cpdEstX, g_cpdEstY;       // 適応推定 counts/deg (0=未確定)

static const char* aimBtns[]  = { "right", "middle", "side1", "side2", "left", "local-key" };
static const char* aimBones[] = { "Head", "Neck", "Chest", "Pelvis" };

// ---------- config save/load (ini) ----------
inline void SaveConfig(const char* path) {
    FILE* f = fopen(path, "w");
    if (!f) return;
#define W_B(k)   fprintf(f, "%s=%d\n", #k, (int)cfg.k)
#define W_F(k)   fprintf(f, "%s=%.3f\n", #k, cfg.k)
#define W_I(k)   fprintf(f, "%s=%d\n", #k, cfg.k)
#define W_C(k)   fprintf(f, "%s=%.3f %.3f %.3f %.3f\n", #k, cfg.k[0], cfg.k[1], cfg.k[2], cfg.k[3])
    W_B(aimEnabled); W_I(aimKey); W_I(aimBtnMask); W_I(aimPollMs); W_I(aimBoneIdx);
    W_F(aimFovPx); W_F(aimSmooth); W_F(aimSpeed); W_F(aimSpeedX); W_F(aimSpeedY); W_F(aimMaxStep);
    W_B(aimSticky); W_B(aimVisOnly); W_B(aimAllTeams); W_B(aimWrite); W_I(aimPrio);
    W_B(ferrumProxy); W_I(ferrumWindow);
    W_F(countsPerDegX); W_F(countsPerDegY);
    fprintf(f, "ferrumCom=%s\n", cfg.ferrumCom);
    W_F(aimBoostFar); W_F(aimOffY); W_F(aimPredMs); W_F(aimBulletSpd);
    W_B(aimHumanize); W_F(aimJitter);
    W_B(rcsEnabled); W_F(rcsPx);
    W_B(trigEnabled); W_F(trigRadiusPx); W_I(trigDelayMs); W_B(trigOnlyAiming); W_I(trigJitterMs); W_B(trigVisOnly);
    W_B(espEnabled); W_B(espBox); W_B(espCorner); W_B(espSnap); W_B(espHp);
    W_B(espDist); W_B(espName); W_B(espOffscreen); W_B(espThreat); W_B(espBones); W_B(espSkel); W_B(espSkelLine); W_B(espHeadCircle);
    W_B(espFov); W_B(espCross); W_B(espFill); W_B(espFade);
    W_F(espThick); W_F(espSmooth); W_F(espInterp); W_I(visMode); W_B(drawTeammates); W_B(drawDead);
    W_C(colVis); W_C(colHid); W_C(colTeam); W_C(colPaper); W_C(colFov); W_C(colSkel); W_C(colAccent);
    W_I(screenW); W_I(screenH); W_B(autoRes); W_I(monitorIdx);
    W_I(gameW); W_I(gameH); W_F(calX); W_F(calY); W_F(zOff);
    W_B(radarOn); W_F(radarRange); W_F(radarSize);
    W_B(debugHud); W_I(menuKey); W_I(panicKey);
    fprintf(f, "kmboxCom=%s\n", cfg.kmboxCom);
    fclose(f);
#undef W_B
#undef W_F
#undef W_I
#undef W_C
}

inline void LoadConfig(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char* v = eq + 1;
#define R_B(k)  if (!strcmp(line,#k)) cfg.k = atoi(v) != 0;
#define R_I(k)  if (!strcmp(line,#k)) cfg.k = atoi(v);
#define R_F(k)  if (!strcmp(line,#k)) cfg.k = (float)atof(v);
#define R_C(k)  if (!strcmp(line,#k)) sscanf(v, "%f %f %f %f", &cfg.k[0], &cfg.k[1], &cfg.k[2], &cfg.k[3]);
        R_B(aimEnabled); R_I(aimKey); R_I(aimBtnMask); R_I(aimPollMs); R_I(aimBoneIdx);
        if (!strcmp(line,"aimBtnIdx")) cfg.aimBtnMask = 1 << atoi(v);
        R_F(aimFovPx); R_F(aimSmooth); R_F(aimSpeed); R_F(aimSpeedX); R_F(aimSpeedY); R_F(aimMaxStep);
        R_B(aimSticky); R_B(aimVisOnly); R_B(aimAllTeams); R_B(aimWrite); R_I(aimPrio);
        R_B(ferrumProxy); R_I(ferrumWindow);
        R_F(countsPerDegX); R_F(countsPerDegY);
        if (!strcmp(line, "ferrumCom")) {
            static char fbuf[32];
            strncpy(fbuf, v, 31);
            if (char* p = strpbrk(fbuf, "\r\n")) *p = 0;
            cfg.ferrumCom = fbuf;
        }
        R_F(aimBoostFar); R_F(aimOffY); R_F(aimPredMs); R_F(aimBulletSpd);
        R_B(aimHumanize); R_F(aimJitter);
        R_B(rcsEnabled); R_F(rcsPx);
        R_B(trigEnabled); R_F(trigRadiusPx); R_I(trigDelayMs); R_B(trigOnlyAiming); R_I(trigJitterMs); R_B(trigVisOnly);
        R_B(espEnabled); R_B(espBox); R_B(espCorner); R_B(espSnap); R_B(espHp);
        R_B(espDist); R_B(espName); R_B(espOffscreen); R_B(espThreat); R_B(espBones); R_B(espSkel); R_B(espSkelLine); R_B(espHeadCircle);
        R_B(espFov); R_B(espCross); R_B(espFill); R_B(espFade);
        R_F(espThick); R_F(espSmooth); R_F(espInterp); R_I(visMode); R_B(drawTeammates); R_B(drawDead);
        R_I(gameW); R_I(gameH); R_F(calX); R_F(calY); R_F(zOff);
        R_B(radarOn); R_F(radarRange); R_F(radarSize);
        R_C(colVis); R_C(colHid); R_C(colTeam); R_C(colPaper); R_C(colFov); R_C(colSkel); R_C(colAccent);
        R_I(screenW); R_I(screenH); R_B(autoRes); R_I(monitorIdx);
        R_B(debugHud); R_I(menuKey); R_I(panicKey);
        if (!strcmp(line, "kmboxCom")) {
            static char buf[32];
            strncpy(buf, v, 31);
            if (char* p = strpbrk(buf, "\r\n")) *p = 0;
            cfg.kmboxCom = buf;
        }
    }
#undef R_B
#undef R_I
#undef R_F
#undef R_C
    fclose(f);
}
