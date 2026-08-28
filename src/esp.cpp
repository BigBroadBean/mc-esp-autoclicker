// ============================================================
//  esp.cpp — ESP + 内置连点器主循环
//   - 采集：在 SwapBuffers 钩子（游戏渲染线程）内用 GetEnv 复用 JNIEnv，
//     不新建线程、不 AttachCurrentThread，规避在线反作弊检测
//   - 连点器：独立伪装线程 PostMessage 到游戏窗口；Insert 呼出 GDI 菜单
//   - 自瞄：碰撞箱最小纠偏 + 相对速度预判 + 独立 250Hz 拟人化鼠标线程
// ============================================================
#include "common.h"
#include "math3d.h"
#include "jvm.h"
#include "overlay.h"
#include "glrender.h"
#include "clicker.h"
#include "aimbot.h"
#include "jumpreset.h"
#include "smartcrit.h"

#include <windowsx.h>   // GET_X_LPARAM / GET_Y_LPARAM / GET_WHEEL_DELTA_WPARAM

#include <thread>
#include <chrono>
#include <memory>
#include <mutex>
#include <atomic>
#include <unordered_map>
#include <cmath>
#include <cstdio>
#include <mmsystem.h>  // timeBeginPeriod / timeEndPeriod

static EspConfig  g_cfg;
static Overlay    g_overlay;
static std::mutex g_clickerCfgMutex;   // 菜单线程与连点热键回调共同写 clicker 配置
static std::atomic<bool> g_running{false};
static std::atomic<bool> g_espEnabled{true};
// ---- Insert 菜单（渲染线程写，游戏线程画）----
static std::atomic<bool> g_menuVisible{false};
static std::atomic<int>  g_menuCursor{0};
static std::atomic<int>  g_activeProfileAtomic{0};   // 供游戏线程无锁读取
static std::atomic<int>  g_espKeyAtomic{0};           // 供游戏线程无锁读取
static std::atomic<int>  g_profileKeyAtomic{VK_F8};   // 供游戏线程无锁读取

// ---- ESP 配置快照（渲染线程写，游戏线程只读）----
// 菜单新增 ESP 设置页后，g_cfg 的 ESP 字段会被渲染线程修改；
// 游戏线程（SwapBuffers 钩子）不再直接读 g_cfg，而是 atomic_load 本快照，
// 避免 bool/int 字段在 64 位字对齐外的数据竞争。
static std::shared_ptr<const EspConfig> g_espCfgSnapshot;

static void esp_cfg_publish() {
    std::shared_ptr<const EspConfig> p = std::make_shared<EspConfig>(g_cfg);
    std::atomic_store(&g_espCfgSnapshot, p);
}

static std::shared_ptr<const EspConfig> esp_cfg_get() {
    return std::atomic_load(&g_espCfgSnapshot);
}

// 氧化铜测绘板：菜单、Toast、HUD 共用同一套语义色。
// 深板岩底、铜锈描边、灯笼金强调；开关用胶囊，热键用芯片，选中行用指南针刻度。
struct UiTheme {
    uint32_t surface;
    uint32_t surfaceRaised;
    uint32_t surfaceSelected;
    uint32_t surfaceHover;
    uint32_t keyline;
    uint32_t keylineBright;
    uint32_t text;
    uint32_t textDim;
    uint32_t textMuted;
    uint32_t accent;
    uint32_t success;
    uint32_t warning;
    uint32_t danger;
    uint32_t track;
    uint32_t thumb;
};

static const UiTheme kUiTheme = {
    0x141612,  // surface        深板岩橄榄
    0x1C2018,  // surfaceRaised
    0x3A3220,  // surfaceSelected 灯笼金洗
    0x252A20,  // surfaceHover
    0x4A5844,  // keyline        铜锈
    0x7A9168,  // keylineBright
    0xEDE6D4,  // text           骨白
    0xA8A090,  // textDim
    0x6F6B5E,  // textMuted
    0xD4B06A,  // accent         灯笼金
    0x7BA86A,  // success        苔绿
    0xD4A04A,  // warning
    0xC45C48,  // danger         红石
    0x2A2E24,  // track
    0xF0D9A0   // thumb
};

// ---- 右下角悬浮提示（单条，最新覆盖）----
static std::mutex        g_toastMutex;
static std::wstring      g_toastText;
static uint32_t          g_toastColor = kUiTheme.accent;
static std::atomic<DWORD> g_toastStartMs{0};
static constexpr DWORD   kToastDurationMs = 2200;

static void show_toast(const wchar_t* text, uint32_t rgb) {
    if (!text || !*text) return;
    std::lock_guard<std::mutex> lock(g_toastMutex);
    g_toastText = text;
    g_toastColor = rgb;
    g_toastStartMs.store(GetTickCount(), std::memory_order_release);
}

static bool toast_active() {
    DWORD start = g_toastStartMs.load(std::memory_order_acquire);
    return start != 0 && (int)(GetTickCount() - start) < (int)kToastDurationMs;
}
static std::atomic<bool> g_menuCaptureKey{false};
static std::atomic<int>  g_menuCaptureTarget{0};
// 强制停止标记：dll_unload 置位，用于在“等待游戏窗口”等尚未进入主循环的阶段
// 也能让线程尽快退出，避免卸载时在已释放内存上继续运行导致崩溃。
static std::atomic<bool> g_stop{false};

// ---- 共享数据（SwapBuffers 钩子在游戏渲染线程写，渲染线程读） ----
static std::mutex               g_dataMutex;
static CamData                  g_cam;
// 游戏线程预投影好的屏幕坐标实体（本线程直接绘制，与游戏画面同帧同步）
static std::vector<ScreenBox>   g_boxes;
// 弹射物预测轨迹屏幕折线（游戏线程预投影，渲染线程直接画）
static std::vector<TrajectoryData> g_trajectories;
static HWND                     g_gameHwnd = nullptr;   // 游戏窗口（投影用屏幕尺寸）
// 覆盖层对象访问互斥：游戏渲染线程（SwapBuffers 钩子内直接绘制/呈现）与
// 渲染线程（定位/显示/隐藏窗口）并发访问同一个 Overlay，必须互斥，避免
// resize 重建 DIB 时游戏线程画到悬空 m_pixels。
static std::mutex               g_overlayLock;
// 覆盖层当前是否已显示并对齐（渲染线程维护，游戏线程据此决定是否绘制）。
static std::atomic<bool>        g_overlayVisible{false};

// ---- 帧间轻微平滑 ----
// 实体世界位置在游戏内以 20Hz tick 更新，虽经 partialTick 插值连续，但在 tick
// 边界速度会突变（折角），投影后表现为轻微跳变。这里对每个实体的世界位置做
// 帧率无关的指数平滑（时间常数 smoothMs），抹平 tick 边界折角，框更丝滑。
// 仅游戏渲染线程（esp_on_swap）访问，无需加锁。
struct SmoothState { double x, y, z; std::chrono::steady_clock::time_point t; bool init = false; };
static std::unordered_map<int, SmoothState> g_smooth;
static DWORD g_smoothPruneTick = 0;

static void smooth_entities(std::vector<EntityData>& ents, double tauMs) {
    if (tauMs < 0.5) tauMs = 0.5;   // 防御：避免除零/极大
    const double tau = tauMs / 1000.0;
    auto now = std::chrono::steady_clock::now();
    for (auto& e : ents) {
        auto& s = g_smooth[e.id];
        if (!s.init) { s = {e.ix, e.iy, e.iz, now, true}; continue; }
        double dt = std::chrono::duration<double>(now - s.t).count();
        if (dt < 0.0) dt = 0.0;
        double k = 1.0 - std::exp(-dt / tau);
        if (k > 1.0) k = 1.0; else if (k < 0.0) k = 0.0;   // 夹到 [0,1]
        s.x += (e.ix - s.x) * k;
        s.y += (e.iy - s.y) * k;
        s.z += (e.iz - s.z) * k;
        s.t = now;
        e.ix = s.x; e.iy = s.y; e.iz = s.z;
    }
    // 周期清理消失实体的平滑状态，避免内存无限增长
    DWORD nowT = GetTickCount();
    if (nowT - g_smoothPruneTick >= 10000) {
        g_smoothPruneTick = nowT;
        for (auto it = g_smooth.begin(); it != g_smooth.end();) {
            double age = std::chrono::duration<double>(now - it->second.t).count();
            if (age > 10.0) it = g_smooth.erase(it);
            else ++it;
        }
    }
}

