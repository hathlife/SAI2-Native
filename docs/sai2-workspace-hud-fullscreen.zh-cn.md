# SAI2 工作区顶栏注入、圆角安全区与原生全屏模式设计说明

语言：[English](sai2-workspace-hud-fullscreen.en.md) · **简体中文** · [日本語](sai2-workspace-hud-fullscreen.ja.md) · [Русский](sai2-workspace-hud-fullscreen.ru.md)

本文档说明 SAI2-Native 在 Android 端采用的工作区布局与窗口呈现架构：将宿主壳控件可选注入 SAI2 原生 SFL **「其他 (`其他(O)`)」** 菜单、Android API 29–36 挖孔与圆角屏幕安全区策略、SAI2 原生 **「窗口 → 全屏模式 (`0 / 1 / 2`)」** 的 Win32/SFL HLE 支持，以及正常退出与异常恢复生命周期契约。

## 1. 方案总览

为了在平板/手机上最大化绘画工作区，同时保留完整宿主壳能力（输入法、手写笔映射、语言切换、诊断、证书导入）并保证圆角屏下四角控件不遮挡，仓库采用融合架构（方案 1）：

1. **双模式宿主顶栏（SFL「其他」菜单注入 + Kotlin 双栏回退）：** 当通过 SHA-256 校验的 SAI2 profile 提供 `sfl_other_menu_id` 时，用户可隐藏 Android Kotlin 顶部工具栏与底部状态条，直接在 SAI2 原生 **其他** 菜单中调用全部宿主功能；未匹配 profile、设备身份未就绪或异常退出时自动 fail closed 回退到 Kotlin 顶/底栏。
2. **四角圆角与挖孔安全区（`DisplaySafeAreaPolicy`）：** 兼容 API 29+ 挖孔与 API 31+ 硬件圆角半径，采用 `ceil(R × 0.42)` 安全内缩，确保 SAI2 在所有窗口状态下四角控件均完整可见且不压系统边缘手势区。
3. **完整支持 SAI2 原生 `窗口 → 全屏模式`（`0 → 1 → 2 → 0`）：** 一阶全屏隐藏冗余 Win32 标题栏与右上红 `×`，同时保留顶部的 SFL 菜单栏（`文件 ... 其他`）直接可点；二阶全屏进一步隐藏菜单栏实现纯画布，进入时弹出本地化退出提示 Toast，并配套 Android 返回键逃生弹窗（**「退出全屏模式」** / **「显示顶部工具栏」**）。
4. **正常退出回桌面与异常恢复：** 顶栏注入模式下，通过 `文件 → 退出` 或右上红 `×` 正常关闭 SAI2 时自动刷盘 SAF 租约并干净退出回系统桌面；异常退出时自动恢复 Kotlin 顶/底栏便于重启和查看诊断。

## 2. SFL「其他」菜单注入与运行层边界

### 2.1 Profile 门控与 Fail-Closed 保障

宿主菜单注入严格按 PE 指纹门控，绝不对未知版本猜测菜单 ID：

- `apps/sai2/profiles/` 下经 `TimeDateStamp`、`SizeOfImage` 与 SHA-256 校验的 profile 显式声明 `sfl_other_menu_id` 以及只读 `SYSTEMAX-WININFO` 全屏观察字段（`sfl_wininfo_flags_offset=0xdc`、`sfl_wininfo_fullscreen_flag_mask=0x02`、`sfl_wininfo_fullscreen_offset=0xe2`）：
  - Alpha **2026-12-06**（`apps/sai2/profiles/sai2_6b1540f5.json`）：`0x200a8`
  - Alpha **2026-12-21**（`apps/sai2/profiles/sai2_6b28887b.json`）：`0x200aa`
- `apps/sai2/overrides.cpp` 校验 `sfl_other_menu_id` 位于 `0x20000..=0x27FFF`，并在 profile 摘要日志中输出 `sfl=matched+fs menu=matched(0x...)`。
- 若无匹配 profile 或字段缺失/非法，`recomp::apps::is_application_host_menu_supported()` 返回 `false`，自动隐藏 **「隐藏顶栏」** 按钮并保持 Kotlin 顶/底栏显示。

