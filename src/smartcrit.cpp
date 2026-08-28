// ============================================================
//  smartcrit.cpp — Smart 暴击辅助
//
//  高版本暴击的关键不是再次起跳，而是攻击发生时不能处于疾跑状态。
//  本模块只在玩家已经下落、确实有攻击意图且准星存在可攻击目标时，
//  临时松开 W 或短点 S；落地/松开攻击后再恢复 W。
// ============================================================
#include "smartcrit.h"

#include <atomic>
#include <cmath>
#include <mutex>

namespace {

std::mutex        g_settingsMutex;
std::mutex        g_stateMutex;
SmartCritSettings g_settings;
HWND              g_gameHwnd = nullptr;
std::atomic<bool> g_enabled{false};
std::atomic<int>  g_hud{0};

bool  g_actionDone = false;
bool  g_wReleased = false;
bool  g_sPressed = false;
DWORD g_sReleaseAt = 0;
DWORD g_restoreAt = 0;
DWORD g_lastAction = 0;
DWORD g_knockbackUntil = 0;
int   g_prevHurt = 0;
bool  g_prevHurtMarked = false;
bool  g_prevMotionValid = false;
double g_prevVx = 0.0, g_prevVy = 0.0, g_prevVz = 0.0;
bool  g_wasAirborne = false;

void clamp_settings(SmartCritSettings& s) {
    if (s.toggleKey < 0 || s.toggleKey > 254) s.toggleKey = VK_F12;
    if (s.releaseMode < 0 || s.releaseMode >= SMART_CRIT_RELEASE_COUNT)
        s.releaseMode = SMART_CRIT_AUTO;
    if (s.cooldownMs < 100) s.cooldownMs = 100;
    if (s.cooldownMs > 1000) s.cooldownMs = 1000;
    if (s.restoreMs < 0) s.restoreMs = 0;
    if (s.restoreMs > 250) s.restoreMs = 250;
    if (s.knockbackWindowMs < 250) s.knockbackWindowMs = 250;
    if (s.knockbackWindowMs > 1500) s.knockbackWindowMs = 1500;
}

bool key_down(int vk) {
    return vk != 0 && (GetAsyncKeyState(vk) & 0x8000) != 0;
}

bool game_focused() {
    if (!g_gameHwnd || IsIconic(g_gameHwnd)) return false;
    HWND fg = GetForegroundWindow();
    if (fg == g_gameHwnd) return true;
    if (fg) {
        DWORD fgPid = 0, gamePid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        GetWindowThreadProcessId(g_gameHwnd, &gamePid);
        return fgPid != 0 && fgPid == gamePid;
    }
    return false;
}

LPARAM key_lparam(int vk, bool down) {
    UINT scan = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
    LPARAM lp = 1 | ((LPARAM)(scan & 0xFF) << 16);
    if (!down) lp |= ((LPARAM)1 << 30) | ((LPARAM)1 << 31);
    return lp;
}

bool post_key(int vk, bool down) {
    if (!g_gameHwnd || !IsWindow(g_gameHwnd)) return false;
    return PostMessageW(g_gameHwnd, down ? WM_KEYDOWN : WM_KEYUP,
                        (WPARAM)vk, key_lparam(vk, down)) != 0;
}

void release_s_if_needed() {
    if (!g_sPressed) return;
    post_key('S', false);
    g_sPressed = false;
    g_sReleaseAt = 0;
}

void restore_w_if_needed() {
    if (!g_wReleased) return;
    // 只在用户仍然真实按着 W 时恢复，避免替用户重新按下已经松开的键。
    if (game_focused() && key_down('W')) post_key('W', true);
    g_wReleased = false;
    g_restoreAt = 0;
}

void service_pending_keys(DWORD now, bool attackIntent, bool onGround,
                          bool forceRestore, int restoreMs) {
    if (forceRestore) {
        release_s_if_needed();
        restore_w_if_needed();
        return;
    }
    if (g_sPressed && (int)(now - g_sReleaseAt) >= 0)
        release_s_if_needed();

    if (!g_wReleased) return;
    if (onGround || !attackIntent) {
        if (g_restoreAt == 0)
            g_restoreAt = now + (DWORD)restoreMs;
        if (restoreMs == 0 || (int)(now - g_restoreAt) >= 0)
            restore_w_if_needed();
    } else {
        // 攻击意图持续且仍在空中时，保持非疾跑窗口，避免下一次攻击又恢复疾跑。
        g_restoreAt = 0;
    }
}

bool release_w() {
    if (!key_down('W')) return false;
    if (!post_key('W', false)) return false;
    g_wReleased = true;
    g_restoreAt = 0;
    return true;
}

bool tap_s() {
    if (key_down('S')) return true;   // 用户自己已经按住 S，已经满足取消疾跑
    if (!post_key('S', true)) return false;
    g_sPressed = true;
    g_sReleaseAt = GetTickCount() + 45;
    return true;
}

bool cancel_sprint(const SmartCritSettings& cfg, const PlayerInfo& player) {
    const bool wDown = key_down('W');
    const bool sprinting = player.sprintingValid ? player.sprinting : wDown;
    if (!sprinting && !wDown) return false;

    switch (cfg.releaseMode) {
    case SMART_CRIT_RELEASE_W:
        return release_w();
    case SMART_CRIT_TAP_S:
        return tap_s();
    case SMART_CRIT_AUTO:
    default:
        // S 优先：不夺取用户对 W 的所有权，避免恢复 W 时出现粘键。
        return wDown ? tap_s() : release_w();
    }
}

} // namespace

