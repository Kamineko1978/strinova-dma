// Strinova DMA cheat — ESP / Aimbot / Triggerbot (core rewrite)
//   チートPC上で動作。FPGA DMAで読み取り → Fuser合成用に不透明黒背景で描画。
//   構成: reader(30Hz世界スナップショット) → esp(補間+生POVで毎フレームW2S)
//         aim(対象pawn直読み→角度空間+予測) / trigger(照準距離判定)
#include "common.h"
#include "overlay.h"
#include "esp.h"
#include "menu.h"
#include "features.h"
#include <thread>
#include <vector>
#include <algorithm>
#include <cstdarg>
#include <ctime>

// ---------- グローバル定義 ----------
Config cfg;
Game   g;
KMBox  km;
FerrumProxy ferrum;
std::atomic<bool>  g_running{ true };
std::atomic<bool>  g_attached{ false };
std::atomic<bool>  g_aimHeld{ false };
std::atomic<float> g_aimDX{ 0.f }, g_aimDY{ 0.f };
std::atomic<bool>  g_aimDValid{ false };
std::atomic<bool>  g_leftHeld{ false };
std::atomic<int>   g_btnState[5];
std::atomic<float> g_yawScale{0}, g_pitchScale{0};
std::atomic<float> g_cpdEstX{0}, g_cpdEstY{0};

// ---------- DMAリーダスレッド ----------
void ReaderThread() {
    while (g_running) {
        if (g.dma->Init(cfg.process)) break;
        Sleep(3000);
    }
    printf("[+] attached pid=%lu base=0x%llx\n", g.dma->pid, g.dma->base);
    g_attached = true;
    if (km.IsOpen()) km.EchoOff();

    static uint64_t perfT = 0;
    while (g_running) {
        uint64_t t0 = GetTickCount64();
        if (!g.UpdateWorld()) { Sleep(500); continue; }
        g.teamCheck = !cfg.drawTeammates;
        g.UpdateEntities();
        g.calX = cfg.calX; g.calY = cfg.calY;
        g.zOff = cfg.zOff; g.visMode = cfg.visMode;
        if (t0 - perfT > 5000) {
            perfT = t0;
            dbglog("[perf] reader=%llums ents=%d/%d myteam=%d\n",
                   (unsigned long long)(GetTickCount64() - t0),
                   g.lastShownCount, g.lastCandCount, g.view.myTeam);
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                for (auto& e2 : g.ents) {
                    dbglog("    ent p=%llx t=%d hp=%.0f/%.0f ls=%d%s%s%s%s %s\n",
                           (unsigned long long)e2.pawn, e2.team,
                           e2.health, e2.healthMax, e2.lifeState,
                           e2.isMe ? " ME" : "",
                           e2.onScreen ? " SCR" : " off",
                           e2.alive() ? "" : " DEAD",
                           e2.visible ? " vis" : " hid",
                           e2.name.c_str());
                }
            }
            static uint64_t savedSig = 0;
            uint64_t sig = g.DetectSig();
            if (g.HasC2W() && sig != savedSig) {
                g.SaveDetected("strinova_off.cfg");
                savedSig = sig;
            }
        }
        TriggerTick(g_aimHeld.load());
        Sleep(1);
    }
}

// ---------- モニタ列挙 ----------
static std::vector<RECT> g_mons;
static BOOL CALLBACK MonEnum(HMONITOR, HDC, LPRECT r, LPARAM) {
    g_mons.push_back(*r); return TRUE;
}

// ---------- メイン ----------
// 例外をdebug.logへ記録 (クラッシュ原因特定用)
static LONG WINAPI CrashLog(PEXCEPTION_POINTERS ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    // 実障害のみ記録 — DBG系制御コード/スレッド命名/ブレークポイントは除外
    switch (code) {
        case 0xC0000005: case 0xC00000FD: case 0xC000001D:
        case 0xC0000094: case 0xC0000409: case 0xC0000374:
            break;
        default: return EXCEPTION_CONTINUE_SEARCH;
    }
    dbglog("[CRASH] code=0x%08lX addr=0x%llX rip=0x%llX\n",
           (unsigned long)code,
           (unsigned long long)ep->ExceptionRecord->ExceptionAddress,
           (unsigned long long)ep->ContextRecord->Rip);
    return EXCEPTION_CONTINUE_SEARCH;
}

