# MC ESP + 内置连点器（单文件 EXE）

Minecraft 1.20.1 Forge 47.4.10 注入式 **ESP + 连点器**，全部打包进一个
`mc_esp.exe`：运行时把内嵌 DLL 解包到 `%TEMP%`，注入后尝试清理（游戏占用时延迟到重启清理），
不再需要单独分发 `mc_esp.dll` 或 `injector.exe`。

- 注入方式：`CreateRemoteThread + LoadLibraryW`
- ESP 绘制：GDI 透明覆盖层（截图排除，游戏内直绘）
- 连点器移植自 `AutoClicker-main`
- 攻击 / 放置门控逻辑移植自 `MCCombatStatusJni`，但**不发送 UDP / 共享内存**，
  由 DLL 在游戏渲染线程内直接读取并消费

> 自瞄已重新内置（碰撞箱最小纠偏 + 拟人化鼠标移动）；已移除：多倍点击（multi-click）、
> 滚轮点击（scroll-to-click）、外部渲染共享内存（esp_shm）与外部消息传递。

---

## 使用

1. 启动 Minecraft（1.20.1 Forge 47.4.10，64 位 Java），进入世界。
2. 双击或命令行运行 `mc_esp.exe`：
   ```
   mc_esp.exe                自动查找 Minecraft 并注入
   mc_esp.exe -pid <PID>     注入指定 PID
   mc_esp.exe -find          仅查找进程，不注入
   mc_esp.exe -dir <数据目录> 自定义 esp.ini / esp_log.txt 保存目录
   ```
3. 注入成功后按 **`Insert`** 呼出 / 关闭菜单。

