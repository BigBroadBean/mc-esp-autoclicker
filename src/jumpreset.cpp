// ============================================================
//  jumpreset.cpp — 不改包的 jump reset
//
//  丢包 / 延迟速度包会让客户端和服务器位置对不上，服务器就会报
//  “数据包异常”。正确做法：速度包照常执行，在 Minecraft.tick
//  开头、travel 之前（此时 onGround 还是上一拍的），若正在受伤
//  就 jumpFromGround。空中被打时等落地且 hurtTime 仍 > 0 再跳。
// ============================================================
#include "jumpreset.h"

#include <atomic>
#include <cmath>
#include <mutex>

namespace {

std::mutex          g_settingsMutex;
JumpResetSettings   g_settings;
HWND                g_gameHwnd = nullptr;
std::atomic<bool>   g_enabled{false};
std::atomic<int>    g_hud{0};
bool                g_fallbackJumped = false;
int                 g_prevHurt = 0;
bool                g_prevHurtMarked = false;
bool                g_prevMotionValid = false;
double              g_prevVx = 0.0, g_prevVy = 0.0, g_prevVz = 0.0;
bool                g_episode = false;
bool                g_knockback = false;
DWORD               g_hitMs = 0;

void clamp_settings(JumpResetSettings& s) {
    if (s.delayMs < 0) s.delayMs = 0;
    if (s.delayMs > 150) s.delayMs = 150;
    if (s.holdMs < 0) s.holdMs = 0;
    if (s.holdMs > 200) s.holdMs = 200;
    if (s.maxWaitMs < 200) s.maxWaitMs = 200;
    if (s.maxWaitMs > 2500) s.maxWaitMs = 2500;
}

bool game_focused() {
    if (!g_gameHwnd || IsIconic(g_gameHwnd)) return false;
    HWND fg = GetForegroundWindow();
    if (fg == g_gameHwnd) return true;
    if (fg) {
        DWORD fgPid = 0, gamePid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        GetWindowThreadProcessId(g_gameHwnd, &gamePid);
        return fgPid == gamePid && gamePid != 0;
    }
    return false;
}

} // namespace

void jumpreset_apply_settings(const JumpResetSettings& s) {
    JumpResetSettings next = s;
    clamp_settings(next);
    {
        std::lock_guard<std::mutex> lk(g_settingsMutex);
        g_settings = next;
    }
    g_enabled.store(next.enabled, std::memory_order_release);
    // hot-reload 时不重置 episode，避免菜单/配置更新导致本次受击窗口丢失。
    jvm_jumpreset_set_delay_ms(next.delayMs);
    jvm_jumpreset_set_max_wait_ms(next.maxWaitMs);
    jvm_jumpreset_set_enabled(next.enabled);
    if (!next.enabled) g_hud.store(0, std::memory_order_release);
    else g_hud.store(1, std::memory_order_release);
}

bool jumpreset_enabled() {
    return g_enabled.load(std::memory_order_acquire);
}

int jumpreset_hud_state() {
    return g_hud.load(std::memory_order_acquire);
}

void jumpreset_start(HWND gameHwnd) {
    g_gameHwnd = gameHwnd;
    g_fallbackJumped = false;
    g_prevHurt = 0;
    g_prevHurtMarked = false;
    g_prevMotionValid = false;
    g_prevVx = g_prevVy = g_prevVz = 0.0;
    g_episode = false;
    g_knockback = false;
    g_hitMs = 0;
    esp_log("[kb] 反击退已就绪（不改包，tick 前 jump reset）");
}

void jumpreset_stop() {
    jvm_jumpreset_set_enabled(false);
    g_gameHwnd = nullptr;
    g_enabled.store(false, std::memory_order_release);
    g_hud.store(0, std::memory_order_release);
    g_episode = false;
    g_knockback = false;
    g_hitMs = 0;
    esp_log("[kb] 反击退已停止");
}

void jumpreset_tick(const JumpResetSettings& cfgInput, const PlayerInfo& player,
                    bool guiOpen, bool menuOpen) {
    JumpResetSettings cfg = cfgInput;
    clamp_settings(cfg);
    g_enabled.store(cfg.enabled, std::memory_order_release);
    jvm_jumpreset_set_delay_ms(cfg.delayMs);
    jvm_jumpreset_set_max_wait_ms(cfg.maxWaitMs);

    const bool unsafe = !player.ok || player.spectator || player.flying ||
                        player.inWater || player.passenger ||
                        (player.climbingValid && player.climbing);
    const bool pause = !cfg.enabled || guiOpen || menuOpen || !game_focused() || unsafe;
    jvm_jumpreset_set_enabled(!pause);

    if (cfg.enabled && player.ok)
        jvm_jumpreset_ensure_hook();

    if (pause) {
        g_hud.store(cfg.enabled ? 1 : 0, std::memory_order_release);
        g_fallbackJumped = false;
        g_episode = false;
        g_knockback = false;
        g_hitMs = 0;
        g_prevHurt = player.hurtTime;
        g_prevHurtMarked = player.hurtMarked;
        g_prevMotionValid = player.motionValid;
        g_prevVx = player.vx;
        g_prevVy = player.vy;
        g_prevVz = player.vz;
        return;
    }

    const DWORD now = GetTickCount();
    const bool hit = player.hurtTime > 0 || player.hurtMarked;
    const bool newHit = player.hurtTime > g_prevHurt ||
                        (player.hurtMarked && !g_prevHurtMarked);
    double dvh = 0.0;
    double dvy = 0.0;
    if (player.motionValid && g_prevMotionValid) {
        dvh = std::hypot(player.vx - g_prevVx, player.vz - g_prevVz);
        dvy = player.vy - g_prevVy;
    }
    const bool motionImpulse = player.motionValid && g_prevMotionValid &&
                               (dvh >= 0.10 || dvy >= 0.10);
    const bool likelyKnockback = player.hurtMarked || motionImpulse;
    if (newHit && likelyKnockback) {
        g_fallbackJumped = false;
        g_episode = true;
        g_knockback = true;
        g_hitMs = now;
    }
    if (!hit && !g_episode) g_fallbackJumped = false;
    g_prevHurt = player.hurtTime;
    g_prevHurtMarked = player.hurtMarked;
    g_prevMotionValid = player.motionValid;
    g_prevVx = player.vx;
    g_prevVy = player.vy;
    g_prevVz = player.vz;

    const int maxWait = cfg.maxWaitMs;
    if (g_episode && maxWait > 0 && (int)(now - g_hitMs) > maxWait) {
        g_episode = false;
        g_knockback = false;
        g_fallbackJumped = false;
    }

    if (!g_episode || !g_knockback)
        g_hud.store(1, std::memory_order_release);
    else if (!player.onGround)
        g_hud.store(2, std::memory_order_release);
    else
        g_hud.store(3, std::memory_order_release);

    // tick 钩子没装上时，SwapBuffers 里补一跳（会晚到下一拍，但绝不改包）。
    if (!jvm_jumpreset_hooked() && g_episode && g_knockback &&
        player.onGround && !g_fallbackJumped) {
        if (jvm_local_jump_from_ground())
            g_fallbackJumped = true;
    }

    if (g_fallbackJumped && !hit && player.onGround) {
        g_episode = false;
        g_knockback = false;
    }
}