// 查找 LWJGL 窗口
struct FindCtx { DWORD pid; HWND hwnd; };
static BOOL CALLBACK find_enum(HWND hw, LPARAM lp) {
    auto* ctx = (FindCtx*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    if (pid != ctx->pid) return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(hw, cls, 64);
    if (wcsstr(cls, L"GLFW") || wcsstr(cls, L"LWJGL")) {
        ctx->hwnd = hw;
        return FALSE;
    }
    return TRUE;
}
static HWND find_game_window() {
    FindCtx ctx{GetCurrentProcessId(), nullptr};
    EnumWindows(find_enum, (LPARAM)&ctx);
    return ctx.hwnd;
}

// ---- 预投影（游戏渲染线程内执行） ----
// 在 SwapBuffers 钩子里用【游戏画面同一帧】的相机 + 位置完成 3D→屏幕投影，
// 产出可直接绘制的屏幕线段（ScreenBox）。渲染线程只画，不再自己投影——
// 等价于 LiquidBounce 在游戏渲染管线里用同一数据绘制，box 与画面同步。
// 关键：位置直接用游戏【同一帧】的 partialTick 插值位置，不做速度外推——
// 覆盖层重绘紧随游戏帧（事件同步），两者同帧对齐，外推反而会在实体加减速时
// 预测不准造成瞬移/拖影。
static void project_entities(const CamData& cam, const std::vector<EntityData>& ents,
                             int w, int h, const EspConfig& cfg,
                             std::vector<ScreenBox>& out) {
    out.clear();
    float fov = cam.fov;
    if (fov <= 1.f) fov = (float)cfg.fov;   // fov 配置作为运行时 FOV 失效时的兜底值
    CamBasis cb;
    if (!cam_basis(cam.yaw, cam.pitch, fov, w, h, cb)) return;

    out.reserve(ents.size());
    for (const auto& e : ents) {
        if (e.dist > cfg.maxDistance) continue;
        if (!cfg.showPlayers && e.isPlayer) continue;
        if (!cfg.showMobs && e.isLiving && !e.isPlayer) continue;
        if (!cfg.showOthers && !e.isLiving && !e.isPlayer) continue;

        ScreenBox b;
        b.color = e.isPlayer ? cfg.colPlayer :
                  (e.isLiving ? cfg.colMob : cfg.colOther);

        float hw = (float)e.bbw * 0.5f;
        float hh = (float)e.bbh;
        // 位置：游戏同一帧插值位置（覆盖层紧随游戏帧重绘，无需外推）
        double x = e.ix;
        double y = e.iy;
        double z = e.iz;
        double corners[8][3] = {
            {x - hw, y,      z - hw}, {x + hw, y,      z - hw},
            {x + hw, y,      z + hw}, {x - hw, y,      z + hw},
            {x - hw, y + hh, z - hw}, {x + hw, y + hh, z - hw},
            {x + hw, y + hh, z + hw}, {x - hw, y + hh, z + hw},
        };

        float sx[8], sy[8];
        double camCz[8];
        bool valid[8];
        int validCount = 0;
        bool anyOnScreen = false;
        for (int j = 0; j < 8; ++j) {
            double cX, cY, cZ;
            cam_to_camspace(cb, cam.px, cam.py, cam.pz,
                            corners[j][0], corners[j][1], corners[j][2], cX, cY, cZ);
            camCz[j] = cZ;
            valid[j] = (cZ >= 0.01);
            if (valid[j]) {
                if (camspace_to_screen(cb, cX, cY, cZ, sx[j], sy[j])) {
                    validCount++;
                    if (sx[j] >= -w && sx[j] < w * 2 && sy[j] >= -h && sy[j] < h * 2)
                        anyOnScreen = true;
                }
            }
        }
        if (validCount == 0 || !anyOnScreen) continue;

        // 2D 极值（名字/填充定位；只取有效角点，杜绝后方残留坐标）
        float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
        for (int j = 0; j < 8; ++j)
            if (valid[j] && sx[j] >= 0 && sx[j] < w && sy[j] >= 0 && sy[j] < h) {
                minX = std::min(minX, sx[j]); minY = std::min(minY, sy[j]);
                maxX = std::max(maxX, sx[j]); maxY = std::max(maxY, sy[j]);
            }
        if (minX > maxX)
            for (int j = 0; j < 8; ++j)
                if (valid[j]) {
                    minX = std::min(minX, sx[j]); minY = std::min(minY, sy[j]);
                    maxX = std::max(maxX, sx[j]); maxY = std::max(maxY, sy[j]);
                }
        b.minX = minX; b.minY = minY; b.maxX = maxX; b.maxY = maxY;
        b.hasFill = cfg.filledBox;
        b.has2d   = cfg.box2d;   // 2D 屏幕矩形外框（此前配置存在但未实现）
        float cx = (minX + maxX) * 0.5f;

        // 3D 盒 12 条边：逐边近平面裁剪，生成屏幕线段（渲染线程直接画）
        if (cfg.box3d) {
            static const int edges[12][2] = {
                {0,1},{1,2},{2,3},{3,0}, {4,5},{5,6},{6,7},{7,4},
                {0,4},{1,5},{2,6},{3,7}
            };
            auto clipEdge = [&](int ai, int bi) {
                if (b.segCount >= 12) return;
                bool va = valid[ai], vb = valid[bi];
                if (!va && !vb) return;
                if (va && vb) {
                    b.segs[b.segCount++] = {sx[ai], sy[ai], sx[bi], sy[bi]};
                    return;
                }
                double t = (0.01 - camCz[ai]) / (camCz[bi] - camCz[ai]);
                if (t < 0.0) t = 0.0;
                if (t > 1.0) t = 1.0;
                int fi = va ? ai : bi, hi = va ? bi : ai;
                double clipX = corners[fi][0] + (corners[hi][0] - corners[fi][0]) * t;
                double clipY = corners[fi][1] + (corners[hi][1] - corners[fi][1]) * t;
                double clipZ = corners[fi][2] + (corners[hi][2] - corners[fi][2]) * t;
                double cX, cY, cZ;
                cam_to_camspace(cb, cam.px, cam.py, cam.pz, clipX, clipY, clipZ, cX, cY, cZ);
                float csx, csy;
                if (camspace_to_screen(cb, cX, cY, cZ, csx, csy))
                    b.segs[b.segCount++] = {sx[fi], sy[fi], csx, csy};
            };
            for (int j = 0; j < 12; ++j) clipEdge(edges[j][0], edges[j][1]);
        }

        // 名字
        if (cfg.nameTags && !e.name.empty()) {
            b.name = e.name;
            b.nameX = cx;
            b.nameY = minY - 18.f;
        }
        // tracer（屏幕底部到实体中腰）
        if (cfg.tracer) {
            float tx, ty;
            if (cam_project(cb, cam.px, cam.py, cam.pz, x, y + hh * 0.5, z, tx, ty)) {
                b.tx = tx; b.ty = ty;
                b.hasTracer = true;
            }
        }
        out.push_back(std::move(b));
    }
}

// ---- 共享：相机空间点 + 折线近平面裁剪 ----
struct CamPt { double cX, cY, cZ; bool valid; };

// 把 n 个相机空间点连成屏幕折线（逐段近平面裁剪），写入 td。
static void build_traj_segments(const CamBasis& cb, const CamPt* pts, int n,
                                TrajectoryData& td) {
    for (int i = 0; i < n - 1 && td.segCount < 64; ++i) {
        const CamPt& a = pts[i];
        const CamPt& b = pts[i + 1];
        bool va = a.valid, vb = b.valid;
        if (!va && !vb) continue;
        float s0x, s0y, s1x, s1y;
        if (va && vb) {
            if (!camspace_to_screen(cb, a.cX, a.cY, a.cZ, s0x, s0y)) continue;
            if (!camspace_to_screen(cb, b.cX, b.cY, b.cZ, s1x, s1y)) continue;
            td.segs[td.segCount++] = {s0x, s0y, s1x, s1y};
        } else {
            // 一端在近平面内、一端在后：线性插值出 camZ=0.01 的裁剪交点
            const CamPt& in  = va ? a : b;   // 在近平面内的端点
            const CamPt& out = va ? b : a;   // 在相机后方的端点
            double t = (0.01 - out.cZ) / (in.cZ - out.cZ);
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            double cX = out.cX + (in.cX - out.cX) * t;
            double cY = out.cY + (in.cY - out.cY) * t;
            double cZ = out.cZ + (in.cZ - out.cZ) * t;
            float ix, iy, i2x, i2y;
            if (!camspace_to_screen(cb, cX, cY, cZ, ix, iy)) continue;
            if (!camspace_to_screen(cb, in.cX, in.cY, in.cZ, i2x, i2y)) continue;
            td.segs[td.segCount++] = {i2x, i2y, ix, iy};
        }
    }
}

// 投影一个以 (cx,cy,cz) 为中心、半边长 h 的小 3D 立方体到屏幕（12 条边 + 6 个面），
// 写入 td.cube（边线）与 td.cubeFaces（50% 透明平面），用于弓预判落点/命中标记。
static void project_landing_cube(const CamBasis& cb, const CamData& cam,
                                 double cx, double cy, double cz, double h,
                                 TrajectoryData& td) {
    double corners[8][3] = {
        {cx - h, cy - h, cz - h}, {cx + h, cy - h, cz - h},
        {cx + h, cy - h, cz + h}, {cx - h, cy - h, cz + h},
        {cx - h, cy + h, cz - h}, {cx + h, cy + h, cz - h},
        {cx + h, cy + h, cz + h}, {cx - h, cy + h, cz + h},
    };
    CamPt pts[8];
    for (int j = 0; j < 8; ++j) {
        cam_to_camspace(cb, cam.px, cam.py, cam.pz,
                        corners[j][0], corners[j][1], corners[j][2],
                        pts[j].cX, pts[j].cY, pts[j].cZ);
        pts[j].valid = (pts[j].cZ >= 0.01);
    }
    static const int edges[12][2] = {
        {0,1},{1,2},{2,3},{3,0}, {4,5},{5,6},{6,7},{7,4},
        {0,4},{1,5},{2,6},{3,7}
    };
    td.cubeCount = 0;
    for (int k = 0; k < 12 && td.cubeCount < 12; ++k) {
        int ai = edges[k][0], bi = edges[k][1];
        const CamPt& a = pts[ai];
        const CamPt& b = pts[bi];
        bool va = a.valid, vb = b.valid;
        if (!va && !vb) continue;
        float sx0, sy0, sx1, sy1;
        if (va && vb) {
            if (!camspace_to_screen(cb, a.cX, a.cY, a.cZ, sx0, sy0)) continue;
            if (!camspace_to_screen(cb, b.cX, b.cY, b.cZ, sx1, sy1)) continue;
            td.cube[td.cubeCount++] = {sx0, sy0, sx1, sy1};
        } else {
            const CamPt& in = va ? a : b;
            const CamPt& out = va ? b : a;
            double t = (0.01 - out.cZ) / (in.cZ - out.cZ);
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            double cX = out.cX + (in.cX - out.cX) * t;
            double cY = out.cY + (in.cY - out.cY) * t;
            double cZ = out.cZ + (in.cZ - out.cZ) * t;
            float ix, iy, i2x, i2y;
            if (!camspace_to_screen(cb, cX, cY, cZ, ix, iy)) continue;
            if (!camspace_to_screen(cb, in.cX, in.cY, in.cZ, i2x, i2y)) continue;
            td.cube[td.cubeCount++] = {i2x, i2y, ix, iy};
        }
    }
    // 6 个面：底面/顶面/前/后/左/右。只有 4 角点都在相机前方才填入（平面填充）。
    static const int faces[6][4] = {
        {0,1,2,3},   // 底
        {4,5,6,7},   // 顶
        {0,1,5,4},   // 前
        {2,3,7,6},   // 后
        {0,3,7,4},   // 左
        {1,2,6,5},   // 右
    };
    td.cubeFacesCount = 0;
    for (int f = 0; f < 6 && td.cubeFacesCount < 6; ++f) {
        int a0 = faces[f][0], a1 = faces[f][1], a2 = faces[f][2], a3 = faces[f][3];
        if (!pts[a0].valid || !pts[a1].valid || !pts[a2].valid || !pts[a3].valid) continue;
        double wx[4] = {pts[a0].cX, pts[a1].cX, pts[a2].cX, pts[a3].cX};
        double wy[4] = {pts[a0].cY, pts[a1].cY, pts[a2].cY, pts[a3].cY};
        double wz[4] = {pts[a0].cZ, pts[a1].cZ, pts[a2].cZ, pts[a3].cZ};
        ScreenQuad& q = td.cubeFaces[td.cubeFacesCount];
        bool ok = true;
        for (int v = 0; v < 4; ++v)
            if (!camspace_to_screen(cb, wx[v], wy[v], wz[v], q.x[v], q.y[v])) { ok = false; break; }
        if (ok) ++td.cubeFacesCount;
    }
}

// ---- 弹道模拟（世界空间点序列） ----
// 用 MC 弹射物物理按 tick 步进：**先按当前速度移动，再施加 drag 衰减 + 重力**
// （与 AbstractArrow.tick / LiquidBounce 一致）。先前把 drag/重力放在移动前，
// 导致每 tick 走得更短、掉得更快，轨迹/末端偏低。返回生成的点数（含起点）；
// landIndex 输出“落点”下标（弹体回落到 groundY 高度）。
static int simulate_ballistic(double sx, double sy, double sz,
                              double vx, double vy, double vz,
                              double drag, double grav, int maxPoints, double groundY,
                              double* ox, double* oy, double* oz, int* landIndex) {
    double x = sx, y = sy, z = sz;
    ox[0] = x; oy[0] = y; oz[0] = z;
    int n = 1;
    int land = -1;
    for (int i = 1; i < maxPoints; ++i) {
        x += vx; y += vy; z += vz;          // 先按当前速度移动
        ox[i] = x; oy[i] = y; oz[i] = z;
        ++n;
        if (land < 0 && vy < 0 && y <= groundY) land = i;
        vx *= drag; vy *= drag; vz *= drag; // 再施加 drag 衰减
        vy -= grav;                          // 与重力
    }
    if (land < 0) land = n - 1;
    if (landIndex) *landIndex = land;
    return n;
}

// 线段 [p0,p1] 与 AABB [min,max] 相交检测（slab 法）。
// 返回是否相交，并输出进入参数 t(min∈[0,1]) 及交点坐标。
static bool seg_aabb(double p0x, double p0y, double p0z,
                     double p1x, double p1y, double p1z,
                     double minx, double miny, double minz,
                     double maxx, double maxy, double maxz,
                     double& tmin, double& ix, double& iy, double& iz) {
    const double eps = 1e-9;
    double dx = p1x - p0x, dy = p1y - p0y, dz = p1z - p0z;
    double t0 = 0.0, t1 = 1.0;
    auto slab = [&](double p0, double d, double mn, double ma) -> bool {
        if (std::fabs(d) < eps) return (p0 >= mn && p0 <= ma);
        double a = (mn - p0) / d, b = (ma - p0) / d;
        if (a > b) std::swap(a, b);
        t0 = std::max(t0, a);
        t1 = std::min(t1, b);
        return t0 <= t1;
    };
    if (!slab(p0x, dx, minx, maxx)) return false;
    if (!slab(p0y, dy, miny, maxy)) return false;
    if (!slab(p0z, dz, minz, maxz)) return false;
    tmin = t0;
    ix = p0x + t0 * dx; iy = p0y + t0 * dy; iz = p0z + t0 * dz;
    return true;
}

// ---- 弹射物轨迹预测（游戏渲染线程内执行） ----
// 对每个敌方的弹射物实体（排除本地玩家射出的），用其当前速度按游戏物理向前
// 步进预测，把每个预测点投影到屏幕，得到一条折线（已近平面裁剪）。
// 物理参数与 Minecraft 1.20.1 一致：
//   箭            : drag=0.99, gravity=0.05
//   雪球/末影珍珠 : drag=0.99, gravity=0.03
static void project_trajectories(const CamData& cam,
                                 const std::vector<EntityData>& ents,
                                 int w, int h, const EspConfig& cfg,
                                 std::vector<TrajectoryData>& out) {
    out.clear();
    if (!cfg.showTrajectory) return;
    CamBasis cb;
    if (!cam_basis(cam.yaw, cam.pitch, cam.fov > 1.f ? cam.fov : (float)cfg.fov, w, h, cb)) return;

    for (const auto& e : ents) {
        if (e.projType == PROJ_NONE) continue;
        if (e.ownProjectile) continue;   // 本地玩家射出的弹射物：轨迹由弓蓄力预判覆盖
        if (e.dist > cfg.maxDistance) continue;
        double drag = 0.99, grav;
        switch (e.projType) {
            case PROJ_ARROW: grav = 0.05; break;
            default:         grav = 0.03; break;   // 雪球/末影珍珠
        }
        double vx = e.vx, vy = e.vy, vz = e.vz;
        // 静止弹射物（落地/停住）不画轨迹
        if (vx * vx + vy * vy + vz * vz < 1e-6) continue;

        int ticks = cfg.trajectoryTicks;
        if (ticks < 5) ticks = 5;
        if (ticks > 63) ticks = 63;

        double o[3][64];
        simulate_ballistic(e.ix, e.iy, e.iz, vx, vy, vz, drag, grav, ticks + 1,
                           0.0, o[0], o[1], o[2], nullptr);

        CamPt pts[64];
        for (int i = 0; i <= ticks; ++i) {
            cam_to_camspace(cb, cam.px, cam.py, cam.pz, o[0][i], o[1][i], o[2][i],
                            pts[i].cX, pts[i].cY, pts[i].cZ);
            pts[i].valid = (pts[i].cZ >= 0.01);
        }

        TrajectoryData td;
        td.color = cfg.colTraj;
        build_traj_segments(cb, pts, ticks + 1, td);
        if (td.segCount > 0) out.push_back(std::move(td));
    }
}

// ---- 通用弓蓄力预判（给定射手位置/朝向/power，模拟轨迹+命中+落点方块）----
// 本地玩家与其他玩家共用。方向用射手自身朝向（本地玩家第一人称下=相机朝向，
// 其他玩家用其自身 yaw/pitch）。落点沿轨迹对生物/玩家做 AABB 命中——命中则
// 落点方块为红，否则为蓝（方块落点）。
static void project_bow_shot(const CamData& cam, const std::vector<EntityData>& ents,
                             int w, int h, const EspConfig& cfg,
                             std::vector<TrajectoryData>& out,
                             double sx, double sy, double sz,
                             double yaw, double pitch, float power, double groundY,
                             double shooterVX, double shooterVY, double shooterVZ,
                             bool shooterOnGround,
                             uint32_t lineColor, int shooterId) {
    if (!cfg.showTrajectory) return;
    // 弓蓄力 power：ticks/20 -> (p^2 + 2p)/3，封顶 1（与 ArrowItem 拉弓加成一致）
    power = (power * power + power * 2.0f) / 3.0f;
    if (power > 1.0f) power = 1.0f;
    if (power < 0.05f) return;   // 刚拉弓几乎无力，不画
    double speed = 3.0 * power;

    CamBasis cb;
    if (!cam_basis(cam.yaw, cam.pitch, cam.fov > 1.f ? cam.fov : (float)cfg.fov, w, h, cb)) return;

    // 方向 = 射手视线（本地玩家第一人称=相机；其他玩家用其自身朝向）
    double fx = mc_forward_x(yaw, pitch);
    double fy = mc_forward_y(pitch);
    double fz = mc_forward_z(yaw, pitch);
    // 初速 = 视线方向 * 箭速 + 射手当前动量。
    // MC 1.20.1 Projectile.m_37251_ / shootFromRotation 已核验：
    //   箭速方向先经 shoot() 设置，随后 add(shooter.deltaMovement)；
    //   水平动量【始终】继承，垂直动量【仅当射手不在地面】继承。
    // 这正是跳跃/下落时旧预测偏高/偏低的原因。
    double vx = fx * speed + shooterVX;
    double vy = fy * speed + (shooterOnGround ? 0.0 : shooterVY);
    double vz = fz * speed + shooterVZ;

    double o[3][64];
    int land = -1;
    int n = simulate_ballistic(sx, sy, sz, vx, vy, vz,
                               0.99, 0.05, 64, groundY, o[0], o[1], o[2], &land);

    // ---- 命中检测：沿轨迹逐段，先方块射线（level.clip），再无障碍下检测生物/玩家 AABB ----
    // 仿 LiquidBounce：逐段按顺序找第一个命中（方块优先），命中即停，后续不再画。
    int hitSeg = -1;
    bool entityHit = false;
    double hx = 0, hy = 0, hz = 0;
    for (int i = 0; i < n - 1; ++i) {
        // 方块命中（障碍物）：优先于实体
        double bx, by, bz;
        bool bhit = false;
        if (jvm_clip_block(o[0][i], o[1][i], o[2][i],
                           o[0][i + 1], o[1][i + 1], o[2][i + 1],
                           bx, by, bz, bhit) && bhit) {
            hitSeg = i; entityHit = false;
            hx = bx; hy = by; hz = bz;
            break;
        }
        // 实体命中（生物/玩家，self 已被采集过滤；并跳过发射者自己，
        // 否则其他玩家的轨迹第一段会与其自身 AABB 相交，落点被误判在开始端）
        bool entHitHere = false;
        for (const auto& e : ents) {
            if (e.id == shooterId) continue;
            if (!e.isLiving && !e.isPlayer) continue;
            double hw = e.bbw * 0.5, hh = e.bbh;
            double minx = e.ix - hw, miny = e.iy, minz = e.iz - hw;
            double maxx = e.ix + hw, maxy = e.iy + hh, maxz = e.iz + hw;
            double tmin, ix, iy, iz;
            if (seg_aabb(o[0][i], o[1][i], o[2][i],
                         o[0][i + 1], o[1][i + 1], o[2][i + 1],
                         minx, miny, minz, maxx, maxy, maxz, tmin, ix, iy, iz)) {
                hitSeg = i; entityHit = true;
                hx = ix; hy = iy; hz = iz;
                entHitHere = true;
                break;
            }
        }
        if (entHitHere) break;
    }

    // 落点：实体命中用命中点；方块命中用命中点；否则用模拟落点
    bool anyHit = (hitSeg >= 0);
    int endIdx = anyHit ? hitSeg : land;
    double lx0 = anyHit ? hx : o[0][land];
    double ly0 = anyHit ? hy : o[1][land];
    double lz0 = anyHit ? hz : o[2][land];

    // 轨迹折线：0..endIdx 模拟点 + 落点（命中交点或模拟落点）
    double path[3][64];
    int pc = 0;
    for (int i = 0; i <= endIdx && pc < 64; ++i) {
        path[0][pc] = o[0][i]; path[1][pc] = o[1][i]; path[2][pc] = o[2][i];
        ++pc;
    }
    if (anyHit && pc < 64) {
        path[0][pc] = lx0; path[1][pc] = ly0; path[2][pc] = lz0;
        ++pc;
    }

    CamPt pts[64];
    for (int i = 0; i < pc; ++i) {
        cam_to_camspace(cb, cam.px, cam.py, cam.pz, path[0][i], path[1][i], path[2][i],
                        pts[i].cX, pts[i].cY, pts[i].cZ);
        pts[i].valid = (pts[i].cZ >= 0.01);
    }

    TrajectoryData td;
    td.color = lineColor;
    build_traj_segments(cb, pts, pc, td);
    // 落点：3D 立方体（蓝=方块落点/障碍物，红=命中实体）
    if (pc > 0) {
        float lx, ly;
        if (camspace_to_screen(cb, pts[pc - 1].cX, pts[pc - 1].cY, pts[pc - 1].cZ, lx, ly)) {
            td.hasLanding = true;
            td.lx = lx; td.ly = ly;
            td.landColor = entityHit ? cfg.colLandHit : cfg.colLand;
            // 落点 3D 立方体：半边长 0.3（比 0.5 缩小 40%），中心抬高 0.35。
            // 6 个面渲染半透明平面（50%），详见 esp_draw_overlay。
            project_landing_cube(cb, cam, lx0, ly0 + 0.35, lz0, 0.3, td);
        }
    }
    if (td.segCount > 0 || td.hasLanding) out.push_back(std::move(td));
}

// ---- 本地玩家弓蓄力预判（第一人称：相机朝向即本地玩家朝向） ----
static void project_bow_predict(const CamData& cam, const PlayerInfo& lp,
                                const std::vector<EntityData>& ents,
                                int w, int h, const EspConfig& cfg,
                                std::vector<TrajectoryData>& out) {
    if (!lp.ok || !lp.chargingBow) return;
    // AbstractArrow 出生点 = (shooter.x, shooter.eyeY - 0.1, shooter.z)
    project_bow_shot(cam, ents, w, h, cfg, out,
                     lp.px, lp.py + lp.eyeHeight - 0.1, lp.pz,
                     cam.yaw, cam.pitch,
                     (float)lp.useTicks / 20.0f, lp.py,
                     lp.vx, lp.vy, lp.vz, lp.onGround,
                     cfg.colTraj, -1);
}

// ---- 其他玩家弓蓄力预判（渲染每个正在拉弓的玩家的抛物线） ----
static void project_other_bow_predicts(const CamData& cam,
                                       const std::vector<EntityData>& ents,
                                       int w, int h, const EspConfig& cfg,
                                       std::vector<TrajectoryData>& out) {
    if (!cfg.showTrajectory) return;
    for (const auto& e : ents) {
        if (!e.isPlayer || !e.chargingBow) continue;
        if (e.dist > cfg.maxDistance) continue;
        // 其他玩家眼睛高度用默认 1.62；出生点按 AbstractArrow 为 eyeY - 0.1；
        // groundY 用其脚底高度；线用红色（colTrajOther）区分本地玩家。
        project_bow_shot(cam, ents, w, h, cfg, out,
                         e.ix, e.iy + 1.62 - 0.1, e.iz,
                         e.yaw, e.pitch,
                         (float)e.useTicks / 20.0f, e.iy,
                         e.vx, e.vy, e.vz, e.onGround,
                         cfg.colTrajOther, e.id);
    }
}

// ============================================================
// Insert 菜单 v3：真正的窗口鼠标消息 + 功能分页 + 悬浮提示
//
//   鼠标：
//     WM_LBUTTONDOWN / WM_LBUTTONUP / WM_MOUSEMOVE / WM_MOUSEWHEEL
//     全部由 Overlay::WndProc 投递到本模块，不再用 GetAsyncKeyState 模拟鼠标。
//     左键点击行/标签页，拖拽滑块，滚轮选择行，点击面板外关闭。
//   键盘：
//     Insert 开/关，↑↓ 选择，←→ 调整，Tab 切页，Enter 切换/绑键。
//     Esc：关闭菜单；正在绑定热键时清空为未绑定并保存。
//
//   分页原则：子功能归入其服务的父功能。
//     连点页：总开关 / 左右键及其 CPS、预设 / 保持模式 / 连点热键
//     门控页：攻击门控及其热键 / 放置门控及其热键 / 光标门控 / 游戏内门控
//     高级页：随机 CPS / 拟人化 / CPS 上限 / 定时停止
//     ESP 页：开关 / 过滤 / 盒子 / 名字 / 射线 / 距离 / 轨迹
//     自瞄页：开关 / 触发模式 / 目标过滤 / 优先级 / 平滑 / 可视化
//     战斗页：反击退 / Smart 暴击（只在下落时处理疾跑）
//     系统页：配置方案 / 方案热键
// ============================================================

enum MenuPage { PAGE_CLICK = 0, PAGE_GATE, PAGE_ADV, PAGE_ESP, PAGE_AIM, PAGE_COMBAT, PAGE_SYS, PAGE_COUNT };
static const wchar_t* kPageNames[PAGE_COUNT] = { L"连点", L"门控", L"高级", L"ESP", L"自瞄", L"战斗", L"系统" };

enum MenuItem {
    MI_CLICKER = 0,
    MI_LEFT, MI_LEFT_CPS, MI_LEFT_PRESET,
    MI_RIGHT, MI_RIGHT_CPS, MI_RIGHT_PRESET,
    MI_KEEP, MI_HOTKEY,
    MI_ATTACK_GATE, MI_ATTACK_KEY,
    MI_PLACE_GATE, MI_PLACE_KEY,
    MI_CURSOR_GATE, MI_INGAME_GATE,
    MI_RANDOM, MI_RANDOM_RANGE,
    MI_HUMAN_MODE, MI_HUMAN_LEVEL,
    MI_CPS_MAX,
    MI_AUTOSTOP, MI_AUTOSTOP_SEC,
    MI_ESP, MI_ESP_KEY,
    MI_ESP_PLAYERS, MI_ESP_MOBS, MI_ESP_OTHERS,
    MI_ESP_BOX3D, MI_ESP_BOX2D, MI_ESP_FILL,
    MI_ESP_NAME, MI_ESP_TRACER,
    MI_ESP_LINE, MI_ESP_DIST,
    MI_ESP_TRAJ, MI_ESP_TRAJ_TICKS,
    MI_AIM, MI_AIM_MODE, MI_AIM_KEY, MI_AIM_TOGGLE_KEY,
    MI_AIM_PLAYERS, MI_AIM_MOBS, MI_AIM_OTHERS,
    MI_AIM_PRIORITY,
    MI_AIM_FOV, MI_AIM_DIST,
    MI_AIM_SMOOTH, MI_AIM_REACTION, MI_AIM_SENS, MI_AIM_PREDICT,
    MI_AIM_COOLDOWN,
    MI_AIM_TARGET2, MI_AIM_TARGET2_SMOOTH, MI_AIM_STABILITY,
    MI_AIM_ASSIST, MI_AIM_HEIGHT, MI_AIM_STICKY,
    MI_AIM_VISIBLE, MI_AIM_VISUAL,
    MI_KB, MI_KB_KEY, MI_KB_DELAY, MI_KB_HOLD, MI_KB_WAIT,
    MI_SC, MI_SC_KEY, MI_SC_MODE, MI_SC_TARGET, MI_SC_KB_ONLY,
    MI_SC_COOLDOWN, MI_SC_RESTORE, MI_SC_WINDOW,
    MI_PROFILE, MI_PROFILE_KEY,
    MI_COUNT
};

static constexpr int kMenuMaxRows = 23;
static const int kPageClickItems[kMenuMaxRows] = {
    MI_CLICKER, MI_LEFT, MI_LEFT_CPS, MI_LEFT_PRESET,
    MI_RIGHT, MI_RIGHT_CPS, MI_RIGHT_PRESET,
    MI_KEEP, MI_HOTKEY, -1, -1, -1, -1, -1,
    -1, -1,
    -1, -1,
    -1,
    -1, -1, -1, -1
};




static const int kPageGateItems[kMenuMaxRows] = {
    MI_ATTACK_GATE, MI_ATTACK_KEY, MI_PLACE_GATE, MI_PLACE_KEY,
    MI_CURSOR_GATE, MI_INGAME_GATE, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1,
    -1, -1,
    -1,
    -1, -1, -1, -1
};




static const int kPageAdvItems[kMenuMaxRows] = {
    MI_RANDOM, MI_RANDOM_RANGE, MI_HUMAN_MODE, MI_HUMAN_LEVEL,
    MI_CPS_MAX, MI_AUTOSTOP, MI_AUTOSTOP_SEC, -1, -1, -1, -1, -1, -1, -1,
    -1, -1,
    -1, -1,
    -1,
    -1, -1, -1, -1
};




static const int kPageEspItems[kMenuMaxRows] = {
    MI_ESP, MI_ESP_KEY,
    MI_ESP_PLAYERS, MI_ESP_MOBS, MI_ESP_OTHERS,
    MI_ESP_BOX3D, MI_ESP_BOX2D, MI_ESP_FILL,
    MI_ESP_NAME, MI_ESP_TRACER,
    MI_ESP_LINE, MI_ESP_DIST,
    MI_ESP_TRAJ, MI_ESP_TRAJ_TICKS,
    -1, -1,
    -1, -1,
    -1,
    -1, -1, -1, -1
};




static const int kPageAimItems[kMenuMaxRows] = {
    MI_AIM, MI_AIM_MODE, MI_AIM_KEY, MI_AIM_TOGGLE_KEY,
    MI_AIM_PLAYERS, MI_AIM_MOBS, MI_AIM_OTHERS,
    MI_AIM_PRIORITY,
    MI_AIM_FOV, MI_AIM_DIST,
    MI_AIM_SMOOTH, MI_AIM_ASSIST, MI_AIM_REACTION, MI_AIM_SENS,
    MI_AIM_PREDICT, MI_AIM_COOLDOWN,
    MI_AIM_HEIGHT, MI_AIM_TARGET2, MI_AIM_TARGET2_SMOOTH, MI_AIM_STABILITY,
    MI_AIM_STICKY, MI_AIM_VISIBLE, MI_AIM_VISUAL
};
static const int kPageCombatItems[kMenuMaxRows] = {
    MI_KB, MI_KB_KEY, MI_KB_DELAY, MI_KB_WAIT,
    MI_SC, MI_SC_KEY, MI_SC_MODE, MI_SC_TARGET, MI_SC_KB_ONLY,
    MI_SC_COOLDOWN, MI_SC_RESTORE, MI_SC_WINDOW,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
};
static const int kPageSysItems[kMenuMaxRows] = {
    MI_PROFILE, MI_PROFILE_KEY, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1,
    -1, -1,
    -1,
    -1, -1, -1, -1
};




static const int* kPageItems[PAGE_COUNT] = {
    kPageClickItems, kPageGateItems, kPageAdvItems, kPageEspItems, kPageAimItems, kPageCombatItems, kPageSysItems
};
static const int kPageRowCount[PAGE_COUNT] = { 9, 6, 7, 14, 23, 12, 2 };

struct MenuItemDef { const wchar_t* label; const wchar_t* tip; };
static const MenuItemDef kMenuItemDefs[MI_COUNT] = {
    { L"连点器",       L"连点器总开关：开启后按住左/右键连点，或打开保持模式自动连点。" },
    { L"左键连点",     L"是否对左键启用连点；CPS 与预设只作用于左键。" },
    { L"左键 CPS",     L"左键每秒点击次数，拖动滑块或按 ←→ 微调。" },
    { L"左键预设",     L"一键套用左键 CPS 预设：6/10/15/20/30/40。" },
    { L"右键连点",     L"是否对右键启用连点；CPS 与预设只作用于右键。" },
    { L"右键 CPS",     L"右键每秒点击次数，拖动滑块或按 ←→ 微调。" },
    { L"右键预设",     L"一键套用右键 CPS 预设：6/10/15/20/30/40。" },
    { L"保持模式",     L"开启后无需按住鼠标即可持续连点，再按连点热键停止。" },
    { L"连点热键",     L"启停连点器的快捷键。Enter 后按新键绑定，Esc 清空并保存。" },
    { L"仅可攻击时左键", L"开启后仅当准星目标是存活、可攻击的非自身生物时，左键才连点。" },
    { L"攻击门控热键", L"快速开关“仅可攻击时左键”。Enter 后按新键绑定，Esc 清空并保存。" },
    { L"仅持方块时右键", L"开启后仅当主手持有方块类物品（BlockItem）时，右键才连点。" },
    { L"放置门控热键", L"快速开关“仅持方块时右键”。Enter 后按新键绑定，Esc 清空并保存。" },
    { L"光标门控",     L"开启后系统光标可见（背包/聊天/菜单）时自动暂停左右键连点。" },
    { L"游戏内门控",   L"开启后仅当已进入世界（player 存在）时连点；主菜单/加载界面自动暂停。" },
    { L"随机 CPS",     L"在基础 CPS 上叠加 ±N 的随机波动，模拟真人点击。" },
    { L"随机范围",     L"随机 CPS 的波动幅度：±1 到 ±5 CPS。" },
    { L"拟人化节奏",   L"均匀 / 双击连招 / 呼吸波动 / 疲劳递减 四种点击节奏。" },
    { L"拟人化强度",   L"拟人化节奏的效果强度，1 最轻，5 最强。" },
    { L"CPS 上限",     L"所有 CPS 的最高允许值，防止误设过快。" },
    { L"定时停止",     L"连点器开启 N 秒后自动停止。" },
    { L"停止秒数",     L"定时自动停止的秒数，1..3600。" },
    { L"ESP",          L"开关 ESP 绘制：盒子 / 名字 / 轨迹等。默认关闭。" },
    { L"ESP 快捷键",   L"直接开关 ESP 的热键。Enter 后按新键绑定，Esc 清空并保存。" },
    { L"显示玩家",     L"是否绘制玩家实体。" },
    { L"显示生物",     L"是否绘制怪物/动物等生物实体。" },
    { L"显示其他",     L"是否绘制掉落物、弹射物等非生物实体。" },
    { L"3D 盒子",      L"穿墙 3D 立体包围盒，贴合实体碰撞箱。" },
    { L"2D 矩形框",    L"屏幕 2D 矩形外框（此前配置存在但未实现，现已生效）。" },
    { L"半透明填充",   L"在 2D 极值范围内填充半透明颜色。" },
    { L"名字标签",     L"在盒子上方显示玩家名/实体类型名。" },
    { L"射线",         L"从屏幕底部中心向实体中腰画一条线。" },
    { L"线宽",         L"盒子/轨迹线条宽度：1..5。" },
    { L"最大距离",     L"只绘制此距离内的实体，10..500 格。" },
    { L"弹射物轨迹",   L"预测箭/雪球/末影珍珠飞行轨迹与弓蓄力抛物线。" },
    { L"轨迹 tick",    L"弹射物轨迹预测长度，5..63 tick（20 tick = 1 秒）。" },
    { L"自瞄",         L"自瞄总开关。未进盒时只把准星拉到碰撞箱最近可达点，进盒后再过渡到第二落点。" },
    { L"触发模式",     L"按住左键 / 按住右键 / 按住自瞄键 / 自瞄键切换 / 始终瞄准。" },
    { L"自瞄键",       L"按住或切换自瞄的快捷键。Enter 后按新键绑定，Esc 清空并保存。" },
    { L"自瞄开关热键", L"游戏内直接开/关自瞄总开关的快捷键。Enter 后按新键绑定，Esc 清空并保存。" },
    { L"目标玩家",     L"是否把玩家纳入自瞄目标。" },
    { L"目标生物",     L"是否把怪物/动物等生物纳入自瞄目标。" },
    { L"目标其他",     L"是否把其他实体纳入自瞄目标（弹射物永远排除）。" },
    { L"优先目标",     L"准星最近：离碰撞箱角距最小；距离最近；血量最低。同等时优先更近的目标。" },
    { L"视野范围",     L"碰撞箱任意部位进入此全角即算获取，10..180 度；当前目标另有约 1.18x 释放 FOV。" },
    { L"最大距离",     L"只瞄准此距离内的目标，5..200 格。" },
    { L"平滑度",       L"加减速与收敛：1 最快，10 最柔。大误差快跟、小误差轻吸，偏航略先行。" },
    { L"反应延迟",     L"获取/切换新目标后缓入发力，不是硬停；同一目标不重复等待，0..300 毫秒。" },
    { L"速度微调",     L"游戏真实鼠标灵敏度已自动读取；此项只微调自瞄速度，1.00 为推荐基准。" },
    { L"预判 tick",    L"按自身与目标的相对速度外推 0..20 tick；近战关闭。下落可带竖直，跳跃不抬准星。" },
    { L"切换冷却",     L"锁定新目标后此时间内不切换目标，0..2000 毫秒。" },
    { L"第二目标",     L"准星进入碰撞箱后的落点：自身视平线 / 进盒高度 / 保持进盒点 / 自定义高度中心。" },
    { L"二段平滑",     L"从真实进盒点过渡到第二落点的时间，1 快 10 柔；出盒后重新建立进盒点。" },
    { L"稳定度",       L"先收敛到约 1px/半个最小鼠标计数，再允许目标在此半径内轻微移动而停手，0..30px。" },
    { L"辅助强度",     L"控制纠偏比例：0 只选目标不动鼠标，6 推荐磁吸，10 强纠；进盒后自动降权。" },
    { L"瞄准高度",     L"碰撞箱底部向上的落点百分比，45 腿 / 62 胸口 / 80 头。未进盒时作为高度条带。" },
    { L"黏锁",         L"当前目标需要明显更差才切换；短暂越出释放 FOV 或被墙挡住时保留目标但停手。" },
    { L"视线检测",     L"开启后只获取可见目标；当前目标被墙挡住有短宽限，但宽限内绝不穿墙移动。" },
    { L"自瞄显示",     L"0=不显示 1=目标点 2=目标点+瞄准线 3=再显示 FOV 圈。" },
    { L"反击退",       L"不改、不丢速度包。被打时若在地面，在本 tick travel 之前 jump reset；空中则在等待窗口内落地后再跳。" },
    { L"反击退热键",   L"游戏内直接开/关反击退。Enter 后按新键绑定，Esc 清空并保存。" },
    { L"起跳延迟",     L"受击 episode 开始后再等这么久才跳。建议 0（当 tick）。0..150 毫秒。" },
    { L"放包后再跳",   L"兼容旧配置项，当前不使用；保持 0 即可。" },
    { L"落地等待",     L"受击后如果已经飞起，最多等待此时间落地再做 jump reset；超时放弃，200..2500 毫秒。" },
    { L"Smart 暴击",   L"不自动跳起。只在下落、存在攻击意图且需要时松 W 或点 S，取消疾跑后让下一次攻击尝试暴击。" },
    { L"暴击热键",     L"游戏内直接开/关 Smart 暴击。Enter 后按新键绑定，Esc 清空并保存。默认 F12。" },
    { L"暴击方式",     L"自动：有 W 时优先点 S，避免夺取 W 的控制权；没有 W 时再松 W。也可强制选择。" },
    { L"仅有目标",     L"开启后仅当准星命中存活且可攻击目标时才处理移动输入，避免无目标松 W。" },
    { L"仅受击下落",   L"开启后只处理 hurtTime/hurtMarked 仍在窗口内的受击下落；关闭后普通跳跃下落也可辅助。" },
    { L"动作冷却",     L"两次 Smart 暴击移动动作之间的最小间隔，100..1000 毫秒。" },
    { L"恢复 W",       L"松开攻击后恢复 W 前的缓冲时间；落地时也会恢复，0..250 毫秒。" },
    { L"击飞窗口",     L"hurtTime 结束后仍保留的击飞识别窗口，用于玩家下落时及时卡暴击，250..1500 毫秒。" },
    { L"配置方案",     L"切换整套连点参数方案，4 套方案独立保存。" },
    { L"方案热键",     L"游戏内按此键循环切换 4 套连点方案。Enter 后按新键绑定，Esc 清空并保存。" },
};

static const wchar_t* kHumanNames[4] = { L"均匀", L"双击连招", L"呼吸波动", L"疲劳递减" };
static const wchar_t* kAimModeNames[AIM_TRIGGER_COUNT] = {
    L"按住左键", L"按住右键", L"按住自瞄键", L"自瞄键切换", L"始终瞄准"
};
static const wchar_t* kAimPriorityNames[3] = { L"准星最近", L"距离最近", L"血量最低" };
static const wchar_t* kAimTarget2Names[AIM_SECOND_COUNT] = { L"视平线中心", L"进盒高度中心", L"保持进盒点", L"自定义高度中心" };
static const wchar_t* kAimVisualNames[4] = { L"关闭", L"目标点", L"点+线", L"全部" };
static const wchar_t* kSmartCritModeNames[SMART_CRIT_RELEASE_COUNT] = { L"自动", L"松 W", L"点 S" };

// ---- 菜单缓存与状态 ----
struct MenuCache {
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    bool valid = false;
};
static MenuCache         g_menuCache;          // 只由游戏渲染线程访问
static std::atomic<bool> g_menuDirty{true};
static std::atomic<int>  g_menuPage{0};
static std::atomic<int>  g_menuHover{-1};      // 当前页内行号
static std::atomic<int>  g_menuDrag{-1};       // 当前页内行号
static std::atomic<DWORD> g_menuHoverStartMs{0};
static DWORD             g_menuLastRenderMs = 0;

// ---- 右下角状态栏（HUD）离屏缓存 ----
// 状态栏常态化：进入游戏后常驻显示；菜单打开时由菜单页脚代替。
// 内容不变时只 memcpy 缓存区域并跳过 present，状态变化时才整帧清屏重画。
struct StatusBarCache {
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    uint64_t sig = 0;
    bool valid = false;
};
static StatusBarCache g_statusBarCache;   // 只由游戏渲染线程访问

static constexpr int kMenuRowH = 20;
static constexpr int kMenuHeaderH = 30;
static constexpr int kMenuTabH = 24;
static constexpr int kMenuTipH = 42;
static constexpr int kMenuFooterH = 24;
static constexpr int kMenuRadius = 8;

static int menu_page_rows() {
    int page = g_menuPage.load(std::memory_order_relaxed);
    if (page < 0 || page >= PAGE_COUNT) page = 0;
    return kPageRowCount[page];
}

static int menu_panel_height() {
    return kMenuHeaderH + kMenuTabH + menu_page_rows() * kMenuRowH + kMenuTipH + kMenuFooterH;
}

static void menu_panel_rect(int w, int h, int& px, int& py, int& pw, int& ph) {
    pw = (std::min)(456, w - 16);
    if (pw < 280) pw = (std::max)(240, w - 16);
    ph = menu_panel_height();
    px = w - pw - 12;
    if (px < 8) px = 8;
    py = h - ph - 10;
    if (py < 8) py = 8;
}

static void menu_tab_rect_local(int panelW, int page, int& x0, int& x1) {
    int tw = (panelW - 16) / PAGE_COUNT;
    x0 = 8 + page * tw;
    x1 = x0 + tw;
}

static int menu_hit_tab(int panelW, int x) {
    for (int i = 0; i < PAGE_COUNT; ++i) {
        int x0 = 0, x1 = 0;
        menu_tab_rect_local(panelW, i, x0, x1);
        if (x >= x0 && x < x1) return i;
    }
    return -1;
}

static int menu_hit_row_abs(int py, int y) {
    int rel = y - (py + kMenuHeaderH + kMenuTabH);
    if (rel < 0) return -1;
    int row = rel / kMenuRowH;
    if (row < 0 || row >= menu_page_rows()) return -1;
    return row;
}

static int menu_item_for_row(int row) {
    int page = g_menuPage.load(std::memory_order_relaxed);
    if (row < 0 || row >= kPageRowCount[page]) return -1;
    return kPageItems[page][row];
}

static bool menu_is_slider(int item) {
    return item == MI_LEFT_CPS || item == MI_RIGHT_CPS || item == MI_RANDOM_RANGE ||
           item == MI_HUMAN_LEVEL || item == MI_CPS_MAX || item == MI_AUTOSTOP_SEC ||
           item == MI_ESP_LINE || item == MI_ESP_DIST || item == MI_ESP_TRAJ_TICKS ||
           item == MI_AIM_FOV || item == MI_AIM_DIST ||
           item == MI_AIM_SMOOTH || item == MI_AIM_REACTION ||
           item == MI_AIM_SENS || item == MI_AIM_PREDICT ||
           item == MI_AIM_COOLDOWN || item == MI_AIM_TARGET2_SMOOTH ||
           item == MI_AIM_STABILITY || item == MI_AIM_ASSIST ||
           item == MI_AIM_HEIGHT ||
           item == MI_KB_DELAY || item == MI_KB_HOLD || item == MI_KB_WAIT ||
           item == MI_SC_COOLDOWN || item == MI_SC_RESTORE || item == MI_SC_WINDOW;
}

static bool menu_is_hotkey(int item) {
    return item == MI_HOTKEY || item == MI_ATTACK_KEY || item == MI_PLACE_KEY ||
           item == MI_ESP_KEY || item == MI_PROFILE_KEY ||
           item == MI_AIM_KEY || item == MI_AIM_TOGGLE_KEY || item == MI_KB_KEY ||
           item == MI_SC_KEY;
}

static bool menu_is_toggle(int item) {
    return item == MI_CLICKER || item == MI_LEFT || item == MI_RIGHT || item == MI_KEEP ||
           item == MI_ATTACK_GATE || item == MI_PLACE_GATE ||
           item == MI_CURSOR_GATE || item == MI_INGAME_GATE ||
           item == MI_RANDOM || item == MI_AUTOSTOP ||
           item == MI_ESP || item == MI_ESP_PLAYERS || item == MI_ESP_MOBS ||
           item == MI_ESP_OTHERS || item == MI_ESP_BOX3D || item == MI_ESP_BOX2D ||
           item == MI_ESP_FILL || item == MI_ESP_NAME || item == MI_ESP_TRACER ||
           item == MI_ESP_TRAJ || item == MI_AIM || item == MI_AIM_PLAYERS ||
           item == MI_AIM_MOBS || item == MI_AIM_OTHERS || item == MI_AIM_STICKY ||
           item == MI_AIM_VISIBLE || item == MI_KB || item == MI_SC ||
           item == MI_SC_TARGET || item == MI_SC_KB_ONLY;
}

static bool menu_row_has_rule(int page, int row) {
    switch (page) {
    case PAGE_CLICK: return row == 1 || row == 4 || row == 7;
    case PAGE_GATE:  return row == 2 || row == 4;
    case PAGE_ADV:   return row == 2 || row == 4;
    case PAGE_ESP:   return row == 2 || row == 5 || row == 10 || row == 12;
    case PAGE_AIM:    return row == 4 || row == 8 || row == 10 || row == 16 || row == 20;
    case PAGE_COMBAT: return row == 2 || row == 4;
    default:         return false;
    }
}

static void menu_slider_rect_local(int panelW, int row, int& x0, int& x1) {
    (void)row;
    x0 = 132;
    x1 = panelW - 62;
    if (x1 < x0 + 24) x1 = x0 + 24;
}

static float clamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }

