# RA3-Native 旧 runtime ↔ SAI2 x64 runtime 概念映射

语言：[简体中文](x64-runtime-concept-map.zh-cn.md) · [English](x64-runtime-concept-map.en.md) · [Русский](x64-runtime-concept-map.ru.md) · [日本語](x64-runtime-concept-map.ja.md)

本文是命名与职责的**溯源表**，不是兼容层 API 文档。

## 1. 范围与读法

- 旧侧指从 RA3-Native 继承、留在 `runtime/*.cpp` 与 `runtime/*.h` 的 x86→ARM64 runtime，以及它的 `runtime/third_party/`。
- 新侧指 SAI2 x64 重编译与 Win32/WinTab HLE，位于 `runtime/include/` 和 `runtime/src/`；SAI2 专用 HLE、profile/LPK 适配器、窗口策略和输入策略位于 `apps/sai2/`。两者由顶层 `CMakeLists.txt` 构建。
- 快照基线：RA3-Native `origin/main` = `420f4bf`，本表编写时 `feature/x64-base` = `fe64cf3`。当时 `git diff --name-status origin/main..HEAD -- runtime` 对新 runtime 只有新增文件，没有修改或删除继承的 `runtime/*.cpp` / `runtime/*.h`。
- 架构迁移更新：
  - **2026-12-24（`9da4c51`）：** SAI2 专用 Win32/WinTab HLE、窗口策略、profile/LPK 适配与输入策略已迁入 `apps/sai2/`；runtime 通过 `runtime/include/application_runtime.hpp` 调用应用层。重复的旧 `sai2_base_abi.hpp` 已退役，通用 Guest 范围校验归入 `recomp_helpers.hpp`。
  - **2026-12-29（`ffc471d`）：** Android Kotlin 侧建立了与 C++ 对称的 `RecompTargetHostAdapter` 边界，将 SAI2 专属宿主壳逻辑（`Sai2TargetHostAdapter`、`Sai2CertificateManager`、`Sai2StylusSlotOverrideUi`、`StylusSlotOverrideSettings`）隔离迁入 `apps/sai2/android/kotlin/com/recomp/host/sai2/`。继承的旧侧仍保持冻结。
- 对应强度：
  - **概念对应**：职责相近，但类型、位宽、线程模型或调用约定可能不同。
  - **职责拆分/扩展**：旧侧一个文件或命名空间，在新侧重构成多个模块。
  - **新侧独有**：旧 RA3 runtime 没有等价功能，不应寻找同名函数来硬配。

主表可以双向读取：从左到右回答“RA3 的这段逻辑在 x64 侧去哪了”，从右到左回答“这段新代码在沿用哪个旧概念”。第 3 节另给新→旧快速索引。

## 2. 双向主表

### 2.1 执行模型、Guest 内存与模块