`esp.ini` 与 `esp_log.txt` 默认位于 **`%APPDATA%\mc_esp\`**
（通常是 `C:\Users\<用户名>\AppData\Roaming\mc_esp`），首次运行自动创建并生成
`esp.ini`；也可以用 `-dir <数据目录>` 或环境变量 `MC_ESP_DATA_DIR` 指定其他位置。

### Insert 菜单操作

| 输入 | 功能 |
| --- | --- |
| `Insert` | 呼出 / 关闭菜单 |
| 鼠标左键 | 点击标签页 / 行 / 布尔项；拖拽滑块；点面板外关闭菜单 |
| 鼠标滚轮 | 当前页内上 / 下选择项目 |
| 鼠标悬停 | 0.35 秒后显示当前功能说明 |
| `Tab` | 循环切换功能页 |
| `↑` / `↓` | 当前页内选择项目 |
| `←` / `→` | 调整数值 / 循环选项 / 切换布尔项 |
| `Shift + ←/→` | 数值快速调整 |
| `Enter` | 切换布尔项；在热键项目上按 Enter 后按新键绑定 |
| `Esc` | 关闭菜单；绑定热键时清空为未绑定并保存 |

菜单打开期间覆盖层临时截获鼠标，同时自动暂停连点，关闭后恢复鼠标穿透。
鼠标消息由 Overlay 的真实 `WndProc` 接收（`WM_LBUTTONDOWN/UP`、`WM_MOUSEMOVE`、
`WM_MOUSEWHEEL`、`WM_MOUSELEAVE`），不靠 `GetAsyncKeyState` 模拟。

### 功能分页

- **连点**：总开关、左/右键开关、左/右键 CPS 与预设、保持模式、连点热键
- **门控**：攻击门控、放置门控、光标门控、游戏内门控，及各自热键
- **高级**：随机 CPS、随机范围、拟人化节奏与强度、CPS 上限、定时停止
- **ESP**：ESP 开关 / 热键、玩家 / 生物 / 其他过滤、3D 盒、2D 矩形、填充、
  名字、射线、线宽、最大距离、弹射物轨迹、轨迹 tick
- **自瞄**：自瞄开关 / 自瞄开关热键 / 触发模式 / 自瞄键、目标过滤、优先级、
  FOV、距离、平滑度、辅助强度、反应延迟、速度微调、预判 tick、切换冷却、
  瞄准高度、第二目标、二段平滑、稳定度、黏锁、视线检测、自瞄可视化
- **战斗**：反击退（不改包的 jump reset）、Smart 暴击、热键、动作参数
- **系统**：配置方案、方案循环热键

带滑块的菜单项：左/右键 CPS、随机范围、拟人化强度、CPS 上限、停止秒数、
ESP 线宽、ESP 最大距离、轨迹 tick、反击退起跳延迟、Smart 暴击动作冷却、恢复 W。

### 默认热键

| 功能 | 默认按键 |
| --- | --- |
| 菜单 | `Insert` |
| ESP 开关 | `Home` |
| 连点器启停 | 鼠标中键（`VK_MBUTTON`） |
| 攻击门控 | `F6` |
| 放置门控 | `F7` |
| 循环切换 4 套连点方案 | `F8` |
| 自瞄总开关 | `F9` |
| 自瞄键（按住/切换模式） | 鼠标侧键 1（`VK_XBUTTON1`） |
| 反击退 | `F10` |
| Smart 暴击 | `F12` |

通过快捷键开关 ESP / 连点器 / 门控 / 切换方案 / Smart 暴击时，右下角会显示 Toast
（约 2.2 秒）。

游戏内右下角状态栏（HUD）**常态化显示**：进入游戏后无需开启 ESP / 连点器 /
自瞄也会常驻，不再依赖任何模式开关；打开菜单时改由菜单底部状态行显示。
内容包含 `ESP / 连点(实时 CPS) / 自瞄 / 击退 / 暴击 / 攻击 / 放置 / 游戏内外 / 方案`，
状态变化时自动刷新。

---

## 功能

### ESP

- 玩家 / 生物 / 其他实体过滤
- 3D 包围盒（穿墙）、2D 屏幕矩形、半透明填充、名字标签、Tracer
- 线宽、最大距离菜单内实时可调
- 弹射物轨迹（箭 / 雪球 / 末影珍珠）与轨迹预测长度
- 本地与其他玩家弓蓄力预判 + 落点方块标记
- 帧间平滑、聊天界面继续显示、失焦自动隐藏
- `box2d` 此前只存在于 `esp.ini` 但未实现，现已生效

### 自瞄

- **触发模式**：按住左键 / 按住右键 / 按住自瞄键 / 自瞄键切换 / 始终瞄准，
  默认按住左键。松开触发立即停止移动；约 350ms 内重新触发仍可保留目标选择，
  但控制器会重置并重新执行反应延迟，不会携带旧速度或亚计数。
- **碰撞箱最小纠偏**：
  - 获取 FOV / 准星优先级按视线到碰撞箱的最近角计算，箱子擦边即可入选，
    不必准星对准胸口；
  - 未进盒时瞄准预测碰撞箱在 `aimHeight` 高度条带上的最近可达点，只把准星
    拉到能打中，不从第一帧就吸向盒子中心；
  - 进入碰撞箱后记录真实进盒点，再按第二目标过渡到水平中心 / 进盒高度 /
    保持进盒点 / 自定义高度，目标移动时落点随碰撞箱一起更新；
  - **二段平滑**使用真实时间，不依赖渲染帧率；**稳定度**先收敛到约 1px
    或半个最小鼠标计数，再以配置半径作为释放阈值，避免在目标内部反复抢鼠标。
- **拟人化角度域移动**：独立 250Hz 线程按实际时间做加减速和亚鼠标计数累积，
  再通过 `SendInput` 发送。反应延迟改为缓入而不是硬停，并带约 ±18% 抖动；
  大误差快跟、小误差轻吸；偏航误差明显时俯仰略滞后，避免轴对齐折线。
  自动读取 Minecraft `Options.sensitivity`，分辨率、游戏 FOV 和帧率变化
  不会改变基本手感；进盒/释放 FOV 边缘自动降权。
- **辅助强度**（0..10）：0 只选择和显示目标不移动鼠标，6 默认磁吸，10 接近强纠。
- **黏锁**：当前目标只有在明显更差时才切换；短暂越过释放 FOV 或被墙挡住时保留
  目标但停止移动，宽限结束后必须重新进入获取 FOV 才能重新获取。
- **快捷键**：`自瞄总开关热键`（默认 `F9`）与 ESP 开关热键同级，按一下直接
  开/关并写回 `esp.ini`；`自瞄键`由渲染线程热键路径同步（与 Insert/F8
  同一套检测），支持按住与切换两种模式，切换时有 Toast 提示；总开关未打开时
  第一次按自瞄键会自动启用。
- **目标选择**：玩家 / 生物 / 其他实体过滤；准星最近 / 距离最近 / 血量最低三种优先级；
  获取 FOV 与约 1.18x 的释放 FOV 分离，边缘平滑降权，目标切换带显著性阈值。
  准星最近在角距相同时优先更近的目标。
- **反透视**：默认只获取视线可达目标（每帧最多检测 8 个候选）；当前目标被墙挡住
  有 180ms 连续性宽限，但宽限期间辅助倍率为 0，不会穿墙移动。
- **预判**：JNI 动量与位置差分融合后再减去自身速度，按相对速度外推 0..20 tick；
  近战（<4 格）强制关闭。跳跃不加竖直提前（不抬准星），下落保留部分竖直提前。
- **可视化**：可选目标点 / 准星到目标瞄准线 / 屏幕中心 FOV 圈，
  并在目标旁显示名字与血量；默认关闭，HUD 仍显示待机 / 搜索 / 跟随 / 进盒状态。
- 菜单打开、系统光标可见或游戏未在前台时自动暂停自瞄。

### 反击退（jump reset，不改包）

**不要丢包、也不要延迟速度包。** 服务器已经按击退模拟了你的位置，客户端若不
立刻应用同一份速度，就会和服务器对不上，于是出现“数据包异常”。

现在的做法：速度包照常执行。挂钩 `Minecraft.tick` 入口（排队包已经处理完、
`travel` 还没跑，`onGround` 仍是上一拍）。以一次完整的受击 episode 记录状态：
若本地玩家在地面且仍在有效受击等待窗口内，调用原版 `jumpFromGround()`；若被击后
已经飞起，则等落地后再尝试一次，超时自动放弃。

- 地上被打：本 tick 先应用击退速度，再跳，然后才位移
- 空中被打：不改击退；在可配置等待窗口内落地后再跳一次，同一次受击不会重复跳
- 水中 / 飞行 / 乘载 / 菜单 暂停
- 默认关闭，热键 `F10`；起跳延迟建议 **0**
- 这减的是落地摩擦和跳跃对击退的影响，不是无击退

### Smart 暴击（只处理下落时的疾跑）

Smart 暴击**不会自动跳起，也不修改攻击包**。高版本中，暴击需要攻击发生时不处于
疾跑状态，因此本功能只在以下条件同时满足时处理移动输入：

- 玩家已经离地并处于下落阶段（优先读取 `fallDistance`，缺失时使用垂直速度兜底）
- 默认要求仍在受击窗口内，匹配“被击飞后下落卡暴击”的操作；也可关闭该限制
- 攻击意图存在（真实左键，或连点器保持模式正在攻击）
- 默认要求准星命中存活且可攻击的目标
- 玩家当前仍处于疾跑/前进状态

触发后默认优先**短点 S**，这样不会夺取用户对 W 的控制权；如果选择“松 W”，则只在
用户确实按着 W 时发送松开，并在攻击结束/落地后按条件恢复。也可以在菜单中强制选择
“松 W”或“点 S”。一次攻击窗口只处理一次，松开攻击或落地后才允许下一次动作，避免无目标时误松移动键。
默认热键为 `F12`，默认仅受击下落模式开启。

### 连点器

- 4 套配置方案，菜单切换或按 `F8` 循环切换，各自独立保存
- 左右键独立连点，CPS 独立可调（0.1 CPS 精度）
- 6 / 10 / 15 / 20 / 30 / 40 CPS 快捷预设
- 保持模式：无需按住鼠标即可连点
- 随机 CPS 波动（±1..±5）
- 拟人化节奏：均匀 / 双击连招 / 呼吸波动 / 疲劳递减，强度 1..5
- CPS 上限（20..500）、定时自动停止
- 光标门控：光标可见（背包 / 聊天 / 菜单）时暂停
- 游戏内门控：`player == null`（主菜单 / 加载中）时暂停
- 仅可攻击时左键连点、仅手持方块时右键连点

攻击门控判定与 `MCCombatStatusJni` 的 `forge1201` 映射一致：

```
canAttack = hitResult.getType() == ENTITY
         && target instanceof LivingEntity
         && target.isAlive()
         && target != 本地玩家
         && target.isAttackable()