static float menu_slider_norm(int item, const EspConfig& cfg) {
    const ClickerSettings& cl = cfg.clicker;
    switch (item) {
    case MI_LEFT_CPS: { int max10 = cl.cpsMax * 10; return clamp01((float)(cl.cpsLeft10 - 5) / (float)(max10 - 5)); }
    case MI_RIGHT_CPS: { int max10 = cl.cpsMax * 10; return clamp01((float)(cl.cpsRight10 - 5) / (float)(max10 - 5)); }
    case MI_RANDOM_RANGE: return clamp01((float)(cl.randomRange - 1) / 4.0f);
    case MI_HUMAN_LEVEL:  return clamp01((float)(cl.humanizeLevel - 1) / 4.0f);
    case MI_CPS_MAX:      return clamp01((float)(cl.cpsMax - 20) / 480.0f);
    case MI_AUTOSTOP_SEC: return clamp01((float)((std::log((double)cl.autoStopSeconds) - std::log(1.0)) /
                                                (std::log(3600.0) - std::log(1.0))));
    case MI_ESP_LINE:     return clamp01((float)(cfg.lineWidth - 1) / 4.0f);
    case MI_ESP_DIST:     { float d = (float)cfg.maxDistance; if (d < 10.f) d = 10.f; if (d > 500.f) d = 500.f; return (d - 10.f) / 490.f; }
    case MI_ESP_TRAJ_TICKS: return clamp01((float)(cfg.trajectoryTicks - 5) / 58.0f);
    case MI_AIM_FOV:      return clamp01((cfg.aim.fov - 10.f) / 170.f);
    case MI_AIM_DIST:     { float d = (float)cfg.aim.maxDistance; if (d < 5.f) d = 5.f; if (d > 200.f) d = 200.f; return (d - 5.f) / 195.f; }
    case MI_AIM_SMOOTH:   return clamp01((float)(cfg.aim.smooth - 1) / 9.0f);
    case MI_AIM_REACTION: return clamp01((float)cfg.aim.reactionMs / 300.0f);
    case MI_AIM_SENS:     return clamp01((cfg.aim.mouseSensitivity - 0.5f) / 1.5f);
    case MI_AIM_PREDICT:  return clamp01((float)cfg.aim.predictionTicks / 20.0f);
    case MI_AIM_COOLDOWN: return clamp01((float)cfg.aim.switchCooldownMs / 2000.0f);
    case MI_AIM_TARGET2_SMOOTH: return clamp01((float)(cfg.aim.secondSmooth - 1) / 9.0f);
    case MI_AIM_STABILITY: return clamp01((float)cfg.aim.stability / 30.0f);
    case MI_AIM_ASSIST:    return clamp01((float)cfg.aim.assist / 10.0f);
    case MI_AIM_HEIGHT:    return clamp01((float)(cfg.aim.aimHeight - 45) / 35.0f);
    case MI_KB_DELAY:      return clamp01((float)cfg.jumpReset.delayMs / 150.0f);
    case MI_KB_HOLD:       return clamp01((float)cfg.jumpReset.holdMs / 200.0f);
    case MI_KB_WAIT:       return clamp01((float)(cfg.jumpReset.maxWaitMs - 200) / 2300.0f);
    case MI_SC_COOLDOWN:   return clamp01((float)(cfg.smartCrit.cooldownMs - 100) / 900.0f);
    case MI_SC_RESTORE:    return clamp01((float)cfg.smartCrit.restoreMs / 250.0f);
    case MI_SC_WINDOW:     return clamp01((float)(cfg.smartCrit.knockbackWindowMs - 250) / 1250.0f);
    default: return 0.0f;
    }
}