| 概念 | RA3-Native 旧 runtime | SAI2 x64 runtime | 对应关系与边界 |
|---|---|---|---|
| Guest 地址窗口与页提交 | `runtime/guest.h`：`namespace guest`、`base`、`init()`、`commit(addr,size)`、`host(addr)` | `runtime/include/guest_vma.hpp`：`recomp::mem::GuestVmaManager`、`virtual_alloc/free/protect/query`、`VmaRegion`、`MemoryBasicInformation64` | **概念对应/扩展**。旧侧是32位 Guest、约 4 GiB 窗口的直接提交；新侧是64位、低39位受限 VA 的保留/提交/保护/查询管理器。 |
| Guest 内存读写 | `runtime/guest.h`：`guest::load<T>(uint32_t)`、`guest::store<T>(uint32_t,T)`；`runtime/cpu.h` 的 `G8/G16/G32/S8/S16/S32` | `runtime/include/recomp_helpers.hpp`：`recomp::mem_r<T>(uint64_t)`、`mem_w<T>`、`mem_r_probed/mem_w_probed` | **概念对应**。寻址宽度由32变64，并增加故障探测路径；不要将旧宏或函数整体改名为新模板。 |
| 重编译函数的机器状态 | `runtime/cpu.h`：`struct CPU`、`struct X128`、`using LiftedFn = void (*)(CPU*)` | `runtime/include/recomp_helpers.hpp`：`struct CPUContext`、`using RecompFn = void (*)(CPUContext*)` | **直接概念后继，非布局兼容**。旧侧是32位通用寄存器、x87/MMX/XMM 状态；新侧是 Win64 GPR/RIP/RFLAGS/XMM 等显式状态。两侧名字有意保留差异。 |
| Windows 展开上下文 | `runtime/cpu.h` 中仅有无展栈语义的 `GuestLongjmp` | `runtime/include/guest_unwind.hpp`：`Context64`、`ExceptionRecord64`、`RuntimeFunction`、`rtl_virtual_unwind`、`hle_RtlUnwindEx`；`runtime/src/os/guest_seh.cpp` | **新侧独有为主**。旧 `longjmp` 是 RA3 游戏的局部约定；新侧实现 Win64 x64 SEH、硬件故障和 MSVC C++ EH 所需的完整上下文。`Context64` 不是 `CPUContext` 的别名。 |
| 间接调用/跳转分派 | `runtime/cpu.h`：`call_target(CPU*,uint32_t)`、`call_target_ic`、`LiftedEntry lifted_table[]`、`ICALL` | `runtime/include/recomp_helpers.hpp`：`recomp::dispatch_indirect(CPUContext*,uint64_t)`；`ModuleManager::resolve_code_va/try_dispatch_hle` | **职责对应/扩展**。旧侧查 RA3 的静态 lifted table 和 import stub；新侧还要跨重编译 PE、HLE 内置模块与导出解析。 |
| 从宿主重新进入 Guest | 生成 runner 通过 `LiftedFn(CPU*)` 调用 lifted 函数 | `runtime/src/core/abi_thunks.cpp`：`call_guest_from_host`、`current_guest_tid`；`runtime/src/os/guest_thread.cpp` 的线程回调路径 | **概念对应**。新侧有明确的 Win64 参数与返回桥接，并检查当前线程能否执行 Guest 代码。 |
| PE 映像表示与装载 | `runtime/pe_loader.h/.cpp`：`pe::Image`、`pe::Section`、`pe::load(path,img,err)`；`runtime/launch.h`：`rt::launch` | `runtime/include/module_manager.hpp`：`RecompModuleDesc`、`LoadedModule`、`ModKind`、`ModuleManager`；`runtime/include/pe_runner.hpp`：`run_recompiled_pe_exe` | **职责扩展**。旧侧装载一个 PE 并为 RA3 runner 准备映像；新侧管理 HLE 内置/重编译 PE/纯数据模块、导出转发、资源和重定位。 |
| 可执行入口/运行器 | `runtime/runner.cpp`、`runtime/loadtest.cpp`、`runtime/launch.cpp`，结合外部 `LIFTED_DIR` 的 `lifted_*.cpp` 生成 `ra3run` | `runtime/src/core/main_cli.cpp`、`recomp_exe_main.cpp`、`pe_runner.cpp` | **角色对应**。旧核心是 RA3 单目标 runner；新侧同时服务独立 CLI、多模块重编译 PE 和 Android 宿主。 |
| 通用宿主堆分配 | `runtime/heap.cpp`：`gmalloc`、`gfree`、`grealloc`、`gsize`、`heapInit` | `runtime/include/guest_heap.hpp`：`recomp::mem::init_guest_heap`、`hle_malloc/calloc/realloc/free` | **易混概念，不可直接映射**。旧 `g*` 是 RA3 Guest 堆管理；新 `hle_*` 是 HLE/新运行时的宿主分配设施，不能仅因“堆”字相同就改成同名。 |

### 2.2 Win32 HLE、线程与错误状态

