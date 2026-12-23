#pragma once
// menu.h — ImGuiメニュー + スタイル
#include "common.h"
#include "esp.h"
#include "imgui.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <cmath>

inline void ApplyAccent() {
    ImGuiStyle& s = ImGui::GetStyle();
    ImVec4 a(cfg.colAccent[0], cfg.colAccent[1], cfg.colAccent[2], 1.f);
    ImVec4 ah(std::min(a.x + .15f, 1.f), std::min(a.y + .15f, 1.f),
              std::min(a.z + .15f, 1.f), 1.f);
    s.Colors[ImGuiCol_CheckMark]        = a;
    s.Colors[ImGuiCol_SliderGrab]       = a;
    s.Colors[ImGuiCol_SliderGrabActive] = ah;
    s.Colors[ImGuiCol_Button]           = ImVec4(a.x*.28f, a.y*.28f, a.z*.34f, 1.f);
    s.Colors[ImGuiCol_ButtonHovered]    = ImVec4(a.x*.55f, a.y*.55f, a.z*.62f, 1.f);
    s.Colors[ImGuiCol_ButtonActive]     = a;
    s.Colors[ImGuiCol_TabHovered]       = ImVec4(a.x*.6f, a.y*.6f, a.z*.7f, 1.f);
    s.Colors[ImGuiCol_TabActive]        = ImVec4(a.x*.35f, a.y*.35f, a.z*.42f, 1.f);
    s.Colors[ImGuiCol_HeaderHovered]    = ImVec4(a.x*.4f, a.y*.4f, a.z*.5f, .8f);
    s.Colors[ImGuiCol_HeaderActive]     = a;
    s.Colors[ImGuiCol_SeparatorHovered] = a;
    s.Colors[ImGuiCol_ResizeGrip]       = ImVec4(a.x, a.y, a.z, .2f);
    s.Colors[ImGuiCol_ResizeGripHovered]= ImVec4(a.x, a.y, a.z, .6f);
    s.Colors[ImGuiCol_ResizeGripActive] = a;
}

inline void ApplyMenuStyle() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding   = 9.f;  s.ChildRounding  = 6.f;
    s.FrameRounding    = 5.f;  s.PopupRounding  = 5.f;
    s.GrabRounding     = 5.f;  s.ScrollbarRounding = 6.f;
    s.TabRounding      = 5.f;  s.TabBorderSize  = 0.f;
    s.WindowBorderSize = 1.f;
    s.WindowPadding    = { 12.f, 10.f };
    s.FramePadding     = { 7.f, 4.f };
    s.ItemSpacing      = { 8.f, 6.f };
    s.ItemInnerSpacing = { 6.f, 4.f };
    s.ScrollbarSize    = 11.f;
    s.WindowTitleAlign = { 0.5f, 0.5f };
    s.AntiAliasedLines = true; s.AntiAliasedFill = true;
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]        = { .055f,.06f,.075f,.96f };
    c[ImGuiCol_ChildBg]         = { .07f,.075f,.09f,.9f };
    c[ImGuiCol_PopupBg]         = { .07f,.075f,.09f,.97f };
    c[ImGuiCol_TitleBg]         = { .04f,.045f,.06f,1.f };
    c[ImGuiCol_TitleBgActive]   = { .07f,.08f,.10f,1.f };
    c[ImGuiCol_Border]          = { .22f,.25f,.32f,.55f };
    c[ImGuiCol_FrameBg]         = { .11f,.12f,.15f,.9f };
    c[ImGuiCol_FrameBgHovered]  = { .16f,.18f,.22f,.95f };
    c[ImGuiCol_FrameBgActive]   = { .18f,.21f,.26f,1.f };
    c[ImGuiCol_Tab]             = { .10f,.11f,.14f,1.f };
    c[ImGuiCol_TabUnfocused]    = { .08f,.09f,.11f,1.f };
    c[ImGuiCol_Header]          = { .14f,.15f,.19f,.8f };
    c[ImGuiCol_Text]            = { .92f,.93f,.95f,1.f };
    c[ImGuiCol_TextDisabled]    = { .45f,.48f,.55f,1.f };
    c[ImGuiCol_Separator]       = { .22f,.25f,.32f,.5f };
    c[ImGuiCol_MenuBarBg]       = { .08f,.09f,.11f,1.f };
    ApplyAccent();
}