canPlace  = player.getMainHandItem().getItem() instanceof BlockItem
```

---

## 本地保存

所有设置保存在 `data_directory()` 目录下的 `esp.ini`（UTF-8，首次运行自动生成）：
默认 `%APPDATA%\mc_esp\`，可通过 `-dir` / `MC_ESP_DATA_DIR` 覆盖。
菜单修改、滑块拖动结束、快捷键开关 ESP / 连点器 / 门控 / 切换方案都会立即写回；
4 套方案分别保存在 `[clickerProfile1]`..`[clickerProfile4]`。

---

## 性能

- 菜单使用离屏像素缓存：静态时每帧只 `memcpy` 面板区域。
- 常态 HUD 下 SwapBuffers 每帧只读取相机（维持 HUD 与 GUI 显隐判断）；
  ESP / 自瞄 / 连点器门控全关时不采集实体，仍无逐实体 JNI 开销。
- 门控状态只在“连点器运行且相关门控开启”时每 5ms 读一次 JNI。
- 实体预投影数据从游戏线程到绘制线程改用 `swap`，不再每帧复制两个 `vector`。
- 宿主线程动态频率：菜单打开用 `renderHz`（默认 120），ESP / HUD / 自瞄可视化
  显示用 60Hz，全部关闭时降到 30Hz。
- 自瞄鼠标移动由独立 250Hz 线程执行，不占用游戏渲染线程；实体生命值/速度仅在
  自瞄触发时额外读取。
- 右下角状态栏采用离屏缓存 + 内容签名：静态时只 `memcpy` 小区域并跳过
  `UpdateLayeredWindow`，ESP/连点状态变化时才重画。
- `renderHz` 使用 Win10 高精度可等待定时器，避免 `Sleep(8)` 被系统按 15.6ms
  节拍合并回 60Hz。

---

## 构建

环境：Windows + MinGW-w64 x86_64 g++（本项目开发环境为 GCC 15.2）。

```bat
build.bat
```

产物：**`mc_esp.exe`**（单文件）。

构建过程：`build_tmp\mc_esp.dll`（中间 payload）→ `build_tmp\bin2h.exe` 转成
`build_tmp\payload.h` → 编译进 `loader\loader.cpp` 得到 `mc_esp.exe`。
`build_tmp\` 为编译中间目录，已加入 `.gitignore`。

`include\` 内为 JNI / JVMTI 头文件；DLL 不链接 `jvm.dll`，运行时通过
`JNI_GetCreatedJavaVMs` 动态定位 JVM。

### 冒烟测试（无需 Minecraft / JVM）

```bat
g++ -O2 -std=c++17 -static-libgcc -static-libstdc++ -s -o tools\smoke_host.exe tools\smoke_host.cpp -luser32
tools\smoke_host.exe