| 概念 | RA3-Native 旧 runtime | SAI2 x64 runtime | 对应关系与边界 |
|---|---|---|---|
| Win32 导入注册与分派 | `runtime/imports.h/.cpp`：`namespace imports`、`HostFn=void(*)(CPU*)`、`Entry`、`registerFn`、`registerData`、`bind`、`addDynamic`、`lookup` | `runtime/include/module_manager.hpp`：`register_hle_module`、`register_hle_export`、`lookup_hle_stub_va`、`try_dispatch_hle`、`get_proc_address`；`apps/sai2/sai2_win32_iat_hle.cpp` 的 `reg(...)` 表与 `k32_*` / `u32_*` | **职责扩展**。旧侧偏 RA3 的 IAT/动态 stub 绑定；新侧同时保留静态 Win32 IAT、DLL 转发与模块解析，64位 thunk 不再使用 `CPU*` 签名。 |
| Kernel32/OS API HLE | `runtime/kernel32.cpp`、`runtime/misc.cpp`（以及按需的 `dsound.cpp`、`ws2.cpp`） | `runtime/include/ntdll_kernel_hle.hpp`、`runtime/src/os/ntdll_kernel_hle.cpp`、`apps/sai2/sai2_win32_iat_hle.cpp` | **职责拆分**。旧侧是 RA3 所需子集和游戏特判；新侧分为 ntdll/内核对象/文件/注册表/同步等通用设施及 SAI2 专用导入层。具体 API 应逐个查注册表，不能靠文件名一一映射。 |
| TEB、LastError、线程标识 | `runtime/cpu.h`：`CPU::fsbase`；`runtime/kernel32.cpp` 的 `lastErrorAddr()`、`setLastError`、`getLastError`，经游戏共享 TEB 读写；`imports.cpp` 的 `thread_local Entry* current` | `CPUContext::gs_base`；`t_current_ctx`、`current_guest_tid`（`abi_thunks.cpp`/`guest_thread.cpp`）；`ntdll_kernel_hle.cpp` 的 `t_last_error`、`hle_GetLastError/setLastError` | **职责对应，机制不同**。x86 的 FS/TEB 改为 x64 的 GS/TEB 偏移；LastError 由同一线程本地状态同步到 Guest TEB，不能再依赖旧 `CPU::fsbase` 字段名。 |
| Guest 线程/线程退出回调 | 旧 runtime 以宿主线程承载游戏线程，线程细节散在 `kernel32.cpp` 等；没有独立 x64 风格线程抽象 | `runtime/src/os/guest_thread.cpp`：`call_guest_from_host`、`current_guest_tid`、`FlsManager::run_thread_exit_callbacks`；`runtime/include/guest_fls.hpp`、`runtime/include/guest_sync.hpp` | **新侧重组/扩展**。旧侧可类比的是 TEB 与 kernel32 线程 API；新侧明确区分宿主线程与 Guest TID，并支持 FLS 回调等 Win64 语义。 |
| 临界区/SRW 锁 | 旧侧由 `runtime/kernel32.cpp` 内联/游戏专用同步实现承担，没有同名独立类型 | `runtime/include/guest_sync.hpp`：`RtlCriticalSection64`、`SrwLock64` 及 `hle_enter/leave_critical_section`、`hle_acquire/release_srw_lock_*`；实现在 `guest_thread.cpp` | **概念对应/新侧 WOW 语义扩展**。旧宏和 New Runtime 命名不同是合理的；不要用旧 kernel32 的简化临界区替代新 futex/SRW 实现。 |
| 异常与崩溃诊断 | 无独立 SEH 子系统；仅有 `runtime/cpu.h` 的 `GuestLongjmp`，诊断主要走 `rt::log`/trace | `runtime/src/os/guest_seh.cpp`、`runtime/src/os/crash_reporter.cpp`、`runtime/include/crash_reporter.hpp`；测试注入见 `tests/eh_tests.cpp` | **新侧独有**。新侧要处理 Win64 展开、C++ EH、硬件故障和双栈报告；旧 `GuestLongjmp` 不是其替代接口。 |

### 2.3 输入、窗口、GDI 与图形