### 2.2 通用运行层边界与 SAI2 适配实现

- **通用运行层边界（`runtime/include/application_runtime.hpp`）：** 仅暴露与应用无关的数据结构与接口（`recomp::host::HostMenuEntry`、`HostMenuActionCallback`、`is_application_host_menu_supported`、`configure_application_host_menu`、`set_application_host_menu_action_callback`、`notify_application_desktop_metrics_changed`、`is_application_fullscreen_chrome_hidden`、`get_application_fullscreen_chrome_hidden_enter_generation`），不向 `runtime/` 泄漏任何 SFL 或 SAI2 私有细节。Android Kotlin 侧同样通过镜像的 `RecompTargetHostAdapter` 边界保持 `android/app/src/main/kotlin/com/recomp/host/` 目标中立，SAI2 专属菜单/证书/工具槽适配逻辑隔离在 `apps/sai2/android/kotlin/com/recomp/host/sai2/`（`Sai2TargetHostAdapter`）。
- **SAI2 应用侧 SFL 适配（`apps/sai2/sai2_sfl_layout.hpp`、`apps/sai2/sai2_win32_iat_hle.cpp`）：**
  - 划定独立命令 ID 区间：`0x28100..=0x281EF`（动作项）、`0x281F0..=0x281FD`（二级子菜单）、`0x281FE`（分隔线），与 SAI2 内建命令（`0x20000..0x20FFF`）及 `sai2-plugin-framework` 命令段（`0x28000..0x280FF`、`0x29001`）完全不重叠。
  - 通过 SFL 的 `SetMenuInfo(MIM_MENUDATA)` 类别标记精准识别 **其他** 菜单，在 `WM_INITMENUPOPUP (0x0117)` 时幂等重建宿主区块；在调用 `WindowManager::send_message` 前预先捕获 `wParam`（避免 `call_guest_from_host` 共用 `t_current_ctx` 时被 Guest `WndProc` 覆盖易失寄存器 `R8/R9`）。
  - 自动将文案中的 `&` 转义为 `&&`，使用 SFL 原生深色复选框哨兵值（`hbmpItem = 3` + `MFS_CHECKED`）渲染勾选状态，在 `GetMenuItemCount` 期间保持二级子菜单句柄稳定，并在 `DestroyMenu` 时清理宿主子菜单。
  - 在 `u32_PostMessageW` / `u32_SendMessageW` 中拦截完整 32 位 `WM_COMMAND (0x0111)` `wParam`（`0x28100..=0x281EF`），通过 JNI `RecompNativeBridge.onHostMenuAction` 异步切回 Android UI 线程执行。

### 2.3 注入菜单条目列表

| 菜单项 | 二级子菜单 | 说明 |
|---|---|---|
| 切换软键盘 | — | 显示/隐藏 Android 系统软键盘 |
| 手写笔按键映射 | — | 打开侧键 / 物理橡皮擦端 / 备用工具槽设置弹窗 |
| 语言 ▸ | `English`、`日本語`、`简体中文`、`繁體中文` | 勾选当前生效语言；切换后干净重启进程生效 |
| 运行时诊断 | — | 弹出实时自检与运行遥测对话框 |
| 添加 / 更换证书 | — | 调起 SAF 文件选择器导入 `.slc` 证书 |
| 重启 SAI2 | — | 刷盘 SAF 租约并在全新进程中重启 SAI2 |
| *(分隔线)* | — | 区分工具项与壳层视图切换 |
| 显示顶部工具栏 | — | 复选框条目，一键恢复 Kotlin 顶/底栏布局 |

## 3. 圆角与挖孔屏幕安全区

### 3.1 API 29–36 兼容策略（`DisplaySafeAreaPolicy.kt`）

- **Edge-to-Edge 强制就绪：** 在 API 30+ 始终调用 `window.setDecorFitsSystemWindows(false)`（确保 `targetSdk = 34` 运行在 Android 15/16 上也能收到真实物理边距），并将 `OnApplyWindowInsetsListener` 挂在 `window.decorView`。
- **多源硬件边距合并：**
  - **API 29–30：** 合并 `WindowInsets.displayCutout` 与 `Display.cutout`。
  - **API 31–36：** 额外合并 `WindowInsets.getRoundedCorner(...)` 与 `Display.getRoundedCorner(...)` 的四角半径（`TOP_LEFT`、`TOP_RIGHT`、`BOTTOM_LEFT`、`BOTTOM_RIGHT`）。