static void menu_slider_apply(int item, float t, EspConfig& cfg) {
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    ClickerSettings& cl = cfg.clicker;
    switch (item) {
    case MI_LEFT_CPS: { int max10 = cl.cpsMax * 10; cl.cpsLeft10 = 5 + (int)(t * (max10 - 5) + 0.5f); if (cl.cpsLeft10 > max10) cl.cpsLeft10 = max10; break; }
    case MI_RIGHT_CPS: { int max10 = cl.cpsMax * 10; cl.cpsRight10 = 5 + (int)(t * (max10 - 5) + 0.5f); if (cl.cpsRight10 > max10) cl.cpsRight10 = max10; break; }
    case MI_RANDOM_RANGE: cl.randomRange = 1 + (int)(t * 4.0f + 0.5f); break;
    case MI_HUMAN_LEVEL: cl.humanizeLevel = 1 + (int)(t * 4.0f + 0.5f); break;
    case MI_CPS_MAX: { int v = 20 + (int)(t * 480.0f + 0.5f); if (v > 500) v = 500; cl.cpsMax = v; int max10 = v * 10; if (cl.cpsLeft10 > max10) cl.cpsLeft10 = max10; if (cl.cpsRight10 > max10) cl.cpsRight10 = max10; break; }
    case MI_AUTOSTOP_SEC: cl.autoStopSeconds = (int)(std::exp(std::log(1.0) + t * (std::log(3600.0) - std::log(1.0))) + 0.5); if (cl.autoStopSeconds < 1) cl.autoStopSeconds = 1; if (cl.autoStopSeconds > 3600) cl.autoStopSeconds = 3600; break;
    case MI_ESP_LINE: { int v = 1 + (int)(t * 4.0f + 0.5f); if (v < 1) v = 1; if (v > 5) v = 5; cfg.lineWidth = v; break; }
    case MI_ESP_DIST: { int v = 10 + (int)(t * 490.0f + 0.5f); if (v < 10) v = 10; if (v > 500) v = 500; cfg.maxDistance = v; break; }
    case MI_ESP_TRAJ_TICKS: { int v = 5 + (int)(t * 58.0f + 0.5f); if (v < 5) v = 5; if (v > 63) v = 63; cfg.trajectoryTicks = v; break; }
    case MI_AIM_FOV: { int v = 10 + (int)(t * 170.0f + 0.5f); if (v < 10) v = 10; if (v > 180) v = 180; cfg.aim.fov = (float)v; break; }
    case MI_AIM_DIST: { int v = 5 + (int)(t * 195.0f + 0.5f); if (v < 5) v = 5; if (v > 200) v = 200; cfg.aim.maxDistance = v; break; }
    case MI_AIM_SMOOTH: { int v = 1 + (int)(t * 9.0f + 0.5f); if (v < 1) v = 1; if (v > 10) v = 10; cfg.aim.smooth = v; break; }
    case MI_AIM_REACTION: { int v = (int)(t * 300.0f + 0.5f); if (v < 0) v = 0; if (v > 300) v = 300; cfg.aim.reactionMs = v; break; }
    case MI_AIM_SENS: { float v = 0.5f + t * 1.5f; if (v < 0.5f) v = 0.5f; if (v > 2.0f) v = 2.0f; cfg.aim.mouseSensitivity = v; break; }
    case MI_AIM_PREDICT: { int v = (int)(t * 20.0f + 0.5f); if (v < 0) v = 0; if (v > 20) v = 20; cfg.aim.predictionTicks = v; break; }
    case MI_AIM_COOLDOWN: { int v = (int)(t * 2000.0f + 0.5f); if (v < 0) v = 0; if (v > 2000) v = 2000; cfg.aim.switchCooldownMs = v; break; }
    case MI_AIM_TARGET2_SMOOTH: { int v = 1 + (int)(t * 9.0f + 0.5f); if (v < 1) v = 1; if (v > 10) v = 10; cfg.aim.secondSmooth = v; break; }
    case MI_AIM_STABILITY: { int v = (int)(t * 30.0f + 0.5f); if (v < 0) v = 0; if (v > 30) v = 30; cfg.aim.stability = v; break; }
    case MI_AIM_ASSIST: { int v = (int)(t * 10.0f + 0.5f); if (v < 0) v = 0; if (v > 10) v = 10; cfg.aim.assist = v; break; }
    case MI_AIM_HEIGHT: { int v = 45 + (int)(t * 35.0f + 0.5f); if (v < 45) v = 45; if (v > 80) v = 80; cfg.aim.aimHeight = v; break; }
    case MI_KB_DELAY: { int v = (int)(t * 150.0f + 0.5f); if (v < 0) v = 0; if (v > 150) v = 150; cfg.jumpReset.delayMs = v; break; }
    case MI_KB_HOLD: { int v = (int)(t * 200.0f + 0.5f); if (v < 0) v = 0; if (v > 200) v = 200; cfg.jumpReset.holdMs = v; break; }
    case MI_KB_WAIT: { int v = 200 + (int)(t * 2300.0f + 0.5f); if (v < 200) v = 200; if (v > 2500) v = 2500; cfg.jumpReset.maxWaitMs = v; break; }
    case MI_SC_COOLDOWN: { int v = 100 + (int)(t * 900.0f + 0.5f); if (v < 100) v = 100; if (v > 1000) v = 1000; cfg.smartCrit.cooldownMs = v; break; }
    case MI_SC_RESTORE: { int v = (int)(t * 250.0f + 0.5f); if (v < 0) v = 0; if (v > 250) v = 250; cfg.smartCrit.restoreMs = v; break; }
    case MI_SC_WINDOW: { int v = 250 + (int)(t * 1250.0f + 0.5f); if (v < 250) v = 250; if (v > 1500) v = 1500; cfg.smartCrit.knockbackWindowMs = v; break; }
    default: break;
    }
}

static void commit_config() {
    g_cfg.profiles[g_cfg.activeProfile] = g_cfg.clicker;
    clicker_apply_settings(g_cfg.clicker);
    aimbot_apply_settings(g_cfg.aim);
    jumpreset_apply_settings(g_cfg.jumpReset);
    smartcrit_apply_settings(g_cfg.smartCrit);
    esp_cfg_publish();
    config_save(g_cfg);
    g_menuDirty.store(true, std::memory_order_release);
}
// 连点线程热键开关后的右下角悬浮提示
static void on_clicker_hotkey_toast(int kind, bool on) {
    switch (kind) {
    case 0: show_toast(on ? L"连点器已开启" : L"连点器已停止", kUiTheme.success); break;
    case 1: show_toast(on ? L"仅可攻击时左键：开" : L"仅可攻击时左键：关", kUiTheme.accent); break;
    case 2: show_toast(on ? L"仅持方块时右键：开" : L"仅持方块时右键：关", kUiTheme.accent); break;
    default: break;
    }
}

static void on_clicker_hotkey_changed() {
    std::lock_guard<std::mutex> lock(g_clickerCfgMutex);
    ClickerSnapshot cs = clicker_snapshot();
    g_cfg.clicker = cs.settings;
    g_cfg.clicker.enabled = cs.running;   // 热键/自动停止后的连点开关也本地保存
    g_cfg.profiles[g_cfg.activeProfile] = g_cfg.clicker;
    esp_cfg_publish();
    config_save(g_cfg);
    g_menuDirty.store(true, std::memory_order_release);
}

static void menu_set_page(int page) {
    if (page < 0) page = PAGE_COUNT - 1;
    if (page >= PAGE_COUNT) page = 0;
    g_menuPage.store(page, std::memory_order_release);
    g_menuCursor.store(0, std::memory_order_release);
    g_menuHover.store(-1, std::memory_order_release);
    g_menuDrag.store(-1, std::memory_order_release);
    g_menuHoverStartMs.store(0, std::memory_order_release);
    g_menuDirty.store(true, std::memory_order_release);
}

static void menu_move(int dir) {
    int page = g_menuPage.load(std::memory_order_relaxed);
    int count = kPageRowCount[page];
    int cur = g_menuCursor.load(std::memory_order_relaxed);
    cur += dir;
    if (cur < 0) cur = count - 1;
    if (cur >= count) cur = 0;
    g_menuCursor.store(cur, std::memory_order_release);
    g_menuHover.store(-1, std::memory_order_release);
    g_menuDirty.store(true, std::memory_order_release);
}

static void menu_switch_profile(int dir) {
    g_cfg.profiles[g_cfg.activeProfile] = g_cfg.clicker;
    int next = g_cfg.activeProfile + dir;
    if (next < 0) next = EspConfig::kClickerProfiles - 1;
    if (next >= EspConfig::kClickerProfiles) next = 0;
    g_cfg.activeProfile = next;
    g_cfg.clicker = g_cfg.profiles[next];
    g_activeProfileAtomic.store(next, std::memory_order_release);
}

static void menu_adjust(int item, int dir, bool fast) {
    EspConfig& cfg = g_cfg;
    ClickerSettings& cl = cfg.clicker;
    switch (item) {
    case MI_CLICKER: clicker_toggle_running(); cl.enabled = clicker_snapshot().running; break;
    case MI_ESP: { bool next = !g_espEnabled.load(std::memory_order_acquire); g_espEnabled.store(next, std::memory_order_release); cfg.enabled = next; break; }
    case MI_PROFILE: menu_switch_profile(dir); break;
    case MI_LEFT: cl.leftEnabled = !cl.leftEnabled; break;
    case MI_RIGHT: cl.rightEnabled = !cl.rightEnabled; break;
    case MI_KEEP: cl.keep = !cl.keep; break;
    case MI_ATTACK_GATE: cl.attackGate = !cl.attackGate; break;
    case MI_PLACE_GATE: cl.placeGate = !cl.placeGate; break;
    case MI_CURSOR_GATE: cl.cursorGate = !cl.cursorGate; break;
    case MI_INGAME_GATE: cl.inGameGate = !cl.inGameGate; break;
    case MI_RANDOM: cl.randomEnabled = !cl.randomEnabled; break;
    case MI_AUTOSTOP: cl.autoStopEnabled = !cl.autoStopEnabled; break;

    case MI_LEFT_CPS: { int step = fast ? 10 : 1; int max10 = cl.cpsMax * 10; int v = cl.cpsLeft10 + dir * step; if (v < 5) v = 5; if (v > max10) v = max10; cl.cpsLeft10 = v; break; }
    case MI_RIGHT_CPS: { int step = fast ? 10 : 1; int max10 = cl.cpsMax * 10; int v = cl.cpsRight10 + dir * step; if (v < 5) v = 5; if (v > max10) v = max10; cl.cpsRight10 = v; break; }
    case MI_LEFT_PRESET: {
        static const int presets[6] = { 60, 100, 150, 200, 300, 400 };
        int cur = cl.cpsLeft10, idx = 0, best = 100000;
        for (int i = 0; i < 6; ++i) { int d = cur - presets[i]; if (d < 0) d = -d; if (d < best) { best = d; idx = i; } }
        idx += dir; if (idx < 0) idx = 0; if (idx > 5) idx = 5;
        int v = presets[idx]; int max10 = cl.cpsMax * 10; if (v > max10) v = max10; cl.cpsLeft10 = v;
        break;
    }
    case MI_RIGHT_PRESET: {
        static const int presets[6] = { 60, 100, 150, 200, 300, 400 };
        int cur = cl.cpsRight10, idx = 0, best = 100000;
        for (int i = 0; i < 6; ++i) { int d = cur - presets[i]; if (d < 0) d = -d; if (d < best) { best = d; idx = i; } }
        idx += dir; if (idx < 0) idx = 0; if (idx > 5) idx = 5;
        int v = presets[idx]; int max10 = cl.cpsMax * 10; if (v > max10) v = max10; cl.cpsRight10 = v;
        break;
    }
    case MI_RANDOM_RANGE: cl.randomRange += dir; if (cl.randomRange < 1) cl.randomRange = 1; if (cl.randomRange > 5) cl.randomRange = 5; break;
    case MI_HUMAN_MODE: cl.humanizeMode += dir; if (cl.humanizeMode < 0) cl.humanizeMode = 3; if (cl.humanizeMode > 3) cl.humanizeMode = 0; break;
    case MI_HUMAN_LEVEL: cl.humanizeLevel += dir; if (cl.humanizeLevel < 1) cl.humanizeLevel = 1; if (cl.humanizeLevel > 5) cl.humanizeLevel = 5; break;
    case MI_CPS_MAX: { int step = fast ? 10 : 1; int v = cl.cpsMax + dir * step; if (v < 20) v = 20; if (v > 500) v = 500; cl.cpsMax = v; int max10 = v * 10; if (cl.cpsLeft10 > max10) cl.cpsLeft10 = max10; if (cl.cpsRight10 > max10) cl.cpsRight10 = max10; break; }
    case MI_AUTOSTOP_SEC: { int step = fast ? 10 : 1; int v = cl.autoStopSeconds + dir * step; if (v < 1) v = 1; if (v > 3600) v = 3600; cl.autoStopSeconds = v; break; }

    // ---- ESP 设置页（原先只能改 esp.ini，现在菜单实时生效并写回） ----
    case MI_ESP_PLAYERS: cfg.showPlayers = !cfg.showPlayers; break;
    case MI_ESP_MOBS: cfg.showMobs = !cfg.showMobs; break;
    case MI_ESP_OTHERS: cfg.showOthers = !cfg.showOthers; break;
    case MI_ESP_BOX3D: cfg.box3d = !cfg.box3d; break;
    case MI_ESP_BOX2D: cfg.box2d = !cfg.box2d; break;
    case MI_ESP_FILL: cfg.filledBox = !cfg.filledBox; break;
    case MI_ESP_NAME: cfg.nameTags = !cfg.nameTags; break;
    case MI_ESP_TRACER: cfg.tracer = !cfg.tracer; break;
    case MI_ESP_TRAJ: cfg.showTrajectory = !cfg.showTrajectory; break;
    case MI_ESP_LINE: { int v = cfg.lineWidth + dir; if (v < 1) v = 1; if (v > 5) v = 5; cfg.lineWidth = v; break; }
    case MI_ESP_DIST: { int step = fast ? 50 : 10; int v = (int)cfg.maxDistance + dir * step; if (v < 10) v = 10; if (v > 500) v = 500; cfg.maxDistance = v; break; }
    case MI_ESP_TRAJ_TICKS: { int step = fast ? 10 : 1; int v = cfg.trajectoryTicks + dir * step; if (v < 5) v = 5; if (v > 63) v = 63; cfg.trajectoryTicks = v; break; }

    // ---- 自瞄页 ----
    case MI_AIM: cfg.aim.enabled = !cfg.aim.enabled; break;
    case MI_AIM_MODE: { int v = cfg.aim.triggerMode + dir; if (v < 0) v = AIM_TRIGGER_COUNT - 1; if (v >= AIM_TRIGGER_COUNT) v = 0; cfg.aim.triggerMode = v; break; }
    case MI_AIM_PLAYERS: cfg.aim.aimPlayers = !cfg.aim.aimPlayers; break;
    case MI_AIM_MOBS: cfg.aim.aimMobs = !cfg.aim.aimMobs; break;
    case MI_AIM_OTHERS: cfg.aim.aimOthers = !cfg.aim.aimOthers; break;
    case MI_AIM_PRIORITY: { int v = cfg.aim.priority + dir; if (v < 0) v = AIM_PRIORITY_HEALTH; if (v > AIM_PRIORITY_HEALTH) v = 0; cfg.aim.priority = v; break; }
    case MI_AIM_FOV: { int step = fast ? 10 : 5; int v = (int)cfg.aim.fov + dir * step; if (v < 10) v = 10; if (v > 180) v = 180; cfg.aim.fov = (float)v; break; }
    case MI_AIM_DIST: { int step = fast ? 20 : 5; int v = (int)cfg.aim.maxDistance + dir * step; if (v < 5) v = 5; if (v > 200) v = 200; cfg.aim.maxDistance = v; break; }
    case MI_AIM_SMOOTH: { int v = cfg.aim.smooth + dir; if (v < 1) v = 1; if (v > 10) v = 10; cfg.aim.smooth = v; break; }
    case MI_AIM_REACTION: { int step = fast ? 50 : 10; int v = cfg.aim.reactionMs + dir * step; if (v < 0) v = 0; if (v > 300) v = 300; cfg.aim.reactionMs = v; break; }
    case MI_AIM_SENS: { float step = fast ? 0.1f : 0.05f; float v = cfg.aim.mouseSensitivity + dir * step; if (v < 0.5f) v = 0.5f; if (v > 2.0f) v = 2.0f; cfg.aim.mouseSensitivity = v; break; }
    case MI_AIM_PREDICT: { int step = fast ? 5 : 1; int v = cfg.aim.predictionTicks + dir * step; if (v < 0) v = 0; if (v > 20) v = 20; cfg.aim.predictionTicks = v; break; }
    case MI_AIM_COOLDOWN: { int step = fast ? 200 : 50; int v = cfg.aim.switchCooldownMs + dir * step; if (v < 0) v = 0; if (v > 2000) v = 2000; cfg.aim.switchCooldownMs = v; break; }
    case MI_AIM_TARGET2: { int v = cfg.aim.secondTarget + dir; if (v < 0) v = AIM_SECOND_COUNT - 1; if (v >= AIM_SECOND_COUNT) v = 0; cfg.aim.secondTarget = v; break; }
    case MI_AIM_TARGET2_SMOOTH: { int v = cfg.aim.secondSmooth + dir; if (v < 1) v = 1; if (v > 10) v = 10; cfg.aim.secondSmooth = v; break; }
    case MI_AIM_STABILITY: { int step = fast ? 5 : 1; int v = cfg.aim.stability + dir * step; if (v < 0) v = 0; if (v > 30) v = 30; cfg.aim.stability = v; break; }
    case MI_AIM_ASSIST: { int v = cfg.aim.assist + dir; if (v < 0) v = 0; if (v > 10) v = 10; cfg.aim.assist = v; break; }
    case MI_AIM_HEIGHT: { int step = fast ? 5 : 1; int v = cfg.aim.aimHeight + dir * step; if (v < 45) v = 45; if (v > 80) v = 80; cfg.aim.aimHeight = v; break; }
    case MI_AIM_STICKY: cfg.aim.sticky = !cfg.aim.sticky; break;
    case MI_AIM_VISIBLE: cfg.aim.visibleOnly = !cfg.aim.visibleOnly; break;
    case MI_AIM_VISUAL: { int v = cfg.aim.visualMode + dir; if (v < 0) v = 3; if (v > 3) v = 0; cfg.aim.visualMode = v; break; }

    case MI_KB: cfg.jumpReset.enabled = !cfg.jumpReset.enabled; break;
    case MI_KB_DELAY: { int step = fast ? 20 : 5; int v = cfg.jumpReset.delayMs + dir * step; if (v < 0) v = 0; if (v > 150) v = 150; cfg.jumpReset.delayMs = v; break; }
    case MI_KB_HOLD: { int step = fast ? 20 : 5; int v = cfg.jumpReset.holdMs + dir * step; if (v < 0) v = 0; if (v > 200) v = 200; cfg.jumpReset.holdMs = v; break; }
    case MI_KB_WAIT: { int step = fast ? 200 : 50; int v = cfg.jumpReset.maxWaitMs + dir * step; if (v < 200) v = 200; if (v > 2500) v = 2500; cfg.jumpReset.maxWaitMs = v; break; }
    case MI_SC: cfg.smartCrit.enabled = !cfg.smartCrit.enabled; break;
    case MI_SC_MODE: { int v = cfg.smartCrit.releaseMode + dir; if (v < 0) v = SMART_CRIT_RELEASE_COUNT - 1; if (v >= SMART_CRIT_RELEASE_COUNT) v = 0; cfg.smartCrit.releaseMode = v; break; }
    case MI_SC_TARGET: cfg.smartCrit.requireTarget = !cfg.smartCrit.requireTarget; break;
    case MI_SC_KB_ONLY: cfg.smartCrit.afterKnockbackOnly = !cfg.smartCrit.afterKnockbackOnly; break;
    case MI_SC_COOLDOWN: { int step = fast ? 100 : 25; int v = cfg.smartCrit.cooldownMs + dir * step; if (v < 100) v = 100; if (v > 1000) v = 1000; cfg.smartCrit.cooldownMs = v; break; }
    case MI_SC_RESTORE: { int step = fast ? 25 : 5; int v = cfg.smartCrit.restoreMs + dir * step; if (v < 0) v = 0; if (v > 250) v = 250; cfg.smartCrit.restoreMs = v; break; }
    case MI_SC_WINDOW: { int step = fast ? 100 : 25; int v = cfg.smartCrit.knockbackWindowMs + dir * step; if (v < 250) v = 250; if (v > 1500) v = 1500; cfg.smartCrit.knockbackWindowMs = v; break; }

    default: return;
    }
    commit_config();
}
static bool menu_key_is_nav(int vk) {
    return vk == VK_INSERT || vk == VK_ESCAPE || vk == VK_UP || vk == VK_DOWN ||
           vk == VK_LEFT || vk == VK_RIGHT || vk == VK_RETURN || vk == VK_TAB ||
           vk == VK_LBUTTON || vk == VK_RBUTTON ||
           vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT ||
           vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_CONTROL ||
           vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU;
}

static void menu_capture_commit(int vk) {
    int target = g_menuCaptureTarget.load(std::memory_order_relaxed);
    switch (target) {
    case MI_HOTKEY: g_cfg.clicker.toggleKey = vk; break;
    case MI_ATTACK_KEY: g_cfg.clicker.attackGateKey = vk; break;
    case MI_PLACE_KEY: g_cfg.clicker.placeGateKey = vk; break;
    case MI_ESP_KEY: g_cfg.espKey = vk; g_espKeyAtomic.store(vk, std::memory_order_release); break;
    case MI_PROFILE_KEY: g_cfg.profileKey = vk; g_profileKeyAtomic.store(vk, std::memory_order_release); break;
    case MI_AIM_KEY: g_cfg.aim.triggerKey = vk; break;
    case MI_AIM_TOGGLE_KEY: g_cfg.aim.toggleKey = vk; break;
    case MI_KB_KEY: g_cfg.jumpReset.toggleKey = vk; break;
    case MI_SC_KEY: g_cfg.smartCrit.toggleKey = vk; break;
    default: break;
    }
    g_menuCaptureKey.store(false, std::memory_order_release);
    commit_config();
    if (vk == 0) {
        show_toast(L"快捷键已清空", kUiTheme.warning);
        esp_log("[menu] 热键已清空 target=%d", target);
    } else {
        esp_log("[menu] 热键已绑定 target=%d vk=%d", target, vk);
    }
}