| 概念 | RA3-Native 旧 runtime | SAI2 x64 runtime | 对应关系与边界 |
|---|---|---|---|
| Android 输入到 Guest 输入 | `runtime/input.h/.cpp`：`namespace input`、`onTouch`、`onMouse`、`onKey`、`onChar`、`setViewProj`、`dragTick`、`keyEvent`、RA3 HUD/小地图手势状态 | `runtime/src/input/agdk_stylus_bridge.cpp`、`runtime/include/wintab_hle.hpp`；`runtime/src/input/guest_pointer_dispatch.cpp`、`runtime/include/guest_pointer_dispatch.hpp`；`runtime/include/pointer_hle.hpp`、`runtime/include/canvas_gesture.hpp`（通用手势状态机与 `CanvasGesturePolicy` 契约） | **角色类似、实现分化**。旧侧直接把 Android 输入变成 RA3 游戏动作和少数 Win32 消息；新侧先归一化 pen/finger/mouse，再分派 WinTab、Windows Ink `WM_POINTER`、legacy mouse 和画布双指手势（SAI2 画布识别与手势映射策略位于 `apps/sai2/sai2_canvas_gesture.cpp`）。旧 `onTouch` 不是新 HLE 的入口替代品。 |
| IME/文本输入与物理键盘热键 | 旧 `runtime/input.cpp` 的 `onChar` 及少量消息模拟；无完整 IMM32 桥 | `runtime/include/ime_bridge.hpp`、`runtime/src/input/ime_bridge.cpp`；`RecompGameActivity.kt` 与 `Win32VirtualKey.kt` 的 Pre-IME 路由 | **新侧独有/扩展**。维护按窗口 IMM32 上下文关联、物理键盘热键 Pre-IME 放行、队列同步 `GetKeyState`/`GetKeyboardState` 与 `TranslateMessage` 语义。不可把旧 `onChar` 当 IME API。 |
| Win32 光标与画布光标叠加层 | 旧侧无独立光标资源解码器或 `WM_SETCURSOR` 管线 | `runtime/include/cursor_manager.hpp`、`runtime/src/gui/cursor_manager.cpp`（`recomp::gui::CursorManager`）；`user32_wm.cpp` 的悬停合并 `WM_SETCURSOR (0x0020)` 派发；JNI 状态/位图桥接到 `RecompGameActivity.kt` 的 `PointerIcon.TYPE_NULL` + GPU 硬件层叠加视图 | **新侧独有**。解码多 DPI PE `RT_GROUP_CURSOR`/`RT_CURSOR` 位图并处理 1bpp XOR 描边，在画布无锁热路径动态评估应用层注入的隐藏谓词（`apps/sai2` 隐藏笔刷圆光标，为外接 USB 数位板显示选区/文字/工具光标且消除 `TYPE_CUSTOM` 落笔闪默认箭头）。 |
| 窗口树、消息队列、按钮/键盘状态 | 旧 `runtime/misc.cpp`、`input.cpp` 里只模拟 RA3 所需窗口句柄/消息；`GetMessageA/PeekMessageA` 等直接服务游戏循环 | `runtime/include/user32_queue.hpp`、`runtime/src/gui/user32_wm.cpp`；`WindowManager`、`WinMsg64`、`ThreadMessageQueue`、`VisibleWindowSnap`、`def_window_proc_w`；捕获/焦点/原子同步由 `guest_thread.cpp`、`ime_bridge.cpp` 配合 | **职责替换/扩展**。旧侧没有可对应的完整 WindowManager；新侧是 SAI2/SFL 真正依赖的 Win32 窗口模型。 |
| GDI/字体/离屏栅格 | 旧 runtime 没有独立 GDI/FreeType/HarfBuzz HLE，主要走 `gfx`/Direct3D 路径 | `runtime/include/gdi_cpu.hpp`、`runtime/src/gui/gdi_skia.cpp`、`runtime/include/font_registry.hpp`、`runtime/src/gui/font_harfbuzz.cpp`、`runtime/src/dialog/com_file_dialog.cpp` 等 | **新侧独有**。`third_party/freetype` 与 `third_party/harfbuzz` 提供共享字形测量和抗锯齿字形位图；顶层 `third_party/skia` 是可选 CPU 栅格依赖。旧 `runtime/third_party/etcpak/vma` 不服务它们。 |
| 最终呈现/合成入口 | `runtime/gfx.h`：`namespace gfx` 的 `setWindow`、`acquire/release`、`beginFrame/swap`、`drawOverlayAndPresent`；`runtime/gfx_gles.cpp` | `runtime/include/hybrid_compositor.hpp`、`runtime/src/gfx/hybrid_compositor.cpp`；`runtime/src/core/android_jni_bridge.cpp` 的 present/JNI 调用 | **角色对应**。旧侧管 RA3 egl/vulkan 窗口与帧呈现；新侧管 GDI+3D 混合表面、Android Surface 呈现和输入/渲染线程协调。接口和线程契约不同。 |
| Direct3D/GPU API 翻译 | `runtime/d3d9.h`、`runtime/d3d9*.cpp`、`runtime/d3d9_fx*`、`runtime/d3d9_sh*`、`runtime/d3d9_ui*`：`d3d::Obj`、`d3d::makeSurface` 等 RA3 D3D9 对象层 | `runtime/include/d3d11_dxvk_proxy.hpp`、`runtime/src/gfx/d3d11_dxvk_proxy.cpp`、`runtime/include/wgl_angle_proxy.hpp`、`runtime/src/gfx/wgl_angle_proxy.cpp` | **按角色部分对应，非移植关系**。旧侧重 RA3 的 D3D9/D3DX9；新侧分别是 D3D11/DXGI→DXVK/Vulkan 与 WGL→ANGLE/GLES 代理，服务 SAI2 的可选 GPU 路径。不可把 `d3d9.h` 的 `d3d::` 符号搬成新代理名称。 |
| 文件/对话框/SAF 与 Shell 文件操作 | 旧侧主要 `kernel32.cpp` 的文件枚举/读写与宿主自身存储；无 SAF 租约或 Shell 重命名/删除模型 | `runtime/src/dialog/com_file_dialog.cpp`、`saf_lease_table.cpp`、`include/saf_lease_table.hpp`、`ntdll_kernel_hle.cpp` 的 `GuestHandleTable`；`apps/sai2/sai2_win32_iat_hle.cpp` 的 `IShellFolder::SetNameOf` 与 `SHFileOperationW`（原生删除确认） | **职责部分重叠、整体扩展**。文件句柄基础角色类似；SAF/COM 文件对话框与 Android 宿主原生删除确认是新 Android 宿主专有概念。 |