g++ -O2 -std=c++17 -static-libgcc -static-libstdc++ -s -Iinclude -Iinclude\win32 -o tools\smoke_mouse.exe tools\smoke_mouse.cpp src\common.cpp src\overlay.cpp -luser32 -lgdi32
tools\smoke_mouse.exe

g++ -O2 -std=c++17 -static-libgcc -static-libstdc++ -s -o tools\smoke_target.exe tools\smoke_target.cpp -luser32
tools\smoke_target.exe
mc_esp.exe -pid <smoke_target 打印的 PID> -dir build_tmp\smoke_data
```

---

## 目录结构

```
.
├── build.bat                一键构建单文件 mc_esp.exe
├── mc_esp.exe               单文件自注入 EXE（构建产物）
├── include/                 JNI/JVMTI 头文件
├── loader/
│   └── loader.cpp           单文件加载器：解包 payload + 目录握手 + 注入
├── src/
│   ├── aimbot.h/.cpp        自瞄：碰撞箱最小纠偏 + 拟人化鼠标移动线程
│   ├── jumpreset.h/.cpp     反击退：不改包，带 episode/落地等待的 jump reset
│   ├── smartcrit.h/.cpp     Smart 暴击：下落时松 W / 点 S 取消疾跑
│   ├── common.h/.cpp        宽路径、日志、esp.ini 读写
│   ├── clicker.h/.cpp       连点器核心（PostMessage + 拟人化节奏）
│   ├── dllmain.cpp          DLL 入口 / PEB 隐藏 / 加载器目录握手
│   ├── esp.cpp              主循环 + Insert 菜单 + 覆盖层宿主
│   ├── glrender.h/.cpp      gdi32!SwapBuffers 钩子
│   ├── jvm.h/.cpp           JVM 附加 / 符号解析 / 实体与战斗状态采集
│   ├── math3d.h             3D 投影
│   ├── overlay.h/.cpp       GDI 透明覆盖层绘制
│   └── tebtest*.cpp         TEB / 线程起点伪装验证小程序（不参与构建）
└── tools/
    ├── bin2h.cpp            DLL -> payload.h 转换工具
    ├── smoke_host.cpp       中间 DLL 直接加载冒烟测试
    ├── smoke_mouse.cpp      真实鼠标消息冒烟测试
    └── smoke_target.cpp     单文件 EXE 注入目标冒烟测试