// mons = モニタリスト, menuOpen = 開閉状態 (呼び出し側で管理)
inline void DrawMenu(bool& menuOpen, const std::vector<RECT>& mons,
                     float ox, float oy, float cx, float cy,
                     int monW, int monH) {
    ApplyAccent();
    ImGui::SetNextWindowPos({ ox + cx - 270, oy + cy - 310 }, ImGuiCond_Once);
    ImGui::SetNextWindowSize({ 540, 620 }, ImGuiCond_Once);
    ImGui::Begin("Strinova DMA", &menuOpen, ImGuiWindowFlags_NoCollapse);
    // ---- ステータスバー ----
    {
        ImGui::TextColored(g_attached ? ImVec4(.3f,1.f,.4f,1.f)
                                      : ImVec4(1.f,.35f,.35f,1.f),
                           "DMA %s", g_attached ? "ONLINE" : "WAITING");
        ImGui::SameLine(0, 14);
        ImGui::TextColored(km.IsOpen() ? ImVec4(.3f,1.f,.4f,1.f)
                                       : ImVec4(1.f,.35f,.35f,1.f),
                           "KM %s", km.IsOpen() ? cfg.kmboxCom : "NONE");
        ImGui::SameLine(0, 14);
        ImGui::TextDisabled("ents %d/%d", g.lastShownCount, g.lastCandCount);
        ImGui::Separator();
    }
    if (ImGui::BeginTabBar("tabs")) {
        // ==================== ESP ====================
        if (ImGui::BeginTabItem("ESP")) {
            ImGui::Checkbox("ESP master", &cfg.espEnabled);
            ImGui::SameLine(0, 20);
            ImGui::Checkbox("Teammates/BOT", &cfg.drawTeammates);
            ImGui::SameLine(0, 20);
            ImGui::Checkbox("Dead bodies", &cfg.drawDead);
            ImGui::SeparatorText("Box");
            ImGui::Checkbox("Box", &cfg.espBox);
            ImGui::SameLine(); ImGui::Checkbox("Corner", &cfg.espCorner);
            ImGui::SameLine(); ImGui::Checkbox("Fill", &cfg.espFill);
            ImGui::SameLine(); ImGui::Checkbox("Snapline", &cfg.espSnap);
            ImGui::SeparatorText("Skeleton");
            ImGui::Checkbox("Skeleton", &cfg.espSkel);
            ImGui::SameLine(); ImGui::Checkbox("Bone dots", &cfg.espBones);
            ImGui::SameLine(); ImGui::Checkbox("Head circle", &cfg.espHeadCircle);
            ImGui::SeparatorText("Info");
            ImGui::Checkbox("HP bar+num", &cfg.espHp);
            ImGui::SameLine(); ImGui::Checkbox("Distance", &cfg.espDist);
            ImGui::SameLine(); ImGui::Checkbox("Name", &cfg.espName);
            ImGui::Checkbox("Offscreen arrows", &cfg.espOffscreen);
            ImGui::SameLine(); ImGui::Checkbox("Threat !", &cfg.espThreat);
            ImGui::SeparatorText("Radar");
            ImGui::Checkbox("Radar", &cfg.radarOn);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(160);
            ImGui::SliderFloat("##radarR", &cfg.radarRange, 1000.f, 8000.f, "range %.0fcm");
            ImGui::SetNextItemWidth(160);
            ImGui::SliderFloat("Radar size", &cfg.radarSize, 80.f, 300.f, "%.0f px");
            ImGui::SeparatorText("Tuning");
            ImGui::Checkbox("Distance fade", &cfg.espFade);
            ImGui::SameLine(); ImGui::Checkbox("Debug HUD", &cfg.debugHud);
            ImGui::SliderFloat("Line thick", &cfg.espThick, 1.f, 4.f, "%.1f");
            ImGui::SliderFloat("Interp max", &cfg.espInterp, 0.5f, 2.0f, "%.2f");
            ImGui::Combo("Vis check", &cfg.visMode, "flag\0lastRT\0both\0rt-freeze\0physx\0");
            ImGui::SliderFloat("Head height (fallback)", &g.headZ, 100.f, 220.f, "%.0f cm");
            ImGui::EndTabItem();
        }
        // ==================== Aimbot ====================
        if (ImGui::BeginTabItem("Aimbot")) {
            ImGui::Checkbox("Enabled", &cfg.aimEnabled);
            ImGui::SameLine(0, 14);
            ImGui::TextDisabled("Buttons:");
            for (int b = 0; b < 6; b++) {
                bool chk = (cfg.aimBtnMask & (1 << b)) != 0;
                if (ImGui::Checkbox(aimBtns[b], &chk)) {
                    if (chk) cfg.aimBtnMask |= (1 << b);
                    else     cfg.aimBtnMask &= ~(1 << b);
                }
                if (b < 5) ImGui::SameLine();
            }
            {
                static const char* bnm[5] = { "R", "M", "S1", "S2", "L" };
                ImGui::TextDisabled("State:");
                ImGui::SameLine(0, 8);
                for (int b = 0; b < 5; b++) {
                    bool on = g_btnState[b].load() != 0;
                    ImGui::TextColored(on ? ImVec4(.3f,1.f,.4f,1.f)
                                          : ImVec4(.5f,.5f,.55f,1.f),
                                       "%s%s", bnm[b], on ? "*" : "");
                    ImGui::SameLine(0, 6);
                }
                ImGui::SameLine(0, 10);
                ImGui::TextColored(g_aimHeld ? ImVec4(.3f,1.f,.4f,1.f)
                                             : ImVec4(.9f,.3f,.3f,1.f),
                                   "aim:%s", g_aimHeld ? "HELD" : "-");
            }
            ImGui::SeparatorText("Movement");
            ImGui::SliderFloat("Smooth", &cfg.aimSmooth, 1.f, 50.f, "%.0f  (1=即吸着)");
            ImGui::SliderFloat("Offset Y", &cfg.aimOffY, -30.f, 30.f, "%.0f px");
            ImGui::SeparatorText("Prediction");
            ImGui::SliderFloat("Lead ms", &cfg.aimPredMs, 0.f, 300.f, "%.0f ms");
            ImGui::SliderFloat("Bullet spd", &cfg.aimBulletSpd, 0.f, 2000.f, "%.0f m/s (0=hitscan)");
            ImGui::Checkbox("Humanize", &cfg.aimHumanize);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140);
            ImGui::SliderFloat("##jit", &cfg.aimJitter, 0.f, 1.f, "jitter %.2f");
            ImGui::SeparatorText("Recoil control");
            ImGui::Checkbox("RCS (pull while firing)", &cfg.rcsEnabled);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140);
            ImGui::SliderFloat("##rcs", &cfg.rcsPx, 0.5f, 15.f, "%.1f px/33ms");
            ImGui::SeparatorText("Targeting");
            ImGui::Combo("Bone", &cfg.aimBoneIdx, aimBones, 4);
            ImGui::SliderFloat("FOV", &cfg.aimFovPx, 30.f, 400.f, "%.0f px");
            ImGui::Checkbox("Sticky target", &cfg.aimSticky);
            ImGui::SameLine(); ImGui::Checkbox("Visible only", &cfg.aimVisOnly);
            ImGui::SameLine(); ImGui::Checkbox("Aim all teams", &cfg.aimAllTeams);
            ImGui::SameLine(); ImGui::Checkbox("Write aim (mem)", &cfg.aimWrite);
            ImGui::SameLine(); ImGui::Checkbox("Ferrum proxy", &cfg.ferrumProxy);
            // COMポート選択 — QueryDosDeviceで存在するポートだけ列挙
            {
                static char comSel[16] = "";
                static std::vector<std::string> ports;
                static uint64_t portsAt = 0;
                // 1.5s毎に再列挙 (メニュー開きっぱでもホットプラグ追従)
                if (GetTickCount64() - portsAt > 1500) {
                    portsAt = GetTickCount64();
                    ports.clear();
                    for (int i = 1; i <= 255; i++) {
                        char nm[16], tgt[256];
                        snprintf(nm, sizeof(nm), "COM%d", i);
                        if (QueryDosDeviceA(nm, tgt, sizeof(tgt)))
                            ports.emplace_back(nm);
                    }
                    // 現在値が一覧に無ければ先頭に足す (未接続時も選択肢が消えない)
                    if (cfg.ferrumCom && *cfg.ferrumCom) {
                        bool found = false;
                        for (auto& p : ports) if (p == cfg.ferrumCom) found = true;
                        if (!found) ports.insert(ports.begin(), cfg.ferrumCom);
                    }
                }
                if (!ports.empty()) {
                    ImGui::SetNextItemWidth(90.f);
                    if (ImGui::BeginCombo("Ferrum COM", cfg.ferrumCom)) {
                        for (auto& p : ports) {
                            bool sel = cfg.ferrumCom && p == cfg.ferrumCom;
                            if (ImGui::Selectable(p.c_str(), sel)) {
                                strcpy(comSel, p.c_str());
                                cfg.ferrumCom = comSel;
                                // 即座に再接続
                                ferrum.Close();
                                if (ferrum.Open(cfg.ferrumCom)) {
                                    ferrum.Start(cfg.ferrumWindow);
                                    dbglog("[+] ferrum reopened %s\n", cfg.ferrumCom);
                                } else dbglog("[!] ferrum open failed %s\n", cfg.ferrumCom);
                            }
                        }
                        ImGui::EndCombo();
                    }
                }
                ImGui::SameLine();
            }
            ImGui::TextColored(ferrum.IsOpen() ? ImVec4(.3f,1.f,.4f,1.f)
                                               : ImVec4(.6f,.6f,.6f,1.f),
                               "ferrum:%s", ferrum.IsOpen() ? cfg.ferrumCom : "NONE");
            // 感度校正: km.moveのcount→degを実測。未校正だと送量誤差で振動する
            if (ImGui::Button("Calibrate sens (hands off mouse)"))
                cfg.calibReq = true;
            ImGui::SameLine();
            {
                float ys = g_yawScale.load(), ps = g_pitchScale.load();
                float ex = g_cpdEstX.load(), ey = g_cpdEstY.load();
                bool estOk = ex > 0.01f && ey > 0.01f;
                bool memOk = ys > 0.0001f && ys < 100.f;
                ImGui::TextColored(estOk || memOk || cfg.countsPerDegX > 0.01f
                                       ? ImVec4(.3f,1.f,.4f,1.f) : ImVec4(1.f,.7f,.3f,1.f),
                                   "est=%.2f/%.2f scale=%.3f/%.3f cpd=%.2f/%.2f",
                                   ex, ey, ys, ps, cfg.countsPerDegX, cfg.countsPerDegY);
            }
            ImGui::Checkbox("Show FOV", &cfg.espFov);
            ImGui::SameLine(); ImGui::Checkbox("Crosshair", &cfg.espCross);
            ImGui::EndTabItem();
        }
        // ==================== Trigger ====================
        if (ImGui::BeginTabItem("Trigger")) {
            ImGui::Checkbox("Enabled", &cfg.trigEnabled);
            ImGui::SeparatorText("Detection");
            ImGui::SliderFloat("Radius", &cfg.trigRadiusPx, 3.f, 40.f, "%.0f px");
            ImGui::SliderInt("Fire delay ms", &cfg.trigDelayMs, 0, 300);
            ImGui::SliderInt("Delay jitter ms", &cfg.trigJitterMs, 0, 200);
            ImGui::SeparatorText("Conditions");
            ImGui::Checkbox("Only while aiming", &cfg.trigOnlyAiming);
            ImGui::SameLine(); ImGui::Checkbox("Visible only", &cfg.trigVisOnly);
            ImGui::EndTabItem();
        }
        // ==================== Colors ====================
        if (ImGui::BeginTabItem("Colors")) {
            ImGui::SeparatorText("ESP");
            ImGui::ColorEdit4("Enemy visible", cfg.colVis);
            ImGui::ColorEdit4("Enemy hidden",  cfg.colHid);
            ImGui::ColorEdit4("Teammate",      cfg.colTeam);
            ImGui::ColorEdit4("Paper (2D)",    cfg.colPaper);
            ImGui::ColorEdit4("Skeleton",      cfg.colSkel);
            ImGui::ColorEdit4("FOV circle",    cfg.colFov);
            ImGui::SeparatorText("Menu");
            ImGui::ColorEdit4("Accent",        cfg.colAccent);
            ImGui::EndTabItem();
        }
        // ==================== Log ====================
        if (ImGui::BeginTabItem("Log")) {
            static char logBuf[16384] = {};
            static DWORD logT = 0;
            DWORD nowT = GetTickCount();
            if (nowT - logT > 1000) {
                logT = nowT;
                FILE* lf = fopen(dbglogPath().c_str(), "rb");
                if (lf) {
                    fseek(lf, 0, SEEK_END);
                    long sz = ftell(lf);
                    long off = sz > (long)sizeof(logBuf) - 1
                               ? sz - (long)sizeof(logBuf) + 1 : 0;
                    fseek(lf, off, SEEK_SET);
                    size_t n = fread(logBuf, 1, sizeof(logBuf) - 1, lf);
                    logBuf[n] = 0;
                    fclose(lf);
                }
            }
            ImGui::BeginChild("logview", { 0, 0 }, true);
            ImGui::TextUnformatted(logBuf[0] ? logBuf : "(no log yet)");
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        // ==================== Misc ====================
        if (ImGui::BeginTabItem("Misc")) {
            ImGui::Text("Fuser output monitor:");
            for (size_t i = 0; i < mons.size(); i++) {
                char lbl[64];
                snprintf(lbl, sizeof(lbl), "mon%zu %dx%d",
                         i, mons[i].right - mons[i].left,
                         mons[i].bottom - mons[i].top);
                if (ImGui::RadioButton(lbl, cfg.monitorIdx == (int)i))
                    cfg.monitorIdx = (int)i;
            }
            ImGui::Separator();
            ImGui::Checkbox("Fuser test pattern", &cfg.fuserTest);
            ImGui::TextDisabled("magenta bg + colored boxes = pipeline OK");
            ImGui::Separator();
            ImGui::Text("Game resolution (0=auto/same as monitor):");
            ImGui::SetNextItemWidth(90);
            ImGui::InputInt("W##g", &cfg.gameW);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90);
            ImGui::InputInt("H##g", &cfg.gameH);
            if (cfg.gameW < 0) cfg.gameW = 0;
            if (cfg.gameH < 0) cfg.gameH = 0;
            g.screenW = cfg.gameW > 0 ? cfg.gameW : monW;
            g.screenH = cfg.gameH > 0 ? cfg.gameH : monH;
            ImGui::TextDisabled("set to in-game render res (e.g. 1920x1080)");
            ImGui::SliderFloat("Cal X", &cfg.calX, 0.5f, 2.f, "%.3f");
            ImGui::SliderFloat("Cal Y", &cfg.calY, 0.5f, 2.f, "%.3f");
            ImGui::SliderFloat("Z offset cm", &cfg.zOff, -60.f, 60.f, "%.1f");
            ImGui::TextDisabled("box off-center? tweak until it hugs the player");
            ImGui::Separator();
            if (ImGui::Button("Save config")) SaveConfig("strinova_dma.cfg");
            ImGui::SameLine();
            if (ImGui::Button("Load config")) LoadConfig("strinova_dma.cfg");
            ImGui::Separator();
            ImGui::Text("ents: %d cand | shown: %d | team: %d",
                        g.lastCandCount, g.lastShownCount, g.view.myTeam);
            ImGui::Text("km: %s | dma: %s",
                        km.IsOpen() ? cfg.kmboxCom : "not connected",
                        g_attached ? "attached" : "waiting");
            ImGui::TextDisabled("Insert=menu | End=panic (all ESP off)");
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}