### 2.4 SAI2 应用层与 runtime 边界

| 概念 | RA3-Native 旧 runtime | SAI2 x64 runtime | 对应关系与边界 |
|---|---|---|---|
| 应用适配与平台服务边界（C++ & Kotlin） | 旧侧没有独立应用层；RA3 特化逻辑直接混在旧 runtime 与 Activity 中 | C++：`runtime/include/application_runtime.hpp` ↔ `apps/sai2/application_runtime.cpp`；Kotlin：`android/app/src/main/kotlin/com/recomp/host/RecompTargetHostAdapter.kt` ↔ `apps/sai2/android/kotlin/com/recomp/host/sai2/Sai2TargetHostAdapter.kt` | **新侧独有**。通用 C++ 与 Kotlin 宿主调用方只依赖窄契约，SAI2 私有逻辑不得回到 `runtime/` 或 `android/app/src/main/kotlin/com/recomp/host/`。 |
| SAI2 专用 HLE、SFL/光标/手势策略、PE profile 与 Kotlin 适配器 | 旧侧无对应的 SAI2/SFL 层 | `apps/sai2/sai2_win32_iat_hle.{cpp,hpp}`、`sai2_sfl_layout.hpp`、`sai2_owned_window_policy.hpp`、`sai2_canvas_gesture.cpp`、`overrides.cpp`、`application_runtime.cpp`、`profiles/*.json`、`android/kotlin/com/recomp/host/sai2/*.kt` | **目标应用层**。Win32 IAT 注册、SFL 虚拟样式/菜单/全屏/工具类型布局、画布手势策略与 Android 宿主适配器随 app 保存；JSON 布局按 PE 指纹加载并 fail-closed 校验。 |
| 公共 Win32 ABI 常量词汇 | 旧侧各模块以字面量或文件局部常量表示 `0x8007xxxx` / style / VK / Shell 标志 | `runtime/include/win32_status.hpp`、`win32_window_styles.hpp`、`win32_input_constants.hpp`、`win32_shell_constants.hpp` | **共享 runtime 词汇**。统一 signed `HRESULT`、typed `WS_*`/`WS_EX_*`、`VK_*`/输入标志及 `SFGAO_*`/`FO_*`/`FOF_*` Shell 常量；SFL 私有位留在 `apps/sai2/`。 |

### 2.5 第三方依赖边界

| 依赖位置 | 旧 runtime 对应 | 新 runtime 对应 | 结论 |
|---|---|---|---|
| `runtime/third_party/etcpak` | RA3 x86 runtime 的 DXT→ETC2 转换依赖 | 无新增调用；仍属于继承的旧 runtime | 原样保留以维持与 RA3-Native 的树一致。 |
| `runtime/third_party/vma` | 旧 gfx/Vulkan 渲染依赖 | 无 x64 SAI2 对应依赖 | 不应因“运行时依赖”就搬动或删除。 |
| 顶层 `third_party/freetype`、`third_party/harfbuzz`、`third_party/mimalloc`、`third_party/skia`、`third_party/gfx` | 无旧 runtime 对应 | 顶层 SAI2 x64 CMake 依赖（字形/塑形、低39位堆、GDI/CPU 栅格、GPU 代理）；FreeType/HarfBuzz 已锁定发布 Tag | 新侧独有，保持在顶层；不要并入继承的 `runtime/third_party`。 |

