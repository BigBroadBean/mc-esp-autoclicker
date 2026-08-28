#pragma once
// ============================================================
//  jumpreset.h — 不改包的 jump reset
//
//  速度包照常执行。在 Minecraft.tick 入口、travel 之前，
//  若本地玩家在地面且正在受伤，则 jumpFromGround。
// ============================================================
#include "common.h"
#include "jvm.h"

#include <windows.h>

void jumpreset_apply_settings(const JumpResetSettings& s);
void jumpreset_start(HWND gameHwnd);
void jumpreset_stop();

// 游戏渲染线程每帧：开关钩子、更新 HUD；真正的跳在 Minecraft.tick 里。
void jumpreset_tick(const JumpResetSettings& cfg, const PlayerInfo& player,
                    bool guiOpen, bool menuOpen);

// HUD：0=关 1=待机 2=等落地 3=重置中
int  jumpreset_hud_state();
bool jumpreset_enabled();