- **内缩计算公式：** 对半径 `R` 取 `roundedCornerChordInset(R) = ceil(R × 0.42)`，略大于纯圆 45° 切点 `(1 - √2/2) × R ≈ 0.293 R`，兼容平板连续曲率（超椭圆）圆角并留出轻微视觉余量。
- **双模式边距分配：**
  - **Kotlin 双栏显示时：** 由顶栏和底栏吸收上下圆角安全距（`surfaceTop = 0`、`surfaceBottom = 0`），`surfaceLeft/Right` 仅保留挖孔安全距，避免左右浪费空间。
  - **顶栏注入（隐藏 Kotlin 栏）时：** `surfaceContainer` 四周统一应用 `max(cutout, ceil(R × 0.42))`。以参考平板 `3392×2400`（`R = 78 px`）为例，四周各内缩 `33 px`，获得 `3326×2334` 有效工作区（较旧双栏 `2216 px` 高度增加 `+118 px`），左上菜单、右上红 `×`、左下笔刷列表和右下内存/磁盘占用条均无遮挡。

### 3.2 动态尺寸切换与坐标一致保障

切换显示/隐藏 Kotlin 顶栏时，`SurfaceView` 会在线改变尺寸而无需重启 SAI2。三项机制保证画面与笔触不偏移：

1. **BLAST 缓冲区几何追踪（`runtime/src/core/android_jni_bridge.cpp`）：** Android 16 BLAST `SurfaceView` 在尺寸变化后，`ANativeWindow_getWidth/Height` 会立即返回新视图尺寸，但底层缓冲仍可能锁定在旧的 `ANativeWindow_setBuffersGeometry` 尺寸。`nativePresentToSurface` 显式追踪上次提交的 `(ANativeWindow*, width, height)`，变化时必定重设缓冲几何，避免 SurfaceFlinger 纵向拉伸或底栏被裁出屏幕。
2. **Guest UI 线程安全点重排（`apps/sai2/sai2_win32_iat_hle.cpp`）：** `nativeResizeCanvas` 仅置原子标记并投递 `WM_NULL` 唤醒消息泵，由 Guest 线程在 `u32_GetMessageW` / `u32_PeekMessageW` 中执行 `apply_pending_primary_desktop_resize()`，绝不在 Android UI 线程直接调用 Guest `WndProc`。
3. **WinTab 逻辑桌面实时重缩放（`runtime/include/wintab_hle.hpp`）：** `WinTabManager::set_logical_desktop(w, h)` 同步更新已打开 `WinTabContext::lc` 的范围字段（`lcInExtX/Y`、保号 `lcOutExtX/Y`、`lcSysExtX/Y`），避免切换顶栏后笔悬浮/落笔 Y 坐标偏移。

## 4. SAI2 原生 `窗口 → 全屏模式` 支持（`mode 0 / 1 / 2`）

### 4.1 原生三态循环机制

SAI2 的 **窗口 → 全屏模式**（命令 ID `0x201aa`，默认快捷键 `F11`）在 `SYSTEMAX-WININFO+0xe2` 上按 `0 → 1 → 2 → 0` 循环切换，且由 SAI2 自身持久化记忆：

| 状态 (`WININFO+0xe2`) | 标题栏 & 右上红 `×` | SFL 菜单栏 (`文件 ... 其他`) | 工作区表现 |
|---|---|---|---|
| `0`（普通最大化） | 显示 | 显示 | 带外扩隐形侧边框（`-frame_x`）的标准最大化窗口；四角均落入安全区 |
| `1`（全屏一阶） | **隐藏** | **保留并顶至画布顶部** | 额外释放约 `40 px` 标题栏高度，同时 `其他` 注入菜单仍可直接点开；窗口精确贴合 `(0, 0, W, H)` |
| `2`（全屏二阶） | **隐藏** | **隐藏** | 极致纯画布（`client_rect.top == 0`），面板随「显示所有操作面板」折叠；通过返回键或 `F11` 退出 |