## 3. 新→旧快速索引

| SAI2 x64 新侧文件/模块 | 旧 RA3 runtime 对应或参考 | 说明 |
|---|---|---|
| `runtime/include/recomp_helpers.hpp`、`src/core/abi_thunks.cpp` | `runtime/cpu.h`、旧 runner 的 lifted 调用 | 机器状态改为 `CPUContext`；没有旧式 `ICALL` 表的同构替代。 |
| `runtime/include/guest_vma.hpp` | `runtime/guest.h/.cpp` 的 `namespace guest` | 内存管理器的直接概念后继。 |
| `runtime/include/guest_heap.hpp`、`src/mem/guest_heap.cpp` | 与 `runtime/heap.cpp` 仅角色相邻 | **不是** `gmalloc` 系列的直接后继，勿强行同名。 |
| `runtime/include/module_manager.hpp`、`src/core/module_manager.cpp` | `runtime/pe_loader.*`、`runtime/imports.*`、`runtime/launch.*` 的组合角色 | 装载、导出、HLE 内置模块统一管理。 |
| `runtime/include/pe_runner.hpp`、`src/core/pe_runner.cpp` | `runtime/pe_loader.*`、`runner.cpp`/`loadtest.cpp` | 新侧重编译入口执行器。 |
| `runtime/include/user32_queue.hpp`、`src/gui/user32_wm.cpp` | `runtime/misc.cpp`/`input.cpp` 的窗口消息模拟片段 | 旧侧无完整等价；新侧是真正的窗口/队列/AWM HLE（含 `WM_SETCURSOR` 与 `WM_WINDOWPOSCHANGING`）。 |
| `runtime/include/cursor_manager.hpp`、`src/gui/cursor_manager.cpp` | 无旧 runtime 对应 | 通用 PE `RT_GROUP_CURSOR`/`RT_CURSOR` 多 DPI 解码器、1bpp XOR 描边导出，以及面向 Android `PointerIcon.TYPE_NULL` + GPU 叠加渲染的无锁状态/位图桥。 |
| `runtime/include/gdi_cpu.hpp`、`src/gui/gdi_skia.cpp`、`font_registry.hpp`、`font_harfbuzz.cpp` | 旧侧无独立 GDI/字体 HLE；只能参考 `runtime/gfx*` 的呈现角色 | 新侧独有，不造旧符号别名。 |
| `runtime/include/ntdll_kernel_hle.hpp`、`src/os/ntdll_kernel_hle.cpp` | `runtime/kernel32.cpp`、`runtime/misc.cpp`、`ws2.cpp` 等 OS 垫片 | 新侧重构成通用 Win32/ntdll 内核对象与 HLE 层。 |
| `apps/sai2/sai2_win32_iat_hle.cpp` | `runtime/imports.cpp` 的绑定/分派思想；具体目标 API 无 RA3 对应 | SAI2 专用，命名 `k32_*`/`u32_*` 是有意的分层。 |
| `runtime/include/application_runtime.hpp`、`apps/sai2/application_runtime.cpp`、`sai2_sfl_layout.hpp`、`sai2_canvas_gesture.cpp`、`overrides.cpp`、`profiles/*.json`；Kotlin `RecompTargetHostAdapter.kt` ↔ `apps/sai2/android/kotlin/com/recomp/host/sai2/*.kt` | 旧侧无独立应用层或 PE 指纹 profile | SAI2 专用 HLE、SFL/光标/窗口/手势策略、profile/LPK 与 Android Kotlin 宿主适配器均通过通用 C++/Kotlin 边界注入；`runtime/` 与 `android/app/src/main/kotlin/com/recomp/host/` 均不依赖 SAI2 私有实现。 |
| `runtime/include/win32_status.hpp`、`win32_window_styles.hpp`、`win32_input_constants.hpp`、`win32_shell_constants.hpp` | 旧侧各模块的局部常量或直接字面量 | 统一 Win32 ABI 常量（signed HRESULT、`WS_*`/`WS_EX_*`、`VK_*` 及 `SFGAO_*`/`SHFileOperationW` 标志）；SFL 私有位留在 `apps/sai2/`。 |
| `runtime/src/os/guest_thread.cpp`、`include/guest_sync.hpp`、`guest_fls.hpp` | `runtime/kernel32.cpp` 的线程/LS/同步片段、`imports.cpp` 的 `thread_local current` | 新侧显式化 + Win64 扩展；旧侧没有逐函数等价的同名 API。 |
| `runtime/src/os/guest_seh.cpp`、`include/guest_unwind.hpp`、`crash_reporter.cpp` | `runtime/cpu.h` 的 `GuestLongjmp`（仅局部参照） | 新侧 Win64 EH/SEH 与诊断，新侧独有。 |
| `runtime/src/input/agdk_stylus_bridge.cpp`、`pointer_hle.hpp`、`wintab_hle.hpp`、`guest_pointer_dispatch.cpp`、`ime_bridge.cpp`、`canvas_gesture.hpp` | `runtime/input.h/.cpp` 的 Android→输入桥接角色 | 输入空间、设备和手势模型已拆分；`canvas_gesture.hpp` 仅保留通用状态机，应用策略由 app 层提供；旧 `onTouch` 不是新 API。 |
| `runtime/src/gfx/hybrid_compositor.cpp`、`d3d11_dxvk_proxy.cpp`、`wgl_angle_proxy.cpp` | `runtime/gfx.h`、`gfx_gles.cpp`、`d3d9*.cpp` 的最终呈现/GPU 角色 | 目标图形 API 不同，只共享“翻译并呈现”这一概念。 |
| `runtime/src/dialog/com_file_dialog.cpp`、`saf_lease_table.cpp`、`lpk_patcher.cpp`、`android_jni_bridge.cpp` | 无旧 runtime 对应 | SAI2/Android 宿主专有。 |
| `tests/*` 的 x64 回归（EH、GUI、WinTab、SAF、D3D11/GL、约束、性能 hash） | 旧 RA3 的 `tests/` 差分/运行测试思路 | 测试名和层次按新风险重排，并非同名移植。 |

