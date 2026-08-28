#pragma once
// ============================================================
//  smartcrit.h — Smart 暴击辅助
//
//  不自动起跳、不改攻击包。只在已经处于下落状态时，
//  通过松 W 或短点 S 取消疾跑，让下一次攻击具备暴击条件。
// ============================================================
#include "common.h"
#include "jvm.h"

#include <windows.h>

void smartcrit_apply_settings(const SmartCritSettings& s);
void smartcrit_start(HWND gameHwnd);
void smartcrit_stop();

// 游戏渲染线程每帧调用。attackIntent 可以来自实体按键，也可以来自连点器保持模式。
void smartcrit_tick(const SmartCritSettings& cfg, const PlayerInfo& player,
                    const CombatStatus& combat, bool attackIntent,
                    bool guiOpen, bool menuOpen);

// HUD：0=关 1=待机 2=下落准备 3=已处理本次下落窗口
int smartcrit_hud_state();
bool smartcrit_enabled();