### 4.2 关键 Win32 / SFL HLE 修复

打通 `0 → 1 → 2 → 0` 需要 4 处 HLE 行为与真实 Windows/SFL 对齐：

1. **保留 `SYSTEMAX-WININFO+0xc0` 的 `WS_MAXIMIZE`（`apps/sai2/sai2_win32_iat_hle.cpp`）：** `sfl_sync_primary_caption_controls()` 仅剥离 `WS_MINIMIZEBOX | WS_MAXIMIZEBOX`（反汇编证实 SFL 的 `WM_NCCALCSIZE` / `WM_NCPAINT` 仅凭这两位绘制最小化/最大化按钮），保留 `WS_MAXIMIZE` 位，使 `SflSetFullScreenMode` 正确记录 `was_maximized` 并走 `SetWindowPos(..., 0x3f)` 而非空转的 `ShowWindow(SW_SHOWMAXIMIZED)`。
2. **派发 `WM_WINDOWPOSCHANGING (0x0046)`（`runtime/src/gui/user32_wm.cpp`）：** `WindowManager::set_window_pos` 在变更窗口位置/尺寸前发送 `WM_WINDOWPOSCHANGING`（未设 `SWP_NOSENDCHANGING` 时），并尊重 SFL 改写后的精确矩形，不再强行覆写 `-frame_x` 边框外扩。
3. **`SWP_FRAMECHANGED` 客户区变更时触发 `WM_SIZE` / `WM_MOVE`（`runtime/src/gui/user32_wm.cpp`）：** 当外框尺寸不变但 `WM_NCCALCSIZE` 改变了 `client_rect`（如 `mode 1 → mode 2` 菜单栏高度归零）时，在 `WM_WINDOWPOSCHANGED` 中清除 `SWP_NOSIZE` / `SWP_NOMOVE`，确保 `DefWindowProcW` 正常派发 `WM_SIZE` 通知子面板重排。
4. **启动持久化全屏坐标对齐（`runtime/src/gui/user32_wm.cpp`）：** `move_window` 在 `WM_NCCALCSIZE` 返回无边框 `client_rect.left == 0` 且窗口仍处于 `x < 0` 时，自动吸附回 `(0, 0, desk_w, desk_h)`。

### 4.3 二阶全屏（`mode 2`）进入提示与触屏逃生入口

在无物理键盘的平板上进入 `mode 2` 后，SFL 顶部菜单栏也会隐藏，因此同时提供进入提示与保底退出入口：

- `RecompNativeBridge.nativeIsPrimaryMenuBarHidden()` 优先基于 profile 校验后的只读 `SYSTEMAX-WININFO` 字段（`+0xdc` 全屏能力位与 `+0xe2` 低四位状态，无需任何 lifter hook）判断二阶全屏，未匹配 profile 时 fail-closed 回退到纯 Win32 客户区几何（主窗口非空且 `client_rect.left == 0 && client_rect.top == 0`）。
- `RecompNativeBridge.nativeGetFullscreenStage2EnterGeneration()` 暴露无锁上升沿代际计数（覆盖运行中 `1 → 2` 切换、经典主题、`SC_RESTORE` 复位与冷启动持久化二阶全屏）；每次上升沿触发时，`RecompGameActivity` 弹出四语言退出提示 Toast（`recomp_toast_fullscreen_mode2_hint`，覆盖 `en`、`ja`、`zh-rCN`、`zh-rTW`）。
- 只要 Kotlin 顶栏已隐藏 **或** 处于菜单栏隐藏的二阶全屏，按 Android **返回键** 都会弹出多语言恢复对话框，按需提供 **「退出全屏模式」**（发送 `VK_F11`）与 **「显示顶部工具栏」** 按钮。
- 外接键盘同时转发 `KEYCODE_F11 → VK_F11 (0x7A)`。

## 5. 退出生命周期与异常恢复契约

由 `HostChromeSettings.kt`（配合 `Sai2TargetHostAdapter.kt`）统一判定：