## 4. 命名约定

1. **冻结继承侧**：不改写 `runtime/*.h` 的 `guest::`、`pe::`、`imports::`、`input::`、`gfx::`、`d3d::` 名字，不把旧文件搬入 `runtime/src/`。这保留了与 upstream RA3-Native 的直接 diff、blame 和构建验证能力。
2. **新侧用新的类型和命名空间**：`recomp::`、`recomp::mem::`、`recomp::os::`、`recomp::eh::`、`recomp::gui::`、`recomp::input::`、`recomp::gfx::` 下的名字表达新契约。尤其是 `CPUContext`、`Context64`、`GuestVmaManager`、`RecompFn`、`hle_malloc`，不要为了“看著像 RA3”而改成旧短名。
3. **ABI 名字必须精确**：Win32/WinTab/PE 导出的 `CreateFileW`、`GetMessageW`、`WM_POINTER*`、`GetPointerPenInfo`、`Wtk*` 等按外部规范；这是 ABI，不受内部命名风格影响。
4. **相同概念用表格建立映射**：新增模块若承接旧概念，应在本表加一行并注明是直接对应、拆分还是仅角色相似。若复制了旧算法而非重写，在源文件注释中写清旧路径/函数和迁移原因。
5. **不要维护两套同名实现**：只有真正共享同一实现时才抽取公共代码；否则保留不同名字并通过本文对照，避免旧 x86 `CPU*`、`uint32_t` Guest 地址与新 x64 `CPUContext*`、`uint64_t` VA 混用。

## 5. 维护方法

在 x64 runtime 增加、拆分或重命名模块时，修改对应主表和反向索引；如果只是实现细节变化，保留概念映射即可。可用以下命令检查是否改到了继承边界：

```powershell
git diff --name-status origin/main..HEAD -- runtime
```

预期旧 `runtime/*.cpp`、`runtime/*.h`、`runtime/third_party/` 不应出现修改或删除；若确需修复上游旧 runtime，应单独提交并同时更新本文的相关行。