void smartcrit_apply_settings(const SmartCritSettings& s) {
    SmartCritSettings next = s;
    clamp_settings(next);
    std::lock_guard<std::mutex> stateLock(g_stateMutex);
    {
        std::lock_guard<std::mutex> lk(g_settingsMutex);
        g_settings = next;
    }
    g_enabled.store(next.enabled, std::memory_order_release);
    if (!next.enabled) {
        release_s_if_needed();
        restore_w_if_needed();
        g_actionDone = false;
        g_hud.store(0, std::memory_order_release);
    } else if (g_hud.load(std::memory_order_acquire) == 0) {
        g_hud.store(1, std::memory_order_release);
    }
}

bool smartcrit_enabled() {
    return g_enabled.load(std::memory_order_acquire);
}

int smartcrit_hud_state() {
    return g_hud.load(std::memory_order_acquire);
}

void smartcrit_start(HWND gameHwnd) {
    std::lock_guard<std::mutex> stateLock(g_stateMutex);
    g_gameHwnd = gameHwnd;
    g_actionDone = false;
    g_wReleased = false;
    g_sPressed = false;
    g_sReleaseAt = 0;
    g_restoreAt = 0;
    g_lastAction = 0;
    g_knockbackUntil = 0;
    g_prevHurt = 0;
    g_prevHurtMarked = false;
    g_prevMotionValid = false;
    g_prevVx = g_prevVy = g_prevVz = 0.0;
    g_wasAirborne = false;
    g_hud.store(g_enabled.load(std::memory_order_acquire) ? 1 : 0,
                std::memory_order_release);
    esp_log("[crit] Smart 暴击已就绪（只处理下落时的疾跑状态）");
}

void smartcrit_stop() {
    std::lock_guard<std::mutex> stateLock(g_stateMutex);
    release_s_if_needed();
    restore_w_if_needed();
    g_gameHwnd = nullptr;
    g_enabled.store(false, std::memory_order_release);
    g_hud.store(0, std::memory_order_release);
    g_actionDone = false;
    g_knockbackUntil = 0;
    g_prevMotionValid = false;
    g_wasAirborne = false;
    esp_log("[crit] Smart 暴击已停止");
}