- **顶栏注入模式 + 用户正常退出（`文件 → 退出` 或红 `×`，生命周期状态 `2` 且非语言切换中）：** 自动刷盘 SAF 租约、调用 `finishAndRemoveTask()` 并干净结束进程返回桌面（避免单次生效的重编译 PE `.data/.bss` 全局状态被复用）。
- **Kotlin 双栏回退模式 + 用户正常退出：** 留在宿主 Activity 并恢复 **「启动 SAI2」** 按钮，点击时于新进程重新启动。
- **异常退出/崩溃（状态 `3`）、机器身份未就绪或 profile 不支持：** 自动显示 Kotlin 顶/底栏，确保 **「重启 SAI2」** 与 **「诊断」** 始终可达。

## 6. 已评估但未作为默认项的备选方案记录

实机评估中同时对比了两种更窄的备选方案：

- **仅左右按满半径 `R` 留黑柱、上下贴边（强制 `mode 1`）：** 在 `3392×2400 (R = 78)` 上分辨率为 `3236×2400`，面积留存率（`95.4%`）并未高于四周 `33 px` 方案，反而出现明显左右宽黑边，且菜单栏与底栏贴死系统上下手势区，同时破坏 SAI2 自身的全屏偏好记忆。
- **锁定 `mode 0` + 关闭圆角避让 + 清除 `WS_SYSMENU` 屏蔽右上红 `×`：** 在参考平板上可铺满 `3392×2400` 且靠 `mode 0` 标题栏缓冲左上圆角，但顶部 `~40 px` 标题栏退化为纯只读装饰条（净画布高度与方案 1 的 `mode 1` 几乎持平），上下贴边易误触 Android 系统手势，放弃了原生 `mode 1 / 2`，且在大圆角小屏设备上泛化性较弱。

因此保留当前融合架构：四周 `DisplaySafeAreaPolicy` 安全区 + 完整原生 `窗口 → 全屏模式`（`0 / 1 / 2`）+ SFL「其他」菜单注入。

## 7. 自动化测试与真机验证覆盖

- **C++ 运行时与 HLE 单测（`tests/gui_p2a_tests.cpp`）：**
  - `test_sfl_host_menu_injection_and_desktop_resize`：覆盖 `WM_INITMENUPOPUP` 注入、Guest 破坏 `R8/R9` 回归、`&` 转义、二级 `Language` 子菜单句柄稳定性、`WM_COMMAND` 拦截/放行、`WinTabManager::set_logical_desktop` 实时重缩放与安全点桌面调整。
  - `test_fullscreen_windowposchanging_and_framechanged`：覆盖 `WM_WINDOWPOSCHANGING` 矩形改写、`SetWindowPos(..., 0x3f)` 驱动的 `mode 0 → 1 → 2 → 0` 循环、`SWP_FRAMECHANGED` 客户区变化触发 `WM_SIZE`，以及 `apply_sai2_sfl_virtual_style_policy` 保留 `WS_MAXIMIZE`。
  - `test_fullscreen_stage2_enter_generation_and_profile_fallback`（`[FULLSCREEN-STAGE2-HINT]`）：覆盖只读 `WININFO+0xdc/+0xe2` 二阶全屏上升沿计数、冷启动持久化 `mode 2`、`SC_RESTORE` 复位及未匹配 profile 时的 Win32 `client.top: >0 → 0` 回退。
- **Profile 与边界校验测试（`tests/test_sai2_profiles.py`）：** 校验已维护 profile 的 `sfl_other_menu_id` 与 `WININFO` 全屏字段、非法字段 fail-closed 行为，以及通用 Kotlin 宿主层零 SAI2 耦合守卫。
- **Kotlin 纯策略测试：** 校验 `DisplaySafeAreaPolicy`（API 29–36 挖孔与圆角内缩）及 `HostChromeSettings` 显隐/退出真值表。
- **真机 ARM64 回归：** 9/9 ARM64 套件全绿（`fail_mask = 0x0`，`BENCH_OK` 像素哈希 `0x3C979C9DB88FA157`），并在参考 Android 16 平板（`OPD2413`）实测通过。