```

---

## 配置

`mc_esp.exe` 启动时从数据目录读取 `esp.ini`（默认 `%APPDATA%\mc_esp\`）；
不存在时自动生成默认配置。
默认：**ESP 关闭**、**左右键连点开启**、**连点器总开关关闭**、**自瞄关闭**、
**反击退关闭**、**Smart 暴击关闭**。
自瞄默认采用 70° 获取 FOV、32 格、平滑度 5、辅助强度 6、胸口高度，
进入碰撞箱后过渡到自定义高度中心；可视化默认关闭。

- `[esp]`：ESP 渲染参数；`menuKey` 菜单键、`espKey` ESP 快捷键；
  `maxDistance / box3d / box2d / nameTags / tracer / filledBox / lineWidth /
  showPlayers / showMobs / showOthers / showTrajectory / trajectoryTicks /
  renderHz` 等。
- `[clicker]`：当前激活方案、`profileKey`（方案循环热键）。
- `[clickerProfile1]`..`[clickerProfile4]`：4 套连点器方案槽，含
  `inGameGate`（游戏内门控）。
- `[aim]`：自瞄开关、总开关热键、触发模式与热键、目标过滤、优先级、FOV、
  距离、平滑度、反应延迟、速度微调、预判 tick、切换冷却、第二目标、
  二段平滑、稳定度、辅助强度、瞄准高度、黏锁、可视化与视线检测。
- `[jumpReset]`：反击退开关、热键、起跳延迟、受击后落地等待窗口。
- `[smartCrit]`：Smart 暴击开关、热键、松 W / 点 S 方式、目标与受击限制、动作冷却、W 恢复缓冲。
- `[colors]`：ESP / 自瞄颜色。

数值范围：

- 左右键 CPS：0.5..50（`cpsLeft10` / `cpsRight10` 为 CPS×10）
- `cpsMax`：20..500
- `randomRange`：1..5
- `humanizeMode`：0 均匀 / 1 双击 / 2 呼吸 / 3 疲劳
- `humanizeLevel`：1..5
- `autoStopSeconds`：1..3600
- ESP 最大距离：10..500
- ESP 线宽：1..5
- 轨迹 tick：5..63
- 自瞄 FOV：10..180 度（全角）
- 自瞄距离：5..200 格
- 自瞄平滑度：1..10（角度域响应）
- 自瞄反应延迟：0..300 ms
- 自瞄速度微调：0.5..2.0（游戏灵敏度自动读取）
- 自瞄预判：0..20 tick（相对速度；下落可带竖直，跳跃不抬准星）
- 自瞄二段平滑：1..10
- 自瞄稳定度：0..30 px（释放半径）
- 自瞄辅助强度：0..10
- 自瞄瞄准高度：45..80（碰撞箱底部向上百分比）
- 反击退起跳延迟：0..150 ms（0 = 当 tick jump reset）
- 反击退落地等待：200..2500 ms
- Smart 暴击动作冷却：100..1000 ms
- Smart 暴击恢复 W：0..250 ms
- Smart 暴击击飞窗口：250..1500 ms

---

## 安全说明

- DLL 会在 DllMain 中从 PEB 模块链表隐藏自身，并使用 `RtlUserThreadStart`
  伪装线程起点；ESP / 连点器门控数据采集在游戏自己的渲染线程内完成
  （`gdi32!SwapBuffers` 钩子 + 复用已有 JNIEnv），不新建附加到 JVM 的线程。
- 连点线程只向本进程的游戏窗口 `PostMessage`，不接触 JVM。
- 本项目仅供学习与技术研究。注入类工具可能违反部分服务器规则，请自行评估
  使用环境与账号风险。

## License

MIT