int main() {
    HANDLE inst = CreateMutexA(nullptr, TRUE, "strinova_dma_mtx_v1");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        printf("[!] already running - kill the old strinova_dma.exe first\n");
        return 1;
    }
    SetProcessDPIAware();
    AddVectoredExceptionHandler(1, CrashLog);

    srand((unsigned)time(nullptr));
    LoadConfig("strinova_dma.cfg");
    { FILE* dl = fopen(dbglogPath().c_str(), "w"); if (dl) fclose(dl); }
    g.LoadDetected("strinova_off.cfg");
    if (g_map.Load("strinova_mesh.bin")) {
        dbglog("[+] mesh.bin loaded: %llu tris (physx vis available)\n",
               (unsigned long long)g_map.nTris);
    } else {
        dbglog("[i] strinova_mesh.bin not found — physx vis disabled\n");
    }
    if (!km.Open(cfg.kmboxCom))
        printf("[!] kmbox open failed (%s) - aim/trigger disabled\n", cfg.kmboxCom);
    if (cfg.ferrumProxy) {
        if (ferrum.Open(cfg.ferrumCom)) {
            ferrum.Start(cfg.ferrumWindow);
            printf("[+] ferrum proxy started (%s, window=%d)\n",
                   cfg.ferrumCom, cfg.ferrumWindow);
        } else {
            printf("[!] ferrum open failed (%s) - falling back to kmbox moves\n",
                   cfg.ferrumCom);
            cfg.ferrumProxy = false;
        }
    }

    EnumDisplayMonitors(nullptr, nullptr, MonEnum, 0);
    if (cfg.monitorIdx >= (int)g_mons.size()) cfg.monitorIdx = 0;

    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) { vx = vy = 0; vw = 1920; vh = 1080; }
    printf("[+] virtual screen %dx%d @ (%d,%d), monitors=%zu\n",
           vw, vh, vx, vy, g_mons.size());
    for (size_t i = 0; i < g_mons.size(); i++)
        printf("    mon%zu: %dx%d @ (%d,%d)\n", i,
               g_mons[i].right - g_mons[i].left,
               g_mons[i].bottom - g_mons[i].top,
               g_mons[i].left, g_mons[i].top);

    RECT mr = (cfg.monitorIdx < (int)g_mons.size())
              ? g_mons[cfg.monitorIdx]
              : RECT{ 0, 0, 1920, 1080 };
    int monW = mr.right - mr.left, monH = mr.bottom - mr.top;
    if (!cfg.autoRes) { monW = cfg.screenW; monH = cfg.screenH; }
    float ox = (float)(mr.left - vx), oy = (float)(mr.top - vy);

    g.dma = new DMA();
    g.screenW = cfg.gameW > 0 ? cfg.gameW : monW;
    g.screenH = cfg.gameH > 0 ? cfg.gameH : monH;
    g.outW = monW; g.outH = monH;
    std::thread rt(ReaderThread);
    std::thread it(InputThread);
    std::thread at(AimThread);

    Overlay ov;
    if (!ov.Create(vw, vh, "ov", vx, vy)) {
        printf("overlay create failed\n"); return 1;
    }
    ApplyMenuStyle();
    SetWindowPos(ov.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

    float cx = monW * 0.5f, cy = monH * 0.5f;
    bool menuOpen = false;
    bool menuKd = false, panicKd = false;
    DWORD bootT = GetTickCount();

    while (g_running) {
        bool kd = (GetAsyncKeyState(cfg.menuKey) & 0x8000) != 0;
        if (kd && !menuKd) menuOpen = !menuOpen;
        menuKd = kd;
        bool pk = (GetAsyncKeyState(cfg.panicKey) & 0x8000) != 0;
        if (pk && !panicKd) cfg.espEnabled = !cfg.espEnabled;
        panicKd = pk;
        // ---- fuser診断キー ----
        static bool f1d = false, f2d = false, f3d = false, f5d = false;
        bool f1 = (GetAsyncKeyState(VK_F1) & 0x8000) != 0;
        if (f1 && !f1d) cfg.fuserTest = !cfg.fuserTest;
        f1d = f1;
        bool f2 = (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
        if (f2 && !f2d && g_mons.size() > 1) {
            cfg.monitorIdx = (cfg.monitorIdx + 1) % (int)g_mons.size();
            printf("[+] monitor -> mon%d\n", cfg.monitorIdx);
        }
        f2d = f2;
        static const float keyCols[][3] = {
            {0,0,0}, {0,1,0}, {0,0,1}, {1,0,1}, {1,1,1}
        };
        static const char* keyNames[] = { "black", "green", "blue", "magenta", "white" };
        static int keyIdx = 0;
        bool f3 = (GetAsyncKeyState(VK_F3) & 0x8000) != 0;
        if (f3 && !f3d) {
            keyIdx = (keyIdx + 1) % 5;
            ov.clearR = keyCols[keyIdx][0];
            ov.clearG = keyCols[keyIdx][1];
            ov.clearB = keyCols[keyIdx][2];
            printf("[+] key color -> %s\n", keyNames[keyIdx]);
        }
        f3d = f3;
        bool f5 = (GetAsyncKeyState(VK_F5) & 0x8000) != 0;
        if (f5 && !f5d) {
            std::lock_guard<std::mutex> lk(g.mtx);
            FILE* lf = fopen("bones.log", "a");
            for (auto& e : g.ents) {
                if (e.isMe || e.bonesW.empty()) continue;
                auto out = [&](const char* fmt, ...) {
                    char b[512]; va_list ap; va_start(ap, fmt);
                    vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
                    fputs(b, stdout); if (lf) fputs(b, lf);
                };
                out("=== bones pawn=0x%llx name=%s pos=(%.0f,%.0f,%.0f) skel=%s\n",
                    (unsigned long long)e.pawn, e.name.c_str(),
                    e.pos.x, e.pos.y, e.pos.z, e.skel ? "yes" : "no");
                std::vector<int> ord(e.bonesW.size());
                for (size_t i = 0; i < ord.size(); i++) ord[i] = (int)i;
                std::sort(ord.begin(), ord.end(), [&](int a, int b) {
                    return e.bonesW[a].z > e.bonesW[b].z;
                });
                for (int i : ord) {
                    auto& b = e.bonesW[i];
                    const char* par = "";
                    char parb[64] = {};
                    if (e.skel && i < (int)e.skel->parent.size()) {
                        int p = e.skel->parent[i];
                        // 親骨名も併記
                        for (auto& kv : e.skel->byName)
                            if (kv.second == i) { snprintf(parb, sizeof(parb), " \"%s\"->%d", kv.first.c_str(), p); break; }
                        par = parb;
                    }
                    out("  [%2d] h=%4.0f  world(%.0f,%.0f,%.0f)%s\n",
                        i, b.z - e.foot.z, b.x, b.y, b.z, par);
                }
                break;
            }
            if (lf) fclose(lf);
            printf("[+] dumped -> bones.log\n");
        }
        f5d = f5;

        // 対象モニタ変更を即時反映
        if (cfg.monitorIdx < (int)g_mons.size()) {
            RECT r2 = g_mons[cfg.monitorIdx];
            monW = r2.right - r2.left; monH = r2.bottom - r2.top;
            if (!cfg.autoRes) { monW = cfg.screenW; monH = cfg.screenH; }
            g.outW = monW; g.outH = monH;
            g.screenW = cfg.gameW > 0 ? cfg.gameW : monW;
            g.screenH = cfg.gameH > 0 ? cfg.gameH : monH;
            ox = (float)(r2.left - vx); oy = (float)(r2.top - vy);
            cx = monW * 0.5f; cy = monH * 0.5f;
        }

        // ---- 生POV: カメラを描画レートで直読み (カメラ振り時のESPラグ根絶) ----
        ViewState cam;
        {
            struct { FVector loc; FRotator rot; float fov; } pv{};
            bool ok = false;
            uint64_t pov = g.CamPov();
            if (g_attached && pov)
                ok = g.dma->Read(pov, &pv, sizeof(pv))
                     && std::isfinite(pv.loc.x) && std::isfinite(pv.rot.Yaw);
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                cam = g.view;
            }
            if (ok) { cam.camLoc = pv.loc; cam.camRot = pv.rot; cam.fov = pv.fov; }
        }

        bool cont = ov.Frame([&] {
            auto* dl = ImGui::GetBackgroundDrawList();
            g_esp.Frame(dl, cam, ox, oy, monW, monH, bootT);

            // fuserテストパターン
            if (cfg.fuserTest) {
                dl->AddRectFilled({ ox, oy }, { ox + monW, oy + monH },
                                  IM_COL32(255, 0, 255, 255));
                dl->AddRectFilled({ ox + 100, oy + 100 }, { ox + 400, oy + 300 },
                                  IM_COL32(0, 255, 0, 255));
                dl->AddRectFilled({ ox + 500, oy + 100 }, { ox + 800, oy + 300 },
                                  IM_COL32(255, 255, 0, 255));
                dl->AddText({ ox + 100, oy + 350 }, IM_COL32(255,255,255,255),
                            "FUSER TEST: if you see magenta bg + boxes, overlay pipeline OK");
            }

            // 起動6秒: モニタ識別マーカー
            if (GetTickCount() - bootT < 6000) {
                for (size_t i = 0; i < g_mons.size(); i++) {
                    float mx = (float)(g_mons[i].left - vx);
                    float my = (float)(g_mons[i].top - vy);
                    float mw = (float)(g_mons[i].right - g_mons[i].left);
                    float mh = (float)(g_mons[i].bottom - g_mons[i].top);
                    ImU32 mc = i == (size_t)cfg.monitorIdx
                               ? IM_COL32(0,255,0,255) : IM_COL32(255,255,0,255);
                    dl->AddRect({ mx + 4, my + 4 }, { mx + mw - 4, my + mh - 4 }, mc, 0, 0, 8.f);
                    char lb[32];
                    snprintf(lb, sizeof(lb), "mon%zu%s  %dx%d", i,
                             i == (size_t)cfg.monitorIdx ? " [ESP target]" : "",
                             (int)mw, (int)mh);
                    dl->AddText({ mx + 30, my + 60 }, mc, lb);
                }
            }

            if (menuOpen)
                DrawMenu(menuOpen, g_mons, ox, oy, cx, cy, monW, monH);
        });
        if (!cont) g_running = false;
        static bool wasOpen = false;
        if (wasOpen && !menuOpen) {
            SaveConfig("strinova_dma.cfg");
            g.SaveDetected("strinova_off.cfg");
        }
        wasOpen = menuOpen;
    }

    SaveConfig("strinova_dma.cfg");
    g.SaveDetected("strinova_off.cfg");
    ov.Shutdown();
    rt.join();
    it.join();
    at.join();
    g.dma->Close();
    return 0;
}