void smartcrit_tick(const SmartCritSettings& cfgInput, const PlayerInfo& player,
                    const CombatStatus& combat, bool attackIntent,
                    bool guiOpen, bool menuOpen) {
    SmartCritSettings cfg = cfgInput;
    clamp_settings(cfg);
    std::lock_guard<std::mutex> stateLock(g_stateMutex);
    {
        std::lock_guard<std::mutex> lk(g_settingsMutex);
        g_settings = cfg;
    }
    g_enabled.store(cfg.enabled, std::memory_order_release);

    const DWORD now = GetTickCount();
    service_pending_keys(now, attackIntent, player.ok && player.onGround,
                         !player.ok || guiOpen || menuOpen || !game_focused(),
                         cfg.restoreMs);

    if (!cfg.enabled) {
        release_s_if_needed();
        restore_w_if_needed();
        g_actionDone = false;
        g_knockbackUntil = 0;
        g_prevHurt = player.hurtTime;
        g_prevHurtMarked = player.hurtMarked;
        g_prevMotionValid = player.motionValid;
        g_prevVx = player.vx;
        g_prevVy = player.vy;
        g_prevVz = player.vz;
        g_wasAirborne = false;
        g_hud.store(0, std::memory_order_release);
        return;
    }

    const bool hurtNow = player.hurtTime > 0 || player.hurtMarked;
    const bool newHurt = player.hurtTime > g_prevHurt ||
                         (player.hurtMarked && !g_prevHurtMarked);
    double dvh = 0.0;
    double dvy = 0.0;
    if (player.motionValid && g_prevMotionValid) {
        dvh = std::hypot(player.vx - g_prevVx, player.vz - g_prevVz);
        dvy = player.vy - g_prevVy;
    }
    const bool motionImpulse = player.motionValid && g_prevMotionValid &&
                               (dvh >= 0.10 || dvy >= 0.10);
    if (newHurt && (player.hurtMarked || motionImpulse)) {
        g_knockbackUntil = now + (DWORD)cfg.knockbackWindowMs;
        g_actionDone = false;
    }
    if (newHurt) g_actionDone = false;
    const bool landed = player.onGround && g_wasAirborne;
    if (landed) {
        g_actionDone = false;
        g_knockbackUntil = 0;
    }
    if (!attackIntent) g_actionDone = false;
    g_prevHurt = player.hurtTime;
    g_prevHurtMarked = player.hurtMarked;
    g_prevMotionValid = player.motionValid;
    g_prevVx = player.vx;
    g_prevVy = player.vy;
    g_prevVz = player.vz;
    if (!player.onGround) g_wasAirborne = true;

    const bool blocked = !player.ok || guiOpen || menuOpen || !game_focused() ||
                         player.onGround || player.inWater || player.passenger ||
                         player.spectator || player.flying ||
                         (player.climbingValid && player.climbing);
    if (blocked) {
        g_hud.store(1, std::memory_order_release);
        return;
    }

    const bool descending = player.fallDistanceValid
                                ? (player.fallDistance >= 0.02f &&
                                   (!player.motionValid || player.vy < -0.005))
                                : (player.motionValid && player.vy < -0.01);
    const bool knockbackWindow = g_knockbackUntil != 0 &&
                                 (int)(now - g_knockbackUntil) < 0;
    const bool knockbackOk = !cfg.afterKnockbackOnly || knockbackWindow;
    const bool targetOk = !cfg.requireTarget || (combat.ok && combat.canAttack);
    // Smart 暴击的目标是“攻击时取消疾跑”，不要求当前 W 正在按下；
    // 玩家可能在受击前已经进入疾跑，随后 W 已经被松开但客户端仍保留 sprint 状态。
    const bool sprinting = player.sprintingValid
                               ? player.sprinting
                               : key_down('W');

    if (!attackIntent || !descending || !knockbackOk || !targetOk ||
        !sprinting || g_actionDone) {
        g_hud.store((attackIntent && descending && knockbackOk && targetOk)
                        ? 2 : 1,
                    std::memory_order_release);
        return;
    }

    if (g_lastAction != 0 &&
        (int)(now - g_lastAction) < cfg.cooldownMs) {
        g_hud.store(2, std::memory_order_release);
        return;
    }

    if (cancel_sprint(cfg, player)) {
        g_actionDone = true;
        g_lastAction = now;
        g_hud.store(3, std::memory_order_release);
        esp_log("[crit] Smart 暴击动作 mode=%d target=%d fall=%.3f hurt=%d",
                cfg.releaseMode, combat.canAttack ? 1 : 0,
                player.fallDistance, player.hurtTime);
    } else {
        g_hud.store(2, std::memory_order_release);
    }
}