static bool key_down_any(int vk) {
    return vk != 0 && (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static void menu_activate_item(int item) {
    switch (item) {
    case MI_HOTKEY: case MI_ATTACK_KEY: case MI_PLACE_KEY: case MI_ESP_KEY:
    case MI_PROFILE_KEY: case MI_AIM_KEY: case MI_AIM_TOGGLE_KEY: case MI_KB_KEY:
    case MI_SC_KEY:
        g_menuCaptureTarget.store(item, std::memory_order_release);
        g_menuCaptureKey.store(true, std::memory_order_release);
        g_menuDirty.store(true, std::memory_order_release);
        esp_log("[menu] 等待按下新热键…");
        break;
    case MI_PROFILE: case MI_LEFT_PRESET: case MI_RIGHT_PRESET: case MI_HUMAN_MODE:
    case MI_AIM_MODE: case MI_AIM_PRIORITY: case MI_AIM_TARGET2: case MI_AIM_VISUAL:
    case MI_SC_MODE:
        menu_adjust(item, 1, false);
        break;
    default:
        menu_adjust(item, 0, false);
        break;
    }
}

// ============================================================
// 真正的鼠标窗口消息处理（由 Overlay::WndProc 调用）
// ============================================================
static void menu_mouse_down(int x, int y) {
    RECT cr{};
    if (!g_overlay.hwnd() || !GetClientRect(g_overlay.hwnd(), &cr)) return;
    int px = 0, py = 0, pw = 0, ph = 0;
    menu_panel_rect(cr.right, cr.bottom, px, py, pw, ph);

    // 面板外：关闭菜单
    if (x < px || x >= px + pw || y < py || y >= py + ph) {
        g_menuVisible.store(false, std::memory_order_release);
        g_menuDirty.store(true, std::memory_order_release);
        return;
    }

    int ly = y - py;
    // 标签页
    if (ly >= kMenuHeaderH && ly < kMenuHeaderH + kMenuTabH) {
        int tab = menu_hit_tab(pw, x - px);
        if (tab >= 0) menu_set_page(tab);
        return;
    }

    int row = menu_hit_row_abs(py, y);
    int item = menu_item_for_row(row);
    if (item < 0) return;

    g_menuCursor.store(row, std::memory_order_release);
    g_menuHover.store(row, std::memory_order_release);
    g_menuHoverStartMs.store(GetTickCount(), std::memory_order_release);
    g_menuDirty.store(true, std::memory_order_release);

    if (menu_is_slider(item)) {
        g_menuDrag.store(row, std::memory_order_release);
        SetCapture(g_overlay.hwnd());
        // 实时改值，不写盘
        int x0 = 0, x1 = 0;
        menu_slider_rect_local(pw, row, x0, x1);
        float t = (float)((x - px) - x0) / (float)(x1 - x0);
        menu_slider_apply(item, t, g_cfg);
        clicker_apply_settings(g_cfg.clicker);
        aimbot_apply_settings(g_cfg.aim);
        jumpreset_apply_settings(g_cfg.jumpReset);
        smartcrit_apply_settings(g_cfg.smartCrit);
        esp_cfg_publish();   // ESP 滑块拖动期间也发布新值，游戏线程立即可见
        g_menuDirty.store(true, std::memory_order_release);
    } else {
        menu_activate_item(item);
    }
}

static void menu_mouse_move(int x, int y, bool leftDown) {
    RECT cr{};
    if (!g_overlay.hwnd() || !GetClientRect(g_overlay.hwnd(), &cr)) return;
    int px = 0, py = 0, pw = 0, ph = 0;
    menu_panel_rect(cr.right, cr.bottom, px, py, pw, ph);

    int drag = g_menuDrag.load(std::memory_order_relaxed);
    if (leftDown && drag >= 0) {
        int item = menu_item_for_row(drag);
        if (menu_is_slider(item)) {
            int x0 = 0, x1 = 0;
            menu_slider_rect_local(pw, drag, x0, x1);
            float t = (float)((x - px) - x0) / (float)(x1 - x0);
            menu_slider_apply(item, t, g_cfg);
            clicker_apply_settings(g_cfg.clicker);
            aimbot_apply_settings(g_cfg.aim);
            jumpreset_apply_settings(g_cfg.jumpReset);
            smartcrit_apply_settings(g_cfg.smartCrit);
            esp_cfg_publish();   // ESP 滑块拖动期间也发布新值，游戏线程立即可见
            // 拖动节流：缓存重绘约 60Hz，避免每个 WM_MOUSEMOVE 都整面板重画
            static DWORD lastSliderRender = 0;
            DWORD nowT = GetTickCount();
            if ((int)(nowT - lastSliderRender) >= 16) {
                lastSliderRender = nowT;
                g_menuDirty.store(true, std::memory_order_release);
            }
        }
        return;
    }

    int row = (x >= px && x < px + pw && y >= py && y < py + ph)
                  ? menu_hit_row_abs(py, y) : -1;
    int old = g_menuHover.load(std::memory_order_relaxed);
    if (row != old) {
        g_menuHover.store(row, std::memory_order_release);
        g_menuHoverStartMs.store(row >= 0 ? GetTickCount() : 0, std::memory_order_release);
        g_menuDirty.store(true, std::memory_order_release);
    }
}

static void menu_mouse_up(int x, int y) {
    (void)x; (void)y;
    if (g_menuDrag.load(std::memory_order_relaxed) >= 0) {
        g_menuDrag.store(-1, std::memory_order_release);
        commit_config();   // 拖动结束才写盘
    }
    if (g_overlay.hwnd() && GetCapture() == g_overlay.hwnd())
        ReleaseCapture();
}

static void menu_mouse_wheel(short delta) {
    menu_move(delta > 0 ? -1 : 1);
}

// WndProc 只入队，绝不在窗口消息回调里抢锁 / 重绘。
// 渲染线程每次宿主循环最多处理 4 个队列事件，避免 WM_MOUSEMOVE 洪水把游戏线程饿死。
struct MenuMouseEvent {
    UINT type = 0;      // WM_MOUSEMOVE / WM_LBUTTONDOWN / WM_LBUTTONUP / WM_MOUSEWHEEL / WM_MOUSELEAVE / WM_CAPTURECHANGED
    int  x = 0, y = 0;
    int  delta = 0;     // 滚轮 delta 或左键是否按下
};
static MenuMouseEvent g_mouseQueue[64];
static int g_mouseHead = 0;
static int g_mouseTail = 0;

static void menu_mouse_push(const MenuMouseEvent& ev) {
    int next = (g_mouseTail + 1) % 64;
    if (next == g_mouseHead) {
        // 队列满：把最后一个 WM_MOUSEMOVE 覆盖为最新位置（拖动只关心最新值）
        int last = (g_mouseTail - 1 + 64) % 64;
        if (last != g_mouseHead && g_mouseQueue[last].type == WM_MOUSEMOVE)
            g_mouseQueue[last] = ev;
        return;
    }
    g_mouseQueue[g_mouseTail] = ev;
    g_mouseTail = next;
}

static void menu_clear_mouse_queue() {
    g_mouseHead = 0;
    g_mouseTail = 0;
}

static void menu_process_mouse_events() {
    for (int n = 0; n < 4 && g_mouseHead != g_mouseTail; ++n) {
        MenuMouseEvent ev = g_mouseQueue[g_mouseHead];
        g_mouseHead = (g_mouseHead + 1) % 64;
        switch (ev.type) {
        case WM_MOUSEMOVE:
            menu_mouse_move(ev.x, ev.y, ev.delta != 0);
            break;
        case WM_LBUTTONDOWN:
            menu_mouse_down(ev.x, ev.y);
            break;
        case WM_LBUTTONUP:
            menu_mouse_up(ev.x, ev.y);
            break;
        case WM_MOUSEWHEEL:
            menu_mouse_wheel((short)ev.delta);
            break;
        case WM_MOUSELEAVE:
            g_menuHover.store(-1, std::memory_order_release);
            g_menuHoverStartMs.store(0, std::memory_order_release);
            g_menuDirty.store(true, std::memory_order_release);
            break;
        case WM_CAPTURECHANGED:
            if (!ev.delta) {
                g_menuDrag.store(-1, std::memory_order_release);
                g_menuDirty.store(true, std::memory_order_release);
            }
            break;
        default: break;
        }
    }
}

static bool menu_input_proc(UINT msg, WPARAM wParam, LPARAM lParam, void*) {
    if (!g_menuVisible.load(std::memory_order_acquire)) return false;
    MenuMouseEvent ev;
    ev.type = msg;
    ev.x = GET_X_LPARAM(lParam);
    ev.y = GET_Y_LPARAM(lParam);
    ev.delta = 0;
    switch (msg) {
    case WM_MOUSEMOVE:
        ev.delta = (wParam & MK_LBUTTON) ? 1 : 0;
        menu_mouse_push(ev);
        return true;
    case WM_LBUTTONDOWN:
        menu_mouse_push(ev);
        return true;
    case WM_LBUTTONUP:
        menu_mouse_push(ev);
        return true;
    case WM_MOUSEWHEEL:
        ev.delta = GET_WHEEL_DELTA_WPARAM(wParam);
        menu_mouse_push(ev);
        return true;
    case WM_MOUSELEAVE:
        menu_mouse_push(ev);
        return true;
    case WM_CAPTURECHANGED:
        ev.delta = lParam ? 1 : 0;
        menu_mouse_push(ev);
        return true;
    default:
        return false;
    }
}

// ============================================================
// 键盘与工具提示定时（渲染线程）
// ============================================================
static void menu_tooltip_tick() {
    int hover = g_menuHover.load(std::memory_order_relaxed);
    DWORD start = g_menuHoverStartMs.load(std::memory_order_relaxed);
    bool tip = hover >= 0 && menu_item_for_row(hover) >= 0 && start != 0 &&
               (int)(GetTickCount() - start) >= 350;
    static bool lastTip = false;
    if (tip != lastTip) {
        lastTip = tip;
        g_menuDirty.store(true, std::memory_order_release);
    }
}

static bool game_focused_for_input(HWND gameHwnd) {
    if (!gameHwnd) return false;
    HWND fg = GetForegroundWindow();
    if (fg == gameHwnd) return true;
    if (fg) {
        DWORD fgPid = 0, gamePid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        GetWindowThreadProcessId(gameHwnd, &gamePid);
        if (fgPid == gamePid && gamePid != 0) return true;   // 同进程其它窗口兜底
    }
    return false;
}

static void menu_handle_input(HWND gameHwnd) {
    static bool prevAimKey = false;
    static bool inputWasFocused = false;
    if (!game_focused_for_input(gameHwnd) || IsIconic(gameHwnd)) {
        inputWasFocused = false;
        aimbot_set_hotkey_down(false);   // 失焦/最小化时立刻松开自瞄键
        prevAimKey = false;
        return;
    }
    std::lock_guard<std::mutex> cfgLock(g_clickerCfgMutex);

    static bool prevInsert = false, prevUp = false, prevDown = false,
                prevLeft = false, prevRight = false, prevEnter = false,
                prevEsc = false, prevTab = false, prevEspKey = false,
                prevProfileKey = false, prevAimToggleKey = false, prevKbKey = false,
                prevSmartCritKey = false;
    static DWORD nextRepeat = 0;
    static int  repeatDir = 0;

    // 刚从失焦恢复时先采样所有边沿基线；按住模式仍会同步电平，
    // 但不会把失焦期间一直按着的切换键误当成一次新按下。
    if (!inputWasFocused) {
        prevAimKey = key_down_any(g_cfg.aim.triggerKey);
        prevAimToggleKey = key_down_any(g_cfg.aim.toggleKey);
        prevInsert = key_down_any(g_cfg.menuKey);
        prevEspKey = key_down_any(g_cfg.espKey);
        prevProfileKey = key_down_any(g_cfg.profileKey);
        prevKbKey = key_down_any(g_cfg.jumpReset.toggleKey);
        prevSmartCritKey = key_down_any(g_cfg.smartCrit.toggleKey);
        inputWasFocused = true;
    }

    // 每帧最多处理 4 个真实鼠标事件：既保持跟手，又不会阻塞游戏渲染线程
    menu_process_mouse_events();
    menu_tooltip_tick();

    // ---- 热键捕获模式 ----
    if (g_menuCaptureKey.load(std::memory_order_acquire)) {
        aimbot_set_hotkey_down(false);
        prevInsert = key_down_any(g_cfg.menuKey);
        prevUp = key_down_any(VK_UP);
        prevDown = key_down_any(VK_DOWN);
        prevLeft = key_down_any(VK_LEFT);
        prevRight = key_down_any(VK_RIGHT);
        prevEnter = key_down_any(VK_RETURN);
        prevEsc = key_down_any(VK_ESCAPE);
        prevTab = key_down_any(VK_TAB);
        prevProfileKey = key_down_any(g_cfg.profileKey);
        prevAimToggleKey = key_down_any(g_cfg.aim.toggleKey);
        prevAimKey = key_down_any(g_cfg.aim.triggerKey);
        prevKbKey = key_down_any(g_cfg.jumpReset.toggleKey);
        prevSmartCritKey = key_down_any(g_cfg.smartCrit.toggleKey);
        if (key_down_any(VK_ESCAPE)) {
            // 绑定热键时 Esc 表示清空（vk=0）并立即写回 esp.ini，而不是取消。
            // prevEsc 已在上方采样为按下，松开前不会关掉菜单。
            menu_capture_commit(0);
            return;
        }
        for (int vk = 1; vk <= 254; ++vk) {
            if (vk == VK_ESCAPE || menu_key_is_nav(vk)) continue;
            if (key_down_any(vk)) {
                menu_capture_commit(vk);
                // commit 可能修改自瞄键；以新键当前电平建立基线，避免绑定操作
                // 本身在下一帧被当作一次切换边沿。
                prevAimKey = key_down_any(g_cfg.aim.triggerKey);
                prevAimToggleKey = key_down_any(g_cfg.aim.toggleKey);
                prevKbKey = key_down_any(g_cfg.jumpReset.toggleKey);
                prevSmartCritKey = key_down_any(g_cfg.smartCrit.toggleKey);
                return;
            }
        }
        return;
    }

    // ---- 自瞄键：由渲染线程热键路径同步到自瞄线程 ----
    // 统一在覆盖层宿主线程做边沿检测；鼠标侧键与键盘键走同一状态机，
    // 按住模式同步电平，切换模式只消费一次上升沿。
    const bool aimMenuOpen = g_menuVisible.load(std::memory_order_acquire);
    const bool aimKeyDown = g_cfg.aim.triggerKey != 0 &&
                            key_down_any(g_cfg.aim.triggerKey);
    const bool aimKeyEdge = aimKeyDown && !prevAimKey;
    if (aimKeyEdge)
        esp_log("[aim] 热键按下 vk=%d mode=%d enabled=%d menu=%d",
                g_cfg.aim.triggerKey, g_cfg.aim.triggerMode,
                g_cfg.aim.enabled ? 1 : 0, aimMenuOpen ? 1 : 0);

    bool aimAutoEnabled = false;
    if (!aimMenuOpen && aimKeyEdge && !g_cfg.aim.enabled &&
        (g_cfg.aim.triggerMode == AIM_TRIGGER_HOLD_KEY ||
         g_cfg.aim.triggerMode == AIM_TRIGGER_TOGGLE)) {
        // 自瞄总开关忘记打开时，按快捷键第一次按下会自动启用。
        g_cfg.aim.enabled = true;
        aimAutoEnabled = true;
    }

    if (!aimMenuOpen && aimKeyEdge &&
        g_cfg.aim.triggerMode == AIM_TRIGGER_TOGGLE) {
        aimbot_toggle_trigger();
        const bool on = aimbot_toggle_on();
        show_toast(on ? L"自瞄已开启" : L"自瞄已关闭", on ? kUiTheme.success : kUiTheme.textMuted);
        if (aimAutoEnabled) {
            commit_config();
            aimAutoEnabled = false;
        } else {
            g_menuDirty.store(true, std::memory_order_release);
        }
    }

    if (aimAutoEnabled) {
        commit_config();
        show_toast(L"自瞄已启用（按住自瞄键）", kUiTheme.success);
    }

    aimbot_set_hotkey_down(!aimMenuOpen && aimKeyDown &&
                           g_cfg.aim.enabled &&
                           g_cfg.aim.triggerMode == AIM_TRIGGER_HOLD_KEY);
    prevAimKey = aimKeyDown;

    // ---- 方案循环热键：无论菜单是否打开都可用（与 ESP 热键同级）----
    bool profileKeyDown = key_down_any(g_cfg.profileKey);
    if (profileKeyDown && !prevProfileKey && g_cfg.profileKey != 0) {
        menu_switch_profile(1);
        commit_config();
        wchar_t msg[64];
        swprintf(msg, 64, L"配置方案 %d", g_cfg.activeProfile + 1);
        show_toast(msg, kUiTheme.accent);
    }
    prevProfileKey = profileKeyDown;

    // ---- ESP 快捷键：无论菜单是否打开都可直接开关，并写回 esp.ini ----
    bool espKeyDown = key_down_any(g_cfg.espKey);
    if (espKeyDown && !prevEspKey && g_cfg.espKey != 0) {
        bool next = !g_espEnabled.load(std::memory_order_acquire);
        g_espEnabled.store(next, std::memory_order_release);
        g_cfg.enabled = next;
        esp_cfg_publish();
        config_save(g_cfg);
        show_toast(next ? L"ESP 已开启" : L"ESP 已关闭", next ? kUiTheme.success : kUiTheme.textMuted);
        g_menuDirty.store(true, std::memory_order_release);
    }
    prevEspKey = espKeyDown;

    // ---- 自瞄总开关快捷键：与 ESP 开关热键同级，直接开/关并写回 esp.ini ----
    bool aimToggleDown = key_down_any(g_cfg.aim.toggleKey);
    if (aimToggleDown && !prevAimToggleKey && g_cfg.aim.toggleKey != 0) {
        g_cfg.aim.enabled = !g_cfg.aim.enabled;
        if (!g_cfg.aim.enabled) aimbot_set_toggle_on(false);   // 关闭总开关时同步清触发开关
        aimbot_apply_settings(g_cfg.aim);
        esp_cfg_publish();
        config_save(g_cfg);
        show_toast(g_cfg.aim.enabled ? L"自瞄总开关：开" : L"自瞄总开关：关",
                   g_cfg.aim.enabled ? kUiTheme.success : kUiTheme.textMuted);
        g_menuDirty.store(true, std::memory_order_release);
        esp_log("[aim] 总开关热键 vk=%d -> %s",
                g_cfg.aim.toggleKey, g_cfg.aim.enabled ? "开" : "关");
    }
    prevAimToggleKey = aimToggleDown;

    // ---- 反击退开关热键 ----
    bool kbKeyDown = key_down_any(g_cfg.jumpReset.toggleKey);
    if (kbKeyDown && !prevKbKey && g_cfg.jumpReset.toggleKey != 0) {
        g_cfg.jumpReset.enabled = !g_cfg.jumpReset.enabled;
        jumpreset_apply_settings(g_cfg.jumpReset);
        esp_cfg_publish();
        config_save(g_cfg);
        show_toast(g_cfg.jumpReset.enabled ? L"反击退：开" : L"反击退：关",
                   g_cfg.jumpReset.enabled ? kUiTheme.success : kUiTheme.textMuted);
        g_menuDirty.store(true, std::memory_order_release);
        esp_log("[kb] 总开关热键 vk=%d -> %s",
                g_cfg.jumpReset.toggleKey, g_cfg.jumpReset.enabled ? "开" : "关");
    }
    prevKbKey = kbKeyDown;

    // ---- Smart 暴击开关热键 ----
    bool smartCritKeyDown = key_down_any(g_cfg.smartCrit.toggleKey);
    if (smartCritKeyDown && !prevSmartCritKey && g_cfg.smartCrit.toggleKey != 0) {
        g_cfg.smartCrit.enabled = !g_cfg.smartCrit.enabled;
        smartcrit_apply_settings(g_cfg.smartCrit);
        esp_cfg_publish();
        config_save(g_cfg);
        show_toast(g_cfg.smartCrit.enabled ? L"Smart 暴击：开" : L"Smart 暴击：关",
                   g_cfg.smartCrit.enabled ? kUiTheme.success : kUiTheme.textMuted);
        g_menuDirty.store(true, std::memory_order_release);
        esp_log("[crit] 总开关热键 vk=%d -> %s",
                g_cfg.smartCrit.toggleKey, g_cfg.smartCrit.enabled ? "开" : "关");
    }
    prevSmartCritKey = smartCritKeyDown;

    bool insert = key_down_any(g_cfg.menuKey);
    if (insert && !prevInsert) {
        bool next = !g_menuVisible.load(std::memory_order_acquire);
        g_menuVisible.store(next, std::memory_order_release);
        g_menuDirty.store(true, std::memory_order_release);
        menu_clear_mouse_queue();
        if (next) {
            g_menuCursor.store(0, std::memory_order_release);
            g_menuHover.store(-1, std::memory_order_release);
            g_menuDrag.store(-1, std::memory_order_release);
            g_menuHoverStartMs.store(0, std::memory_order_release);
            esp_log("[menu] Insert 打开菜单");
        } else {
            esp_log("[menu] Insert 关闭菜单");
        }
    }
    prevInsert = insert;
    if (!g_menuVisible.load(std::memory_order_acquire)) return;

    bool esc = key_down_any(VK_ESCAPE);
    if (esc && !prevEsc) {
        g_menuVisible.store(false, std::memory_order_release);
        g_menuDirty.store(true, std::memory_order_release);
        prevEsc = true;
        return;
    }
    prevEsc = esc;

    bool tab = key_down_any(VK_TAB);
    if (tab && !prevTab) {
        menu_set_page(g_menuPage.load(std::memory_order_relaxed) + 1);
    }
    prevTab = tab;

    bool up = key_down_any(VK_UP);
    bool down = key_down_any(VK_DOWN);
    bool left = key_down_any(VK_LEFT);
    bool right = key_down_any(VK_RIGHT);
    bool enter = key_down_any(VK_RETURN);
    bool fast = key_down_any(VK_SHIFT) || key_down_any(VK_LSHIFT) || key_down_any(VK_RSHIFT);

    auto navAction = [&](bool cur, bool prev, int dir) {
        if (cur && !prev) { nextRepeat = GetTickCount() + 260; repeatDir = dir; menu_move(dir); return; }
        if (cur && repeatDir == dir && (int)(GetTickCount() - nextRepeat) >= 0) { nextRepeat = GetTickCount() + 45; menu_move(dir); }
    };
    navAction(up, prevUp, -1);
    navAction(down, prevDown, 1);
    prevUp = up; prevDown = down;

    int row = g_menuCursor.load(std::memory_order_relaxed);
    int item = menu_item_for_row(row);
    auto adjAction = [&](bool cur, bool prev, int dir) {
        if (item < 0) return;
        if (cur && !prev) { nextRepeat = GetTickCount() + 260; repeatDir = dir; menu_adjust(item, dir, fast); return; }
        if (cur && repeatDir == dir && (int)(GetTickCount() - nextRepeat) >= 0) { nextRepeat = GetTickCount() + 55; menu_adjust(item, dir, fast); }
    };
    adjAction(left, prevLeft, -1);
    adjAction(right, prevRight, 1);
    prevLeft = left; prevRight = right;

    if (enter && !prevEnter) {
        if (item >= 0) menu_activate_item(item);
    }
    prevEnter = enter;
}

// ============================================================
// 菜单离屏绘制（圆角测绘板 + 分页 + 开关胶囊 + 热键芯片）
// ============================================================
static void draw_toggle_pill(Overlay& ov, float xRight, float cy, bool on) {
    const float w = 30.0f, h = 14.0f;
    const float x1 = xRight - w;
    const float y1 = cy - h * 0.5f;
    ov.fillRoundRect(x1, y1, x1 + w, y1 + h, h * 0.5f,
                     on ? kUiTheme.success : kUiTheme.track, on ? 0.92f : 0.88f);
    const float knob = on ? (x1 + w - 7.0f) : (x1 + 7.0f);
    ov.fillCircle(knob, cy, 5.0f, on ? kUiTheme.thumb : kUiTheme.textDim);
}

static void draw_value_chip(Overlay& ov, float xRight, float cy, const std::wstring& text,
                            uint32_t fg, uint32_t bg, bool pulse) {
    const int fontPx = 12;
    const float tw = ov.measureText(text, fontPx);
    const float padX = 8.0f;
    const float h = 16.0f;
    const float w = tw + padX * 2.0f;
    const float x1 = xRight - w;
    const float y1 = cy - h * 0.5f;
    ov.fillRoundRect(x1, y1, x1 + w, y1 + h, 4.0f, bg, pulse ? 0.95f : 0.82f);
    ov.drawText(x1 + padX, y1, text, fg, fontPx);
}

static void draw_wrapped_tip(Overlay& ov, float x, float y, float maxW,
                             const wchar_t* text, uint32_t col, int px) {
    if (!text || !*text) return;
    std::wstring line;
    float cy = y;
    int lines = 0;
    for (const wchar_t* p = text; *p; ++p) {
        std::wstring next = line;
        next.push_back(*p);
        if (ov.measureText(next, px) > maxW && !line.empty()) {
            ov.drawText(x, cy, line, col, px);
            cy += (float)px + 3.0f;
            line.assign(1, *p);
            if (++lines >= 2) return;
        } else {
            line.swap(next);
        }
    }
    if (!line.empty() && lines < 2)
        ov.drawText(x, cy, line, col, px);
}

static void draw_menu_panel(Overlay& ov, int panelW, int panelH, const EspConfig& cfg) {
    ClickerSnapshot cs = clicker_snapshot();
    const ClickerSettings& cl = cs.settings;

    int activeProfile = g_activeProfileAtomic.load(std::memory_order_acquire);

    const uint32_t colRaised = kUiTheme.surfaceRaised;
    const uint32_t colRule = kUiTheme.keyline;
    const uint32_t colSel = kUiTheme.surfaceSelected;
    const uint32_t colHover = kUiTheme.surfaceHover;
    const uint32_t colText = kUiTheme.text;
    const uint32_t colDim = kUiTheme.textDim;
    const uint32_t colAcc = kUiTheme.accent;
    const uint32_t colOn = kUiTheme.success;
    const uint32_t colOff = kUiTheme.textMuted;
    const uint32_t colTrack = kUiTheme.track;
    const uint32_t colThumb = kUiTheme.thumb;

    const float r = (float)kMenuRadius;
    ov.fillRoundRect(0, 0, (float)panelW, (float)panelH, r, kUiTheme.surface, 1.0f);
    ov.fillRectAlpha(r, 1.0f, (float)panelW - r, 2.0f, kUiTheme.keylineBright, 0.35f);

    int page = g_menuPage.load(std::memory_order_relaxed);
    int cursor = g_menuCursor.load(std::memory_order_relaxed);
    int hover = g_menuHover.load(std::memory_order_relaxed);
    int drag = g_menuDrag.load(std::memory_order_relaxed);
    const bool capturing = g_menuCaptureKey.load(std::memory_order_acquire);
    const int captureItem = g_menuCaptureTarget.load(std::memory_order_relaxed);

    wchar_t buf[128];
    const float compassX = 16.0f, compassY = 15.0f;
    ov.drawLine(compassX, compassY - 7.0f, compassX, compassY - 3.5f, colAcc, 1);
    ov.drawLine(compassX, compassY + 3.5f, compassX, compassY + 7.0f, colRule, 1);
    ov.drawLine(compassX - 7.0f, compassY, compassX - 3.5f, compassY, colRule, 1);
    ov.drawLine(compassX + 3.5f, compassY, compassX + 7.0f, compassY, colRule, 1);
    ov.fillCircle(compassX, compassY, 2.2f, colAcc);

    ov.drawText(28, 3, L"MC ESP", colText, 14, FW_SEMIBOLD);
    swprintf(buf, 128, L"%s  ·  方案 %d", kPageNames[page], activeProfile + 1);
    ov.drawText(28, 17, buf, colDim, 11);

    swprintf(buf, 128, L"%d CPS", cs.realtimeCps);
    float cpsW = ov.measureText(buf, 12, FW_SEMIBOLD);
    ov.drawText((float)panelW - 14.0f - cpsW, 7, buf, cs.running ? colOn : colDim, 12, FW_SEMIBOLD);

    ov.drawLine(12, (float)kMenuHeaderH - 1, (float)panelW - 12, (float)kMenuHeaderH - 1, colRule, 1);

    for (int i = 0; i < PAGE_COUNT; ++i) {
        int x0 = 0, x1 = 0;
        menu_tab_rect_local(panelW, i, x0, x1);
        const bool selected = i == page;
        float tw = ov.measureText(kPageNames[i], 13, selected ? FW_SEMIBOLD : FW_NORMAL);
        ov.drawText(x0 + ((x1 - x0) - tw) * 0.5f, (float)kMenuHeaderH + 4,
                    kPageNames[i], selected ? colAcc : colDim,
                    13, selected ? FW_SEMIBOLD : FW_NORMAL);
        if (selected)
            ov.fillRoundRect((float)x0 + 8, (float)(kMenuHeaderH + kMenuTabH - 4),
                             (float)x1 - 8, (float)(kMenuHeaderH + kMenuTabH - 2),
                             1.0f, colAcc, 1.0f);
    }
    ov.drawLine(12, (float)(kMenuHeaderH + kMenuTabH) - 1,
                (float)panelW - 12, (float)(kMenuHeaderH + kMenuTabH) - 1, colRule, 1);

    int rowsTop = kMenuHeaderH + kMenuTabH;
    const float valueRight = (float)panelW - 14.0f;
    const bool pulseOn = ((GetTickCount() / 400) & 1) != 0;

    for (int i = 0; i < kPageRowCount[page]; ++i) {
        int item = kPageItems[page][i];
        if (item < 0) continue;
        const MenuItemDef& def = kMenuItemDefs[item];

        std::wstring value;
        uint32_t color = colText;
        bool toggleOn = false;
        int hotkeyVk = -1;
        switch (item) {
        case MI_CLICKER: toggleOn = cs.running; break;
        case MI_ESP: toggleOn = g_espEnabled.load(); break;
        case MI_ESP_KEY: hotkeyVk = g_espKeyAtomic.load(std::memory_order_acquire); break;
        case MI_PROFILE: swprintf(buf, 128, L"方案 %d", activeProfile + 1); value = buf; color = colAcc; break;
        case MI_PROFILE_KEY: hotkeyVk = g_profileKeyAtomic.load(std::memory_order_acquire); break;
        case MI_LEFT: toggleOn = cl.leftEnabled; break;
        case MI_LEFT_CPS: swprintf(buf, 128, L"%.1f", cl.cpsLeft10 / 10.0); value = buf; color = colAcc; break;
        case MI_LEFT_PRESET: value = L"6 / 10 / 15 / 20 / 30 / 40"; color = colAcc; break;
        case MI_RIGHT: toggleOn = cl.rightEnabled; break;
        case MI_RIGHT_CPS: swprintf(buf, 128, L"%.1f", cl.cpsRight10 / 10.0); value = buf; color = colAcc; break;
        case MI_RIGHT_PRESET: value = L"6 / 10 / 15 / 20 / 30 / 40"; color = colAcc; break;
        case MI_KEEP: toggleOn = cl.keep; break;
        case MI_HOTKEY: hotkeyVk = cl.toggleKey; break;
        case MI_ATTACK_GATE: toggleOn = cl.attackGate; break;
        case MI_ATTACK_KEY: hotkeyVk = cl.attackGateKey; break;
        case MI_PLACE_GATE: toggleOn = cl.placeGate; break;
        case MI_PLACE_KEY: hotkeyVk = cl.placeGateKey; break;
        case MI_CURSOR_GATE: toggleOn = cl.cursorGate; break;
        case MI_INGAME_GATE: toggleOn = cl.inGameGate; break;
        case MI_RANDOM: toggleOn = cl.randomEnabled; break;
        case MI_RANDOM_RANGE: swprintf(buf, 128, L"±%d", cl.randomRange); value = buf; color = colAcc; break;
        case MI_HUMAN_MODE: value = kHumanNames[cl.humanizeMode & 3]; color = colAcc; break;
        case MI_HUMAN_LEVEL: swprintf(buf, 128, L"%d / 5", cl.humanizeLevel); value = buf; color = colAcc; break;
        case MI_CPS_MAX: swprintf(buf, 128, L"%d", cl.cpsMax); value = buf; color = colAcc; break;
        case MI_AUTOSTOP: toggleOn = cl.autoStopEnabled; break;
        case MI_AUTOSTOP_SEC: swprintf(buf, 128, L"%d 秒", cl.autoStopSeconds); value = buf; color = colAcc; break;
        case MI_ESP_PLAYERS: toggleOn = cfg.showPlayers; break;
        case MI_ESP_MOBS: toggleOn = cfg.showMobs; break;
        case MI_ESP_OTHERS: toggleOn = cfg.showOthers; break;
        case MI_ESP_BOX3D: toggleOn = cfg.box3d; break;
        case MI_ESP_BOX2D: toggleOn = cfg.box2d; break;
        case MI_ESP_FILL: toggleOn = cfg.filledBox; break;
        case MI_ESP_NAME: toggleOn = cfg.nameTags; break;
        case MI_ESP_TRACER: toggleOn = cfg.tracer; break;
        case MI_ESP_TRAJ: toggleOn = cfg.showTrajectory; break;
        case MI_ESP_LINE: swprintf(buf, 128, L"%d px", cfg.lineWidth); value = buf; color = colAcc; break;
        case MI_ESP_DIST: swprintf(buf, 128, L"%d", (int)cfg.maxDistance); value = buf; color = colAcc; break;
        case MI_ESP_TRAJ_TICKS: swprintf(buf, 128, L"%d tick", cfg.trajectoryTicks); value = buf; color = colAcc; break;
        case MI_AIM: toggleOn = cfg.aim.enabled; break;
        case MI_AIM_MODE: value = kAimModeNames[cfg.aim.triggerMode % AIM_TRIGGER_COUNT]; color = colAcc; break;
        case MI_AIM_KEY: hotkeyVk = cfg.aim.triggerKey; break;
        case MI_AIM_TOGGLE_KEY: hotkeyVk = cfg.aim.toggleKey; break;
        case MI_AIM_PLAYERS: toggleOn = cfg.aim.aimPlayers; break;
        case MI_AIM_MOBS: toggleOn = cfg.aim.aimMobs; break;
        case MI_AIM_OTHERS: toggleOn = cfg.aim.aimOthers; break;
        case MI_AIM_PRIORITY: value = kAimPriorityNames[cfg.aim.priority % 3]; color = colAcc; break;
        case MI_AIM_FOV: swprintf(buf, 128, L"%d°", (int)cfg.aim.fov); value = buf; color = colAcc; break;
        case MI_AIM_DIST: swprintf(buf, 128, L"%d", (int)cfg.aim.maxDistance); value = buf; color = colAcc; break;
        case MI_AIM_SMOOTH: swprintf(buf, 128, L"%d / 10", cfg.aim.smooth); value = buf; color = colAcc; break;
        case MI_AIM_REACTION: swprintf(buf, 128, L"%d ms", cfg.aim.reactionMs); value = buf; color = colAcc; break;
        case MI_AIM_SENS: swprintf(buf, 128, L"%.2f", cfg.aim.mouseSensitivity); value = buf; color = colAcc; break;
        case MI_AIM_PREDICT: swprintf(buf, 128, L"%d tick", cfg.aim.predictionTicks); value = buf; color = colAcc; break;
        case MI_AIM_COOLDOWN: swprintf(buf, 128, L"%d ms", cfg.aim.switchCooldownMs); value = buf; color = colAcc; break;
        case MI_AIM_TARGET2: value = kAimTarget2Names[cfg.aim.secondTarget % AIM_SECOND_COUNT]; color = colAcc; break;
        case MI_AIM_TARGET2_SMOOTH: swprintf(buf, 128, L"%d / 10", cfg.aim.secondSmooth); value = buf; color = colAcc; break;
        case MI_AIM_STABILITY: swprintf(buf, 128, L"%d px", cfg.aim.stability); value = buf; color = colAcc; break;
        case MI_AIM_ASSIST: swprintf(buf, 128, L"%d / 10", cfg.aim.assist); value = buf; color = colAcc; break;
        case MI_AIM_HEIGHT: swprintf(buf, 128, L"%d%%", cfg.aim.aimHeight); value = buf; color = colAcc; break;
        case MI_AIM_STICKY: toggleOn = cfg.aim.sticky; break;
        case MI_AIM_VISIBLE: toggleOn = cfg.aim.visibleOnly; break;
        case MI_AIM_VISUAL: value = kAimVisualNames[cfg.aim.visualMode % 4]; color = colAcc; break;
        case MI_KB: toggleOn = cfg.jumpReset.enabled; break;
        case MI_KB_KEY: hotkeyVk = cfg.jumpReset.toggleKey; break;
        case MI_KB_DELAY: swprintf(buf, 128, L"%d ms", cfg.jumpReset.delayMs); value = buf; color = colAcc; break;
        case MI_KB_HOLD: swprintf(buf, 128, L"%d ms", cfg.jumpReset.holdMs); value = buf; color = colAcc; break;
        case MI_KB_WAIT: swprintf(buf, 128, L"%d ms", cfg.jumpReset.maxWaitMs); value = buf; color = colAcc; break;
        case MI_SC: toggleOn = cfg.smartCrit.enabled; break;
        case MI_SC_KEY: hotkeyVk = cfg.smartCrit.toggleKey; break;
        case MI_SC_MODE: value = kSmartCritModeNames[cfg.smartCrit.releaseMode % SMART_CRIT_RELEASE_COUNT]; color = colAcc; break;
        case MI_SC_TARGET: toggleOn = cfg.smartCrit.requireTarget; break;
        case MI_SC_KB_ONLY: toggleOn = cfg.smartCrit.afterKnockbackOnly; break;
        case MI_SC_COOLDOWN: swprintf(buf, 128, L"%d ms", cfg.smartCrit.cooldownMs); value = buf; color = colAcc; break;
        case MI_SC_RESTORE: swprintf(buf, 128, L"%d ms", cfg.smartCrit.restoreMs); value = buf; color = colAcc; break;
        case MI_SC_WINDOW: swprintf(buf, 128, L"%d ms", cfg.smartCrit.knockbackWindowMs); value = buf; color = colAcc; break;
        }

        float ry = (float)(rowsTop + i * kMenuRowH);
        const float cy = ry + kMenuRowH * 0.5f;
        if (menu_row_has_rule(page, i))
            ov.drawLine(18, ry, (float)panelW - 18, ry, colRule, 1);

        if (i == cursor) {
            ov.fillRectAlpha(8, ry + 1, (float)panelW - 8, ry + kMenuRowH - 1, colSel, 0.88f);
            ov.fillRoundRect(8, ry + 5, 11, ry + kMenuRowH - 5, 1.4f, colAcc, 1.0f);
        } else if (i == hover || i == drag) {
            ov.fillRectAlpha(8, ry + 1, (float)panelW - 8, ry + kMenuRowH - 1, colHover, 0.70f);
        }

        const bool rowCapture = capturing && captureItem == item;
        ov.drawText(16, ry + 1, def.label, i == cursor ? colText : colDim, 13);

        if (menu_is_slider(item)) {
            int x0 = 0, x1 = 0;
            menu_slider_rect_local(panelW, i, x0, x1);
            float t = menu_slider_norm(item, cfg);
            float thumbX = (float)x0 + t * (float)(x1 - x0);
            const float ty = cy;
            ov.fillRoundRect((float)x0, ty - 2.0f, (float)x1, ty + 2.0f, 2.0f, colTrack, 0.95f);
            if (thumbX > (float)x0 + 1.0f)
                ov.fillRoundRect((float)x0, ty - 2.0f, thumbX, ty + 2.0f, 2.0f, colAcc, 1.0f);
            ov.fillCircle(thumbX, ty, 4.0f, colThumb);
            ov.fillCircle(thumbX, ty, 1.6f, colAcc);
            float vw = ov.measureText(value, 12, FW_SEMIBOLD);
            ov.drawText(valueRight - vw, ry + 2, value, i == cursor ? colAcc : color, 12, FW_SEMIBOLD);
        } else if (menu_is_toggle(item)) {
            draw_toggle_pill(ov, valueRight, cy, toggleOn);
        } else if (menu_is_hotkey(item) || rowCapture) {
            std::wstring keyText;
            uint32_t fg = colAcc, bg = colRaised;
            bool pulse = false;
            if (rowCapture) {
                keyText = pulseOn ? L"按新键 / Esc 清空" : L"按新键绑定";
                fg = kUiTheme.surface;
                bg = colAcc;
                pulse = pulseOn;
            } else if (hotkeyVk <= 0) {
                keyText = L"未绑定";
                fg = colOff;
                bg = colTrack;
            } else {
                keyText = clicker_key_name(hotkeyVk);
                fg = i == cursor ? colText : colAcc;
                bg = colRaised;
            }
            draw_value_chip(ov, valueRight, cy, keyText, fg, bg, pulse);
        } else {
            draw_value_chip(ov, valueRight, cy, value, i == cursor ? colText : color, colRaised, false);
        }
    }

    int tipY = rowsTop + kPageRowCount[page] * kMenuRowH + 2;
    ov.drawLine(12, (float)tipY, (float)panelW - 12, (float)tipY, colRule, 1);
    ov.fillRectAlpha(10, (float)tipY + 2, (float)panelW - 10,
                     (float)(tipY + kMenuTipH - 2), colRaised, 0.55f);
    ov.fillRoundRect(10, (float)tipY + 6, 12.5f, (float)(tipY + kMenuTipH - 6), 1.0f, colAcc, 1.0f);

    DWORD hoverStart = g_menuHoverStartMs.load(std::memory_order_relaxed);
    int tipItem = (hover >= 0) ? menu_item_for_row(hover) : -1;
    bool showTip = tipItem >= 0 && hoverStart != 0 && (int)(GetTickCount() - hoverStart) >= 350;
    const float tipTextX = 18.0f;
    const float tipMaxW = (float)panelW - 32.0f;
    if (capturing) {
        ov.drawText(tipTextX, (float)tipY + 6, L"正在绑定快捷键", colAcc, 12, FW_SEMIBOLD);
        ov.drawText(tipTextX, (float)tipY + 22, L"按下新键立即保存；Esc 清空为未绑定并写回配置", colText, 12);
    } else if (showTip) {
        ov.drawText(tipTextX, (float)tipY + 4, kMenuItemDefs[tipItem].label, colAcc, 12, FW_SEMIBOLD);
        draw_wrapped_tip(ov, tipTextX, (float)tipY + 20, tipMaxW,
                         kMenuItemDefs[tipItem].tip, colText, 11);
    } else {
        ov.drawText(tipTextX, (float)tipY + 6, L"↑↓ 选择    ←→ 调整    Tab 切页    点击 / 拖拽 / 滚轮", colDim, 12);
        ov.drawText(tipTextX, (float)tipY + 22, L"热键项按 Enter 后绑定；Esc 清空。悬停显示说明。", colDim, 11);
    }

    int fy = tipY + kMenuTipH;
    ov.drawLine(12, (float)fy, (float)panelW - 12, (float)fy, colRule, 1);

    struct FootChip { const wchar_t* label; const wchar_t* val; uint32_t color; };
    const wchar_t* gameVal = cs.combatReady ? (cs.inGame ? L"内" : L"外") : L"—";
    const wchar_t* atkVal = cs.combatReady ? (cs.canAttack ? L"可" : L"否") : L"—";
    const wchar_t* plcVal = cs.combatReady ? (cs.canPlace ? L"可" : L"否") : L"—";
    FootChip chips[5] = {
        { L"游戏", gameVal, cs.combatReady ? (cs.inGame ? colOn : kUiTheme.warning) : colOff },
        { L"攻击", atkVal, cs.combatReady ? (cs.canAttack ? colOn : kUiTheme.danger) : colOff },
        { L"放置", plcVal, cs.combatReady ? (cs.canPlace ? colOn : kUiTheme.danger) : colOff },
        { L"连点", cs.running ? L"开" : L"关", cs.running ? colOn : colOff },
        { L"自瞄", cfg.aim.enabled ? L"开" : L"关", cfg.aim.enabled ? colOn : colOff },
    };
    float fx = 14.0f;
    const float fcy = (float)fy + (kMenuFooterH - 2) * 0.5f;
    for (int i = 0; i < 5; ++i) {
        wchar_t chip[32];
        swprintf(chip, 32, L"%s %s", chips[i].label, chips[i].val);
        float tw = ov.measureText(chip, 11);
        ov.fillCircle(fx + 3.0f, fcy, 2.2f, chips[i].color);
        ov.drawText(fx + 9.0f, (float)fy + 4, chip, colDim, 11);
        fx += tw + 22.0f;
    }
}

static bool menu_need_render(int w, int h) {
    int px = 0, py = 0, pw = 0, ph = 0;
    menu_panel_rect(w, h, px, py, pw, ph);
    if (!g_menuCache.valid || g_menuCache.w != pw || g_menuCache.h != ph)
        return true;
    if (g_menuDirty.load(std::memory_order_acquire))
        return true;
    return (int)(GetTickCount() - g_menuLastRenderMs) >= 250;
}

static void render_menu_cache(int w, int h, const EspConfig& cfg) {
    int px = 0, py = 0, pw = 0, ph = 0;
    menu_panel_rect(w, h, px, py, pw, ph);
    if (pw <= 0 || ph <= 0) return;

    if ((int)g_menuCache.px.size() != pw * ph) {
        g_menuCache.px.assign((size_t)pw * ph, 0);
        g_menuCache.valid = false;
    }
    g_menuCache.w = pw;
    g_menuCache.h = ph;

    if (g_overlay.begin_offscreen(pw, ph, g_menuCache.px.data())) {
        memset(g_menuCache.px.data(), 0, (size_t)pw * ph * sizeof(uint32_t));
        draw_menu_panel(g_overlay, pw, ph, cfg);
        g_overlay.end_offscreen();
        g_menuCache.valid = true;
    }
    g_menuDirty.store(false, std::memory_order_release);
    g_menuLastRenderMs = GetTickCount();
}

static void blit_menu_cache(int w, int h) {
    if (!g_menuCache.valid) return;
    int px = 0, py = 0, pw = 0, ph = 0;
    menu_panel_rect(w, h, px, py, pw, ph);
    if (pw != g_menuCache.w || ph != g_menuCache.h) return;
    uint32_t* dst = g_overlay.lockNoClear(w, h);
    if (!dst) return;
    for (int y = 0; y < ph; ++y) {
        memcpy(dst + (size_t)(py + y) * w + px,
               g_menuCache.px.data() + (size_t)y * pw,
               (size_t)pw * sizeof(uint32_t));
    }
}

// ============================================================
// 右下角悬浮提示（快捷键开关功能时显示）
// ============================================================
static void draw_toast(Overlay& ov, int w, int h) {
    std::wstring text;
    uint32_t color = 0;
    {
        std::lock_guard<std::mutex> lock(g_toastMutex);
        if (!toast_active()) return;
        text = g_toastText;
        color = g_toastColor;
    }
    if (text.empty()) return;

    if ((color & 0xFFFFFFu) == 0) color = kUiTheme.accent;
    float tw = ov.measureText(text, 13);
    float bw = tw + 32.0f;
    float bh = 32.0f;
    float x = (float)w - bw - 14.0f;
    float y = (float)h - bh - 14.0f;
    if (x < 8.0f) x = 8.0f;
    if (y < 8.0f) y = 8.0f;

    ov.fillRoundRect(x, y, x + bw, y + bh, 7.0f, kUiTheme.surface, 0.94f);
    ov.fillRoundRect(x, y + 6.0f, x + 3.0f, y + bh - 6.0f, 1.4f, color, 1.0f);
    ov.fillCircle(x + 12.0f, y + bh * 0.5f, 2.4f, color);
    ov.drawText(x + 20.0f, y + 7.0f, text, kUiTheme.text, 13);
}

// ============================================================
// 右下角状态栏（HUD）
//   - 常态化 HUD：进入游戏后常驻显示；菜单打开时由菜单页脚代替。
//   - 状态栏离屏缓存：内容不变时只 blit 小区域，整帧不 memset、不 UpdateLayeredWindow。
//   - 视觉：深色半透明面板 + 左侧强调色 + 彩色圆形指示灯 + 分项分隔线。
// ============================================================
static bool status_bar_wanted() {
    // 状态栏常态化：ESP/连点器/自瞄任一激活，或相机已可用（已进入游戏画面）
    // 时都显示，不再要求先开启某个模式。
    if (g_espEnabled.load(std::memory_order_acquire)) return true;
    if (clicker_snapshot().running) return true;
    if (aimbot_active()) return true;
    if (jumpreset_enabled()) return true;
    if (smartcrit_enabled()) return true;
    std::lock_guard<std::mutex> lock(g_dataMutex);
    return g_cam.ok;
}

static uint64_t status_bar_signature(bool espOn, bool toastActive,
                                     const ClickerSnapshot& cs, int profile,
                                     bool aimEnabled, bool aimActive,
                                     bool aimHasTarget, bool aimLocked,
                                     int kbHud, int smartHud) {
    uint64_t h = 1469598103934665603ULL;   // FNV-1a 64bit
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    mix(espOn ? 1ULL : 0ULL);
    mix(toastActive ? 1ULL : 0ULL);
    mix(cs.running ? 1ULL : 0ULL);
    mix(cs.combatReady ? 1ULL : 0ULL);
    mix(cs.inGame ? 1ULL : 0ULL);
    mix(cs.canAttack ? 1ULL : 0ULL);
    mix(cs.canPlace ? 1ULL : 0ULL);
    mix((uint64_t)cs.realtimeCps);
    mix((uint64_t)profile);
    mix(aimEnabled ? 1ULL : 0ULL);
    mix(aimActive ? 1ULL : 0ULL);
    mix(aimHasTarget ? 1ULL : 0ULL);
    mix(aimLocked ? 1ULL : 0ULL);
    mix((uint64_t)(unsigned)kbHud);
    mix((uint64_t)(unsigned)smartHud);
    return h;
}

static constexpr float kHudBarH      = 26.0f;
static constexpr float kHudPadX      = 10.0f;
static constexpr float kHudDotD      = 6.0f;    // 指示灯直径
static constexpr float kHudDotGap    = 4.0f;    // 灯与标签间距
static constexpr float kHudLabelGap  = 6.0f;    // 标签与值间距
static constexpr float kHudCellGap   = 12.0f;   // 两个分项之间（中间画分隔线）
static constexpr int   kHudFont      = 13;

struct HudCell { std::wstring label; std::wstring value; uint32_t color; };

// 返回 true 表示状态栏内容已重画（调用方需清屏一次并 present）。
static bool status_bar_update(const EspConfig& cfg, bool toastActive) {
    ClickerSnapshot cs = clicker_snapshot();
    bool espOn = g_espEnabled.load(std::memory_order_acquire);
    int profile = g_activeProfileAtomic.load(std::memory_order_acquire);
    const bool aimEnabled = cfg.aim.enabled;
    const bool aimActive = aimbot_active();
    const bool aimHasTarget = aimActive && aimbot_has_target();
    const bool aimLocked = aimHasTarget && aimbot_target_locked();
    const int kbHud = jumpreset_hud_state();
    const int smartHud = smartcrit_hud_state();
    uint64_t sig = status_bar_signature(espOn, toastActive, cs, profile,
                                        aimEnabled, aimActive, aimHasTarget,
                                        aimLocked, kbHud, smartHud);

    const uint32_t colOn    = kUiTheme.success; // 已启用
    const uint32_t colOff   = kUiTheme.textMuted; // 已关闭/未就绪
    const uint32_t colNo    = kUiTheme.danger;  // 不可攻击/不可放置
    const uint32_t colAmber = kUiTheme.warning; // 游戏外/待机
    const uint32_t colAcc   = kUiTheme.accent; // 方案

    wchar_t buf[64];
    std::wstring clickerVal = L"关";
    uint32_t clickerColor = colOff;
    if (cs.running) {
        swprintf(buf, 64, L"开·%d CPS", cs.realtimeCps);
        clickerVal = buf;
        clickerColor = colOn;
    }

    auto gateText = [&](bool ready, bool ok) -> const wchar_t* {
        if (!ready) return L"—";
        return ok ? L"可" : L"否";
    };
    auto gateColor = [&](bool ready, bool ok) {
        if (!ready) return colOff;
        return ok ? colOn : colNo;
    };
    // 连点器停止时门控/游戏状态没有意义，统一显示 —；运行时 combatReady 每 5ms 更新。
    const bool combatShow = cs.running && cs.combatReady;
    std::wstring gameVal = L"—";
    uint32_t gameColor = colOff;
    if (combatShow) {
        if (cs.inGame) { gameVal = L"内"; gameColor = colOn; }
        else           { gameVal = L"外"; gameColor = colAmber; }
    }

    std::wstring aimVal = L"关";
    uint32_t aimColor = colOff;
    if (aimEnabled) {
        if (!aimActive)       { aimVal = L"待机"; aimColor = colAmber; }
        else if (!aimHasTarget) { aimVal = L"搜索"; aimColor = colAmber; }
        else if (aimLocked)   { aimVal = L"进盒"; aimColor = colOn; }
        else                  { aimVal = L"跟随"; aimColor = colAcc; }
    }

    std::wstring kbVal = L"关";
    uint32_t kbColor = colOff;
    switch (kbHud) {
    case 1: kbVal = L"待机"; kbColor = colAmber; break;
    case 2: kbVal = L"落地"; kbColor = colAmber; break;
    case 3: kbVal = L"重置"; kbColor = colOn; break;
    default: break;
    }

    std::wstring smartVal = L"关";
    uint32_t smartColor = colOff;
    switch (smartHud) {
    case 1: smartVal = L"待机"; smartColor = colAmber; break;
    case 2: smartVal = L"准备"; smartColor = colAcc; break;
    case 3: smartVal = L"卡暴"; smartColor = colOn; break;
    default: break;
    }

    swprintf(buf, 64, L"P%d", profile + 1);
    HudCell cells[9];
    cells[0] = { L"ESP", espOn ? L"开" : L"关", espOn ? colOn : colOff };
    cells[1] = { L"连点", std::move(clickerVal), clickerColor };
    cells[2] = { L"自瞄", std::move(aimVal), aimColor };
    cells[3] = { L"击退", std::move(kbVal), kbColor };
    cells[4] = { L"攻击", gateText(combatShow, cs.canAttack), gateColor(combatShow, cs.canAttack) };
    cells[5] = { L"放置", gateText(combatShow, cs.canPlace), gateColor(combatShow, cs.canPlace) };
    cells[6] = { L"游戏", std::move(gameVal), gameColor };
    cells[7] = { L"暴击", std::move(smartVal), smartColor };
    cells[8] = { L"方案", buf, colAcc };

    float labelW[9] = {}, valueW[9] = {};
    float contentW = 0.0f;
    for (int i = 0; i < 9; ++i) {
        labelW[i] = g_overlay.measureText(cells[i].label, kHudFont);
        valueW[i] = g_overlay.measureText(cells[i].value, kHudFont);
        contentW += kHudDotD + kHudDotGap + labelW[i] + kHudLabelGap + valueW[i];
    }
    float panelW = kHudPadX * 2.0f + contentW + kHudCellGap * 8.0f;
    float panelH = kHudBarH;
    int pw = (int)std::ceil(panelW);
    int ph = (int)std::ceil(panelH);

    if (g_statusBarCache.valid && g_statusBarCache.sig == sig &&
        g_statusBarCache.w == pw && g_statusBarCache.h == ph)
        return false;

    if ((int)g_statusBarCache.px.size() != pw * ph) {
        g_statusBarCache.px.assign((size_t)pw * ph, 0);
        g_statusBarCache.valid = false;
    }
    g_statusBarCache.w = pw;
    g_statusBarCache.h = ph;

    if (g_overlay.begin_offscreen(pw, ph, g_statusBarCache.px.data())) {
        memset(g_statusBarCache.px.data(), 0, (size_t)pw * ph * sizeof(uint32_t));

        // 面板：半透明深底 + 左侧状态色条 + 1px 描边
        uint32_t accent = cs.running ? colOn
                        : (espOn ? colAcc
                                 : (aimActive ? colAcc : kUiTheme.accent));
        g_overlay.fillRoundRect(0.0f, 0.0f, panelW, panelH, 6.0f,
                                kUiTheme.surface, 0.92f);
        g_overlay.fillRoundRect(0.0f, 6.0f, 2.5f, panelH - 6.0f, 1.2f, accent, 1.0f);
        g_overlay.fillRectAlpha(8.0f, 1.0f, panelW - 8.0f, 2.0f,
                                kUiTheme.keylineBright, 0.28f);

        // 分项：指示灯 + 弱标签 + 高亮值，分项间画细分隔线
        float x = kHudPadX;
        const float cy = panelH * 0.5f;
        const float ty = (panelH - 20.0f) * 0.5f;   // 13px 文本位图约 20px 高，垂直居中
        for (int i = 0; i < 9; ++i) {
            const float dotX = x + kHudDotD * 0.5f;
            g_overlay.fillCircle(dotX, cy, 3.4f, kUiTheme.surfaceRaised);
            g_overlay.fillCircle(dotX, cy, 2.1f, cells[i].color);
            const float lx = x + kHudDotD + kHudDotGap;
            g_overlay.drawText(lx, ty, cells[i].label, kUiTheme.textDim, kHudFont);
            const float vx = lx + labelW[i] + kHudLabelGap;
            g_overlay.drawText(vx, ty, cells[i].value, cells[i].color, kHudFont);
            x = vx + valueW[i];
            if (i < 8) {
                const float dx = x + kHudCellGap * 0.5f;
                g_overlay.drawLine(dx, 7.0f, dx, panelH - 7.0f, kUiTheme.keyline, 1);
                x += kHudCellGap;
            }
        }

        g_overlay.end_offscreen();
        g_statusBarCache.sig = sig;
        g_statusBarCache.valid = true;
    } else {
        g_statusBarCache.valid = false;
    }
    return true;
}

static void status_bar_blit(int w, int h, bool toastActive) {
    if (!g_statusBarCache.valid) return;
    const int cw = g_statusBarCache.w;
    const int ch = g_statusBarCache.h;
    if (cw <= 0 || ch <= 0) return;

    int x0 = w - cw - 10;
    if (x0 < 8) x0 = 8;
    // Toast 出现时状态栏上移，避免和右下角提示重叠
    int y0 = h - ch - 10 - (toastActive ? 44 : 0);
    if (y0 < 8) y0 = 8;

    const int x1 = (std::min)(w, x0 + cw);
    const int y1 = (std::min)(h, y0 + ch);
    if (x0 >= x1 || y0 >= y1) return;

    uint32_t* dst = g_overlay.lockNoClear(w, h);
    if (!dst) return;
    const uint32_t* src = g_statusBarCache.px.data();
    for (int y = y0; y < y1; ++y) {
        memcpy(dst + (size_t)y * w + x0,
               src + (size_t)(y - y0) * cw,
               (size_t)(x1 - x0) * sizeof(uint32_t));
    }
}

// ---- 方案 B：在调用线程（游戏渲染线程）内直接绘制覆盖层 ----
static void draw_circle_outline(Overlay& ov, float cx, float cy, float r,
                                 uint32_t rgb, int width) {
    const int seg = 48;
    float px = cx + r, py = cy;
    for (int i = 1; i <= seg; ++i) {
        const float a = (float)(2.0 * M_PI * i / seg);
        const float nx = cx + std::cos(a) * r;
        const float ny = cy + std::sin(a) * r;
        ov.drawLine(px, py, nx, ny, rgb, width);
        px = nx; py = ny;
    }
}

static void draw_aim_visual(Overlay& ov, int w, int h, const EspConfig& cfg) {
    AimTarget t;
    aimbot_get_target(t);   // 无效时也会带回 fovRadiusPx
    const float cx = (float)w * 0.5f;
    const float cy = (float)h * 0.5f;

    if (cfg.aim.visualMode >= 3 && t.fovRadiusPx > 1.0f)
        draw_circle_outline(ov, cx, cy, t.fovRadiusPx, cfg.colAim, 1);

    if (!t.valid) return;
    const uint32_t col = t.locked ? cfg.colAimLock : cfg.colAim;

    if (cfg.aim.visualMode >= 1) {
        draw_circle_outline(ov, t.sx, t.sy, 9.0f, col, 1);
        ov.drawLine(t.sx - 13.0f, t.sy, t.sx - 6.0f, t.sy, col, 1);
        ov.drawLine(t.sx + 6.0f, t.sy, t.sx + 13.0f, t.sy, col, 1);
        ov.drawLine(t.sx, t.sy - 13.0f, t.sx, t.sy - 6.0f, col, 1);
        ov.drawLine(t.sx, t.sy + 6.0f, t.sx, t.sy + 13.0f, col, 1);
        ov.fillCircle(t.sx, t.sy, 2.0f, kUiTheme.surface);
        ov.fillCircle(t.sx, t.sy, 1.0f, col);
    }
    if (cfg.aim.visualMode >= 2) {
        ov.drawLine(cx, cy, t.sx, t.sy, col, 1);
        if (!t.name.empty()) {
            float tw = ov.measureText(t.name, 13);
            ov.drawText(t.sx - tw * 0.5f, t.sy - 24.0f, t.name, kUiTheme.text, 13);
        }
        if (t.healthValid) {
            wchar_t hp[24];
            const int pct = (int)(t.health / std::max(1.0f, t.maxHealth) * 100.0f + 0.5f);
            swprintf(hp, 24, L"%d%%", pct);
            float tw = ov.measureText(hp, 12);
            ov.drawText(t.sx - tw * 0.5f, t.sy + 14.0f, hp,
                        t.health > 0.0f ? kUiTheme.success : 0xFF6B6B, 12);
        }
    }
}

// ESP 仍逐帧重绘；菜单/状态栏使用离屏缓存，静态时只 memcpy 对应区域。
static void esp_draw_overlay(const EspConfig& cfg) {
    // 先取预投影数据：swap 而不是 copy，避免每帧对两个 vector 重新分配。
    // （g_dataMutex 不嵌套在 g_overlayLock 内，避免锁序反转）
    std::vector<ScreenBox> boxes;
    std::vector<TrajectoryData> trajs;
    {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        boxes.swap(g_boxes);
        trajs.swap(g_trajectories);
    }

    std::lock_guard<std::mutex> lock(g_overlayLock);
    if (!g_running) return;

    bool espOn = g_espEnabled.load(std::memory_order_acquire);
    bool menuOpen = g_menuVisible.load(std::memory_order_acquire);
    bool toastActive = toast_active();
    // 状态栏常态化：进入游戏后常驻；菜单打开时由菜单页脚显示状态，不再叠画 HUD。
    bool statusOn = !menuOpen && status_bar_wanted();
    bool aimVisual = !menuOpen && aimbot_visual_wanted();
    if (!espOn && !menuOpen && !toastActive && !statusOn && !aimVisual) return;

    int w = 0, h = 0;
    if (!g_overlay.lockNoClear(w, h) || w <= 0 || h <= 0) return;

    bool renderMenu = menuOpen && menu_need_render(w, h);

    // 状态栏缓存更新（离屏绘制，仍在 g_overlayLock 内）
    bool statusChanged = false;
    if (statusOn) statusChanged = status_bar_update(cfg, toastActive);

    // 仅本线程访问的上一帧状态：
    //   sizeChanged：覆盖层 DIB 被渲染线程重建后必须整屏清一次，避免未初始化像素。
    //   menuOpen 翻转 / 状态栏首次出现 / 内容变化：整屏清，防止残留上一帧内容。
    static bool s_lastMenuOpen = false;
    static bool s_lastFrameFull = false;
    static bool s_lastStatusDrawn = false;
    static int  s_lastW = 0, s_lastH = 0;

    bool sizeChanged = (w != s_lastW || h != s_lastH);
    bool needsFull = sizeChanged || espOn || renderMenu || toastActive || aimVisual ||
                     (menuOpen != s_lastMenuOpen) ||
                     (statusOn && (statusChanged || !s_lastStatusDrawn || s_lastFrameFull));

    // 任一动态内容存在时整屏清空；静态 HUD/菜单复用上一帧缓冲。
    if (needsFull) {
        g_overlay.lock(w, h);          // 全透明清屏
    } else {
        g_overlay.lockNoClear(w, h);   // 静态 HUD/菜单：复用上一帧
    }

    int lw = std::max(1, cfg.lineWidth - 1);
    if (espOn) {
        for (const auto& b : boxes) {
            for (int i = 0; i < b.segCount; ++i)
                g_overlay.drawLine(b.segs[i].x0, b.segs[i].y0,
                                   b.segs[i].x1, b.segs[i].y1, b.color, lw);
            if (b.hasFill) g_overlay.fillRect(b.minX, b.minY, b.maxX, b.maxY, b.color);
            if (b.has2d) {   // 2D 屏幕矩形外框
                g_overlay.drawLine(b.minX, b.minY, b.maxX, b.minY, b.color, lw);
                g_overlay.drawLine(b.maxX, b.minY, b.maxX, b.maxY, b.color, lw);
                g_overlay.drawLine(b.maxX, b.maxY, b.minX, b.maxY, b.color, lw);
                g_overlay.drawLine(b.minX, b.maxY, b.minX, b.minY, b.color, lw);
            }
            if (!b.name.empty()) {
                float tw = g_overlay.measureText(b.name, 14);
                g_overlay.drawText(b.nameX - tw * 0.5f, b.nameY, b.name, b.color, 14);
            }
            if (b.hasTracer)
                g_overlay.drawLine((float)(w / 2), (float)h, b.tx, b.ty, b.color, 1);
        }

        for (const auto& t : trajs) {
            for (int i = 0; i < t.segCount; ++i)
                g_overlay.drawLine(t.segs[i].x0, t.segs[i].y0,
                                   t.segs[i].x1, t.segs[i].y1, t.color, lw);
            if (t.hasLanding) {
                for (int i = 0; i < t.cubeFacesCount; ++i) {
                    const auto& q = t.cubeFaces[i];
                    g_overlay.fillPoly(q.x, q.y, 4, t.landColor, 0.5f);
                }
                for (int i = 0; i < t.cubeCount; ++i)
                    g_overlay.drawLine(t.cube[i].x0, t.cube[i].y0,
                                       t.cube[i].x1, t.cube[i].y1, t.landColor, 1);
            }
        }
    }

    if (statusOn) status_bar_blit(w, h, toastActive);

    // 自瞄可视化（目标点 / 瞄准线 / FOV 圈）
    if (aimVisual) draw_aim_visual(g_overlay, w, h, cfg);

    if (renderMenu) render_menu_cache(w, h, cfg);
    if (menuOpen) blit_menu_cache(w, h);
    if (toastActive) draw_toast(g_overlay, w, h);

    bool frameChanged = needsFull || statusChanged || toastActive || aimVisual ||
                        (menuOpen != s_lastMenuOpen);
    if (frameChanged) g_overlay.present();

    s_lastMenuOpen = menuOpen;
    s_lastFrameFull = needsFull;
    s_lastStatusDrawn = statusOn;
    s_lastW = w;
    s_lastH = h;
}

// ---- SwapBuffers 钩子回调（游戏渲染线程） ----
// glrender 钩住 gdi32!SwapBuffers，游戏每帧在其渲染线程调用本函数。
// 用 GetEnv 复用该线程已有 JNIEnv（不新建线程、不 AttachCurrentThread），
// 采集相机 + 实体 + 连点器门控状态，并在本线程直接绘制覆盖层。
void esp_on_swap() {
    if (!g_running) return;
    auto cfgSnapshot = esp_cfg_get();
    if (!cfgSnapshot) return;
    const EspConfig& cfg = *cfgSnapshot;
    bool enabled = g_espEnabled.load(std::memory_order_acquire);
    bool menuOpen = g_menuVisible.load(std::memory_order_acquire);
    bool toastActive = toast_active();
    // 状态栏常态化：进入游戏后常驻；连点器运行时需要相机与门控状态。
    bool statusOn = status_bar_wanted();
    // 自瞄触发中：即使 ESP 关闭也要采集实体并计算目标点。
    bool aimActive = aimbot_active();
    bool kbOn = cfg.jumpReset.enabled;
    bool smartCritOn = cfg.smartCrit.enabled;

    // 空闲优化：ESP 关、菜单关、连点器关、自瞄关、反击退关、Smart 暴击关、
    // 无 Toast 时，完全不碰 JVM。
    if (!enabled && !menuOpen && !toastActive && !statusOn && !aimActive &&
        !kbOn && !smartCritOn) {
        // 空闲预热：每 1s 尝试一次符号解析。这样第一次按 Insert 打开菜单时
        // JNI 符号早已就绪，不会把解析开销压在开菜单那一帧上。
        if (!jvm_ready()) {
            static DWORD nextWarmup = 0;
            DWORD nowT = GetTickCount();
            if ((int)(nowT - nextWarmup) >= 0) {
                nextWarmup = nowT + 1000;
                jvm_hook_begin();
            }
        }
        return;
    }

    // 首次在此线程解析符号，之后每帧直接复用 JNIEnv
    if (!jvm_hook_begin()) {
        if (aimActive) aimbot_clear_target();
        if (kbOn) jumpreset_tick(cfg.jumpReset, PlayerInfo{}, true, menuOpen);
        if (smartCritOn || smartcrit_enabled())
            smartcrit_tick(cfg.smartCrit, PlayerInfo{}, CombatStatus{}, false, true, menuOpen);
        return;
    }
    // 符号未全部解析成功时跳过本帧，避免用空方法 ID 调用 JNI 崩溃
    if (!jvm_ready()) {
        if (aimActive) aimbot_clear_target();
        if (kbOn) jumpreset_tick(cfg.jumpReset, PlayerInfo{}, true, menuOpen);
        if (smartCritOn || smartcrit_enabled())
            smartcrit_tick(cfg.smartCrit, PlayerInfo{}, CombatStatus{}, false, true, menuOpen);
        return;
    }

    CamData cam = jvm_read_camera();
    if (!cam.ok) {
        if (aimActive) aimbot_clear_target();
        if (kbOn) jumpreset_tick(cfg.jumpReset, PlayerInfo{}, true, menuOpen);
        if (smartCritOn || smartcrit_enabled())
            smartcrit_tick(cfg.smartCrit, PlayerInfo{}, CombatStatus{}, false, true, menuOpen);
        return;
    }

    const bool guiBlocksJump = cam.guiOpen;   // 聊天/背包都暂停反击退，不受 keepOnChat 影响

    // 聊天界面（按 T 打开）：keepOnChat 配置决定是否仍渲染。
    if (cam.guiOpen && cam.screenIsChat && cfg.keepOnChat)
        cam.guiOpen = false;

    // ---- 连点器 / Smart 暴击共用战斗状态（5ms 节流）----
    // Smart 暴击只在确实有攻击意图时要求准星状态，避免平时增加 JNI 调用。
    ClickerSnapshot cs = clicker_snapshot();
    const bool physicalAttack = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool smartNeedsCombat = smartCritOn && (physicalAttack || cs.running);
    const bool needCombat = menuOpen || cs.running || smartNeedsCombat;
    CombatStatus combat{};
    combat.ok = cs.combatReady;
    combat.inGame = cs.inGame;
    combat.canAttack = cs.canAttack;
    combat.canPlace = cs.canPlace;
    if (needCombat && !cam.guiOpen) {
        static DWORD lastCombatTick = 0;
        DWORD nowT = GetTickCount();
        if ((int)(nowT - lastCombatTick) >= 5) {
            lastCombatTick = nowT;
            combat = jvm_read_combat_status();
            clicker_set_combat(combat.ok, combat.ok && combat.inGame,
                               combat.ok && combat.canAttack,
                               combat.ok && combat.canPlace);
        }
    }

    const bool clickerAttack = cs.running && cs.settings.leftEnabled &&
                               (cs.settings.keep || physicalAttack) &&
                               (!cs.settings.attackGate || (combat.ok && combat.canAttack));
    const bool attackIntent = physicalAttack || clickerAttack;

    PlayerInfo lp{};
    if (kbOn || smartCritOn) lp = jvm_read_player();
    if (kbOn)
        jumpreset_tick(cfg.jumpReset, lp, guiBlocksJump, menuOpen);
    else
        jumpreset_tick(cfg.jumpReset, PlayerInfo{}, true, menuOpen);
    if (smartCritOn || smartcrit_enabled())
        smartcrit_tick(cfg.smartCrit, lp, combat, attackIntent,
                       guiBlocksJump, menuOpen);

    std::vector<EntityData> entities;
    std::vector<ScreenBox> boxes;
    std::vector<TrajectoryData> trajs;
    // 自瞄在聊天界面也不采集（聊天时系统光标可见，移动鼠标只会在输入框里划）。
    const bool aimCollect = aimActive && !cam.guiOpen && !cam.screenIsChat;
    // ESP 或自瞄任一启用时采集实体；自瞄需要额外的速度/生命值数据。
    if ((enabled || aimCollect) && !cam.guiOpen) {
        jvm_collect_entities(cam.px, cam.py, cam.pz, cam.partialTick,
                             aimCollect, cfg.aim.predictionTicks > 0, entities);
        // 帧间轻微平滑：抹平 20Hz tick 边界折角，框更丝滑（时间常数 smoothMs）。
        // 自瞄使用 rx（未平滑）位置，避免平滑延迟影响瞄准。
        if (enabled) smooth_entities(entities, cfg.smoothMs);
        // 在游戏线程内完成 3D→屏幕投影（同一帧相机/位置），box 与画面同步
        int w = 0, h = 0;
        if (g_gameHwnd) {
            RECT rc;
            GetClientRect(g_gameHwnd, &rc);
            w = rc.right; h = rc.bottom;
        }
        if (w > 0 && h > 0) {
            if (enabled) {
                project_entities(cam, entities, w, h, cfg, boxes);
                // 弹射物轨迹预测（同一帧相机/位置/速度），生成屏幕折线
                project_trajectories(cam, entities, w, h, cfg, trajs);
                // 弓蓄力预判：本地玩家拉弓预测本次发射轨迹（追加到 trajs）
                PlayerInfo lp = jvm_read_player();
                project_bow_predict(cam, lp, entities, w, h, cfg, trajs);
                // 其他玩家弓蓄力预判：渲染每个正在拉弓的玩家的抛物线
                project_other_bow_predicts(cam, entities, w, h, cfg, trajs);
            }
            if (aimCollect)
                aimbot_update_target(cam, w, h, entities, cfg.aim);
        } else if (aimCollect) {
            aimbot_clear_target();
        }
    } else if (aimCollect) {
        aimbot_clear_target();
    }
    if (aimActive && !aimCollect) aimbot_clear_target();

    {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        g_cam = cam;
        g_boxes.swap(boxes);
        g_trajectories.swap(trajs);
    }
    // ESP / 菜单 / 状态栏 / 自瞄可视化 / 右下角 Toast 任一需要显示时同步绘制。
    const bool aimVisual = !menuOpen && aimbot_visual_wanted();
    if ((enabled || menuOpen || toastActive || statusOn || aimVisual) &&
        g_overlayVisible.load(std::memory_order_acquire) && !cam.guiOpen)
        esp_draw_overlay(cfg);
}

// ---- 渲染线程（覆盖层宿主 + 菜单键盘处理） ----
// 绘制已迁移到游戏渲染线程（esp_on_swap → esp_draw_overlay）。
// 本线程负责：创建覆盖层窗口、泵消息、Insert 菜单输入、可见性管理。
static void render_loop(HWND gameHwnd) {
    if (!g_overlay.create(gameHwnd)) return;
    esp_log("[render] 覆盖层宿主启动（绘制在游戏线程，方案 B 零延迟同步）");

    // 高精度定时（1ms 级 sleep），消除 15.6ms 系统时钟跳变导致的帧率抖动
    timeBeginPeriod(1);
    // 渲染线程实际按 esp.ini 的 renderHz 运行（默认 120Hz = ~8ms），
    // 菜单输入/鼠标/可见性响应不再被固定 16ms 限制。
    int hostHz = g_cfg.renderHz;
    if (hostHz < 30) hostHz = 30;
    if (hostHz > 250) hostHz = 250;

    // Win10 1803+ 高精度可等待定时器：Sleep(8) 仍可能被调度器按 15.6ms
    // 节拍合并，导致菜单实际只有 ~60Hz；改用 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION。
    typedef HANDLE(WINAPI* CreateWaitableTimerExW_t)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
    HANDLE hHostTimer = nullptr;
    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    auto pCreateWaitableTimerExW = hK32 ? (CreateWaitableTimerExW_t)GetProcAddress(hK32, "CreateWaitableTimerExW") : nullptr;
    if (pCreateWaitableTimerExW)
        hHostTimer = pCreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
    if (!hHostTimer)
        hHostTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    // 界面打开防抖计数：连续 N 帧确认 guiOpen 才隐藏覆盖层，
    // 避免 mc.screen 瞬时非空（mod 弹窗等）导致整层 60Hz 闪烁。
    int guiOpenStreak = 0;
    // 覆盖层当前可见性（本线程内的局部缓存，只在状态翻转时操作窗口）
    bool overlayVisible = false;
    // 菜单打开时覆盖层需要截获鼠标；关闭时恢复鼠标穿透
    bool overlayClickable = false;

    while (g_running) {
        // 心跳：确认宿主线程持续存活（每 ~1s 一次），用于定位死亡点
        {
            static DWORD hbTick = 0; static DWORD hbFrame = 0;
            DWORD nowT = GetTickCount();
            hbFrame++;
            if (nowT - hbTick >= 1000) {
                esp_log("[render] 心跳 存活 tick=%u, frames=%lu", nowT, hbFrame);
                hbTick = nowT;
                hbFrame = 0;
            }
        }

        // 泵出覆盖层窗口的消息，避免游戏主线程对覆盖层 SendMessage 永久阻塞。
        MSG msg;
        while (PeekMessageW(&msg, g_overlay.hwnd(), 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Insert 呼出/关闭菜单 + 菜单内键盘/鼠标操作
        menu_handle_input(gameHwnd);

        bool menuOpen = g_menuVisible.load(std::memory_order_acquire);
        clicker_set_menu_open(menuOpen);
        aimbot_set_menu_open(menuOpen);

        // 菜单打开时覆盖层从鼠标穿透切换为可点击（仍不抢游戏焦点）
        if (menuOpen != overlayClickable) {
            std::lock_guard<std::mutex> lock(g_overlayLock);
            g_overlay.set_clickable(menuOpen);
            overlayClickable = menuOpen;
            esp_log("[menu] 鼠标%s", menuOpen ? "捕获（菜单打开，连点已暂停）" : "穿透（菜单关闭）");
        }

        // ============ 统一可见性状态管理 ============
        // ESP / 菜单 / 状态栏 / 自瞄可视化 / 右下角 Toast 任一需要显示时显示覆盖层。
        bool toastActive = toast_active();
        bool hudOn = status_bar_wanted();
        bool aimVisual = aimbot_visual_wanted();
        bool wantVisible = g_espEnabled.load(std::memory_order_acquire) ||
                           menuOpen || toastActive || hudOn || aimVisual;

        // 界面检测：相机/界面状态由 SwapBuffers 钩子在游戏渲染线程每帧更新。
        if (wantVisible) {
            bool guiOpen = false;
            {
                std::lock_guard<std::mutex> lock(g_dataMutex);
                guiOpen = g_cam.ok && g_cam.guiOpen;
            }
            if (guiOpen) {
                if (++guiOpenStreak >= 3) {
                    wantVisible = false;
                } else {
                    // 防抖未确认：保持当前可见性，跳过本帧
                    std::this_thread::sleep_for(std::chrono::milliseconds(4));
                    continue;
                }
            } else {
                guiOpenStreak = 0;
            }
        }

        // 游戏最小化
        if (wantVisible && IsIconic(gameHwnd)) wantVisible = false;

        // 游戏失焦（esp.ini onlyWhenFocused）。前台判定优先严格比较游戏窗口；
        // 若前台句柄瞬时指向同进程其它窗口，用“前台属于本进程”兜底。
        if (wantVisible && g_cfg.onlyWhenFocused) {
            bool focused = (GetForegroundWindow() == gameHwnd);
            if (!focused) {
                DWORD fgPid = 0;
                HWND fg = GetForegroundWindow();
                if (fg) GetWindowThreadProcessId(fg, &fgPid);
                focused = (fgPid == GetCurrentProcessId());
            }
            if (!focused) wantVisible = false;
        }

        // 状态翻转时才操作窗口；已可见时每帧仅重排对齐。
        {
            std::lock_guard<std::mutex> lock(g_overlayLock);
            if (wantVisible) {
                if (!g_overlay.position(gameHwnd)) {
                    if (overlayVisible) { ShowWindow(g_overlay.hwnd(), SW_HIDE); overlayVisible = false; }
                    g_overlayVisible.store(false, std::memory_order_release);
                } else {
                    if (!overlayVisible) {
                        overlayVisible = true;   // position() 内部已 ShowWindow
                        esp_log("[render] 覆盖层显示");
                    }
                    g_overlayVisible.store(true, std::memory_order_release);
                }
            } else if (overlayVisible) {
                ShowWindow(g_overlay.hwnd(), SW_HIDE);
                overlayVisible = false;
                g_overlayVisible.store(false, std::memory_order_release);
                esp_log("[render] 覆盖层隐藏");
            }
        }

        // 空闲降频：ESP/菜单/状态栏/自瞄可视化/Toast 都关时宿主只需 30Hz；
        // 菜单打开恢复 renderHz（跟手），ESP/HUD/自瞄显示时用 60Hz 维持对齐。
        int targetHz = menuOpen ? hostHz
                     : (g_espEnabled.load(std::memory_order_acquire) ||
                        hudOn || toastActive || aimVisual)
                       ? (std::min)(60, hostHz)
                       : 30;
        int hostPeriodMs = 1000 / targetHz;
        if (hostPeriodMs < 4) hostPeriodMs = 4;

        if (hHostTimer) {
            // 相对周期唤醒；负 100ns 单位表示相对时间
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)hostPeriodMs * 10000LL;
            SetWaitableTimer(hHostTimer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(hHostTimer, INFINITE);
        } else {
            Sleep((DWORD)hostPeriodMs);   // 兜底：定时器创建失败时避免忙循环
        }
    }
    if (hHostTimer) CloseHandle(hHostTimer);
    g_overlayVisible.store(false, std::memory_order_release);
    timeEndPeriod(1);
}

// ---- 入口 ----
extern "C" __declspec(dllexport) DWORD WINAPI esp_thread_main(LPVOID) {
    esp_log("[ESP] 线程启动");

    // 立即初始化，不延迟：注入后马上加载配置、找窗口、装钩子、渲染。
    // 手动映射 + GetEnv（不新建线程/不 AttachCurrentThread）已规避注入检测，
    // 无需再靠延迟启动避扫描窗口。
    config_load(g_cfg);
    g_espEnabled = g_cfg.enabled;
    g_activeProfileAtomic.store(g_cfg.activeProfile, std::memory_order_release);
    g_espKeyAtomic.store(g_cfg.espKey, std::memory_order_release);
    g_profileKeyAtomic.store(g_cfg.profileKey, std::memory_order_release);
    esp_cfg_publish();   // 游戏线程从此刻开始只读发布快照
    clicker_apply_settings(g_cfg.clicker);
    aimbot_apply_settings(g_cfg.aim);
    jumpreset_apply_settings(g_cfg.jumpReset);
    clicker_set_settings_changed_callback(on_clicker_hotkey_changed);
    clicker_set_hotkey_toast_callback(on_clicker_hotkey_toast);
    clicker_set_running(g_cfg.clicker.enabled);

    HWND gameHwnd = nullptr;
    for (int i = 0; i < 300; ++i) {
        if (g_stop) break;
        gameHwnd = find_game_window();
        if (gameHwnd) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (g_stop) {
        stealth_finalize_module();
        esp_log("[ESP] 等待窗口期间被停止");
        return 1;
    }
    if (!gameHwnd) {
        stealth_finalize_module();
        esp_log("[ESP] 等待游戏窗口超时");
        return 1;
    }
    esp_log("[ESP] 找到游戏窗口: %p", gameHwnd);
    g_gameHwnd = gameHwnd;   // 供 SwapBuffers 钩子内投影取屏幕尺寸

    g_running = true;

    // 覆盖层的真实鼠标消息回调（WM_LBUTTONDOWN/UP、WM_MOUSEMOVE、WM_MOUSEWHEEL）
    g_overlay.set_input_handler(menu_input_proc, nullptr);

    // 连点线程：不接触 JVM、不 AttachCurrentThread；仅向本进程游戏窗口 PostMessage。
    clicker_start(gameHwnd);

    // 自瞄线程：独立 250Hz 线程 SendInput 相对移动，不接触 JVM。
    aimbot_start(gameHwnd);
    jumpreset_start(gameHwnd);
    smartcrit_start(gameHwnd);

    // 安装 SwapBuffers 钩子：在游戏渲染线程内复用已有 JNIEnv 采集实体数据
    // 与连点器门控状态（canAttack / canPlace），不再创建外部消息通道。
    gl_install_hook();
    // 钩子已装好、宿主已取走导出后再擦 MZ，避免非模块区 PE 扫描。
    stealth_finalize_module();

    // 渲染线程（覆盖层宿主 + Insert 菜单输入）：创建/定位/显隐覆盖层窗口 + 泵消息，
    // 不接触 JVM；绘制由游戏线程在 SwapBuffers 钩子内完成。
    render_loop(gameHwnd);

    // 停止：先停自瞄/连点线程，再还原 SwapBuffers 钩子（阻止游戏渲染线程继续进入本模块）
    g_running = false;
    aimbot_stop();
    jumpreset_stop();
    smartcrit_stop();
    clicker_stop();
    gl_remove_hook();
    esp_log("[ESP] 线程退出（保留覆盖层窗口，避免卸载期 DestroyWindow 竞态崩溃）");
    return 0;
}

extern "C" __declspec(dllexport) void esp_stop() {
    g_running = false;
    g_stop = true;
}
