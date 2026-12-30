# SAI2-Native

**实验性的、应用可扩展的 Windows x64 PE → Android ARM64 静态重编译与打包工具链。当前端到端参考目标：PaintTool SAI Ver.2 x64。**

语言：[English](README.md) · **简体中文** · [日本語](README.ja.md) · [Русский](README.ru.md)

> [!IMPORTANT]
> **这里不提供可直接下载的公开 SAI2-Native APK，这也不是面向普通用户的下载页。**这是实验性的开发/研究工作区。你需要使用自己合法取得且兼容的 SAI2 x64 可执行文件自行构建，并理解下面按构建版本区分的限制。

> [!WARNING]
> 这是非官方的互操作性研究项目，与 SYSTEMAX Software Development 没有关联，未获其认可或赞助。PaintTool SAI 是 SYSTEMAX 的产品和商标。本仓库不提交任何 SAI 可执行文件、许可证、证书、美术资源或第三方翻译包。私有构建或 CI artifact 可能包含为测试提供的厂商二进制；不要再次分发，也不要把它当作已获授权的公开发行版。

> [!NOTE]
> **继承关系：** SAI2-Native 建立在早期面向 Red Alert 3 的 **[RA3-Native](https://github.com/blackorange-sketch/RA3-Native)** 项目的代码库与实验性 runtime 基础之上。树中仍保留部分继承的 RA3 runtime/GPU 源码，但当前方向、目标集成、构建管线与验证基线已经转向 SAI2-Native。这段共同历史仅说明来源：它既不构成背书，也不表示 RA3 游戏流程或旧发布流程仍受维护或已经验证。本 README 已替代继承的 RA3 首页。

## 目录

- [项目状态](#项目状态)
- [参考开发设备](#参考开发设备)
- [已实现的内容](#已实现的内容)
- [开发者快速开始](#开发者快速开始)
- [输入与 HUD](#输入与-hud)
- [工作原理](#工作原理)
- [仓库布局](#仓库布局)
- [私有构建输入](#私有构建输入)
- [构建与 CI](#构建与-ci)
- [已知限制](#已知限制)
- [许可证](#许可证)
- [法律与商标](#法律与商标)
- [文档](#文档)

## 项目状态

**成熟度：开发/研究预览。**预期会有粗糙之处、设备覆盖不足，以及会随 Alpha 版本变化的 API/profile 假设。不承诺稳定安装包、广泛硬件兼容或时间表。

架构正围绕按应用划分的 manifest、hook 与 runtime 边界进行通用化。这是发展方向，不代表已经实现通用兼容：`apps/sai2` 目前是唯一完成端到端验证的 `android_gui` 目标。`apps/7za_cli` 与 `apps/sqlite3_cli` 是 `cli_only` 的 runtime/loader 验证载体，不能证明任意 Windows GUI 程序都能直接运行或打包成 Android APK。

当前维护的 SAI2 profile 如下：

| 目标 | Profile | 证据等级 |
|---|---|---|
| Alpha **2026-12-21**（`sai2.exe`） | `apps/sai2/profiles/sai2_6b28887b.json` | 当前已验证基线：lift/构建、APK 启动、profile 匹配的标题栏策略、手写笔工具槽 POC、本地化界面已在开发设备上验证 |
| Alpha **2026-12-06**（上一版 x64 基线） | `apps/sai2/profiles/sai2_6b1540f5.json` | 上一个可用基线；保留其已验证 profile 与 SFL 策略 |

Profile 依据目标 manifest 中的 PE `TimeDateStamp`、`SizeOfImage` 和 SHA-256 匹配。其它 SAI2 Alpha 构建只要 PE 布局兼容，可能可以通过 lifter 并编译，但在重新逆向并验证新 profile 前，应用专用检测与覆盖功能会 **fail closed**。这不是“任何 SAI 版本通用”的构建。

## 参考开发设备

当前 SAI2 Android 基线在以下硬件上运行验证（2026-12-24 通过 ADB 观察）。这是开发参考快照，不是最低要求、推荐设备列表或兼容性保证。

| 组件 | 参照配置 |
|---|---|
| 平板 | OnePlus Pad 2 Pro（中国市场名“一加平板 2 Pro”），型号 OPD2413（`OP615EL1`），物理屏幕 2400×3392、420 dpi |
| 平台 | Android 16（API 36）、arm64-v8a、Qualcomm SM8750P、Adreno 830 |
| 手写笔 | 通过蓝牙配对的 OnePlus Pencil Pro；主动笔事件来自内建 `touchpanel_pen` 数字输入层（`TOUCHSCREEN` 与 `STYLUS` 源，提供压力、倾斜角、方向轴），配对的笔同时还暴露 HID “OnePlus Pencil Pro Mouse” / “Keyboard” endpoint |
| 其它配对输入 | OnePlus Pad 2 Pro Keyboard；仅属参考配置的观察，不代表广泛键盘验证 |
| 外接数位板 | **Wacom Intuos Pro M**，通过 USB 连接（Wacom USB `056a:0357`）。Linux 输入层暴露三个逻辑设备：`Wacom Intuos Pro M Pen`（压力 0–8191、倾斜、距离、滚轮及笔尖/橡皮/侧键事件）、`Wacom Intuos Pro M Pad`（ExpressKeys/滚轮控制）与 `Wacom Intuos Pro M Finger`（多点触控板） |

数位板已通过 USB 枚举并暴露上述轴与按键；每项轴/控制在 SAI 侧的完整行为仍需单独实机测试。当前证据只来自这套参考环境上观察到的行为。未经重新测试，不要把笔压、按键映射、延迟或 GPU 结果推广到其它平板、手写笔或数位板。

## 已实现的内容

可复用框架能力与当前 SAI2 参考目标的验证程度需要分开看待：

| 领域 | 当前状态 |
|---|---|
| x64 lifter 与 ARM64 构建 | `tools/lifter_x64.py` 生成 C++ 分块、dispatch 表、manifest 与 unwind 元数据；CMake/NDK 编译 `librecomp_sai2.so` 和 `librecomp_runtime_core.so`。当前 Alpha 的 lifter 运行报告 10,662 个函数、78 个 chunk、0 条不支持的指令。 |
| Android 应用 | 自定义 Kotlin/JNI Activity（`jp.systemax.painttool.sai2`）在 SurfaceView 上承载 SAI 窗口。debug APK 已在开发设备上安装和启动。这是单设备开发基线，不是兼容性矩阵。 |
| Win32/平台 runtime | clean-room C++ runtime 提供 Win32/GDI/User32/IME/WinTab/SAF/Shell HLE（含 FileViewer 重命名/删除与原生删除确认弹窗、PE `RT_CURSOR` 解码）、持久化的 low-39-bit guest memory，以及绑定 profile 的 SAI2 应用策略。继承的旧 RA3 runtime 和 GPU 代码仍留在树中，但不是 SAI2 主路径。 |
| 输入与 UI 壳 | 目标中立的 Kotlin/JNI 宿主壳（`RecompTargetHostAdapter`），SAI2 专属适配隔离在 `apps/sai2/android/kotlin/`；包含手写笔/触控路由、WinTab 压力路径、外接物理键盘 Pre-IME 热键放行与屏幕 IME bridge、外接 USB 数位板画布专有工具光标（`PointerIcon.TYPE_NULL` + GPU 硬件层叠加视图）、手写笔按键映射及实验性备用工具槽 POC，持续在设备上验证。 |
| 构建期资产 | PE 指纹、SFL 标题栏能力、profile、LPK 本地化重绑定和 ICO→Android launcher icon 生成都是构建输入。LPK/ICO 素材属于私有输入，刻意不提交。 |
| CI | Android workflow 先做不依赖厂商二进制的 ARM64 runtime/tests 编译，再下载固定版本的官方 Alpha ZIP（校验 ZIP 与 PE 的 SHA-256），执行 lifter 并组装 debug APK artifact。LPK 和图标是可选私有输入。 |

“已实现”不表示每项功能都完整，也不表示已在所有手写笔、键盘、GPU、Android 版本或 OEM ROM 上验证。请把链接手册中的测试与设备说明作为当前证据，而不是市场宣传承诺。

## 开发者快速开始

### 要求

- 标准 `scripts/p0-workflow.ps1` 路径使用 Windows 10/11 x64 和 PowerShell。Linux/macOS 可参考本地重编译手册中的直接命令流程。
- Python 3.11+，且 Capstone **5.0.9** 必须安装到传给 CMake 的**同一个**解释器。
- CMake ≥ 3.22（验证 3.31.6）、Ninja、带子模块的 Git。
- Android SDK platform/build-tools 36、NDK **28.2.13676358**、JDK 17、Gradle **8.13**。
- 从受支持的 Alpha 版本合法取得的 x64 `sai2.exe`，以及用于测试的 Android arm64 设备。Android `minSdk` 为 29（Android 10+），`targetSdk` 为 34。

### Windows 开发构建

下面的命令构建当前的 SAI2 Android 参考目标。在仓库根目录执行：

```powershell
git submodule update --init --recursive
powershell -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action doctor
powershell -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action build-debug-apk `
  -TargetApp sai2 -PeFile C:\path\to\sai2.exe
```

如果自动工具发现需要帮助，把 `scripts/toolchain.local.psd1.example` 复制为被 Git 忽略的 `scripts/toolchain.local.psd1`，并填入本机路径。`-Action doctor` 会报告解析到的 Python/Android/CMake/Ninja/Java/Gradle 工具。

标准本地构建流程：

1. 从 PE 解析版本元数据；
2. 使用 NDK toolchain 与 `RECOMP_EXTRA_PE_MODULES=sai2|<绝对PE路径>` 配置 `build/apk-arm64`；
3. 由 CMake 调 Python lifter，并编译 `recomp_runtime_core` 与 `recomp_sai2`；
4. 暂存 JNI 库、PE、可选 INI/`init/` 文件及 profile；
5. 运行 Gradle，输出 `android/app/build/outputs/apk/debug/app-debug.apk`。

生成代码只放在 `build/` 下；私有可执行文件从不提交。完整前置条件、直接 CMake 命令、设备检查和排错见：

- [Local x64 Recompile Manual (English)](docs/local-recompile-manual.en.md)
- [本地 x64 重编译手册 (简体中文)](docs/local-recompile-manual.zh-cn.md)
- [ローカル x64 リコンパイル手順 (日本語)](docs/local-recompile-manual.ja.md)
- [Локальная перекомпиляция x64 (Русский)](docs/local-recompile-manual.ru.md)

## 输入与 HUD

当前壳围绕 SAI2 以及带手写笔、触控输入的 Android 平板/手机设计：

- **手写笔与压力：** 通过 guest WinTab/WM_POINTER bridge 路由；实际压力与笔行为取决于设备，仍在设备级验证中。
- **外接 USB 数位板专有工具光标：** 画布区系统指针保持 `PointerIcon.TYPE_NULL`（规避 Android `TYPE_CUSTOM` Binder 位图上传导致落笔闪现系统默认箭头），同时通过 SurfaceView 上方的 GPU 硬件层叠加视图还原 SAI2 解码后的 PE `.rsrc` 专有工具光标（框选/套索/魔棒/移动/文字/缩放/抓手/吸管/油漆桶/渐变等），笔刷圆工具继续沿用 SAI2 画布自绘笔刷圆；工具栏与面板维持 Android 系统指针，内置主动手写笔维持原状。
- **触控手势：** HUD/runtime 包含画布手势识别与触控路由；设备相关的发现应在 issue 中明确说明。
- **屏幕 IME 与外接物理键盘热键：** 文本输入基于按窗口 IMM32 状态与语义化 PE 工具表文字工具检测桥接；外接蓝牙/USB 物理键盘快捷键在 `dispatchKeyEventPreIme` 放行并配合队列同步键态，且在连接物理键盘时自动抑制软键盘误弹；宿主 HUD 同时保留手动显示/隐藏 Android 键盘的输入法按钮。
- **手写笔按键映射：** HUD 提供主侧键、副侧键和物理橡皮擦端的映射选择。
- **备用工具槽 POC：** 映射对话框中的 checkbox 会临时把 SAI 主工具槽改成 `Eraser`。它只在内存中覆盖，禁用/关闭后会恢复保存的原槽值。它要求匹配的 SAI profile，并且只支持已验证的构建。这是 proof of concept，不是承诺通用重映射系统。
- **HUD 控件与工作区全屏：** SAI2-Native 顶栏提供语言切换/重启、IME、手写笔映射、实时诊断以及现有的证书替换研究路径。在匹配 profile 的构建中，可将宿主菜单项可选注入 SAI2 原生 SFL **其他** 菜单（隐藏 Kotlin 顶/底栏并启用四角挖孔/圆角安全区、正常退出回桌面、原生 `窗口 → 全屏模式` `0/1/2`、进入二阶全屏弹出本地化退出提示 Toast 及返回键逃生）。详见 [工作区顶栏注入、圆角安全区与原生全屏模式设计说明](docs/sai2-workspace-hud-fullscreen.zh-cn.md)。

不要假设其它 SAI Android 项目的未记录手势或快捷键。壳和 guest 使用不同的输入路径，未经确认的组合仍是实验性的。

## 工作原理

```text
user-supplied private/sai2-alpha-<version>/sai2.exe  (x64 PE32+)
        │
        ▼
tools/lifter_x64.py + tools/reg_promote_pass.py   [Python 3.11+, Capstone 5.0.9]
        │  invoked during CMake configure for each RECOMP_EXTRA_PE_MODULES entry
        ▼
build/<config>/gen_sai2/
  chunk_*.cpp + dispatch_table.cpp + recomp_decls.hpp
  chunk_manifest.cmake + unwind metadata + .lift_args.stamp
        │
        ▼
CMake RecompModule + Android NDK LLVM (ARM64/NEON)
        ├── librecomp_sai2.so
        └── librecomp_runtime_core.so  (runtime + apps/sai2 policies)
        │
        ▼
Kotlin/JNI Activity + Gradle :app:assembleDebug
        │
        ▼
android/app/build/outputs/apk/debug/app-debug.apk
```

- SAI2 x64 代码在**离线阶段**静态翻译并编译为 ARM64。该执行路径没有 Winlator、Box64 或 x64 CPU 解释器。
- Win32 user32/GDI/IME/WinTab、SAF/COM 和相关操作系统服务由 clean-room runtime HLE 提供。SAI2 专用 hook 与已验证 profile 位于 `apps/sai2/`。
- 可选 Wine PE 模块可用受控 LLVM/MinGW 单独构建，并通过 `RECOMP_EXTRA_PE_MODULES` 提供。这与运行完整 Wine 不同，而且只针对已验证的 recipe/产物。
- 旧的继承 RA3 D3D9/OpenGL/Vulkan runtime 源仍为树兼容而保留；这不能作为 SAI2 使用这些路径的证据。

### 运行架构

下图是从主机 Windows x64 架构计划中提取的产品运行时逻辑分层。它刻意不包含上方的 Windows x64 开发主机与构建流水线；路线名称沿用原计划。

```text
┌─ Android ARM64 宿主 ──────────────────────────────────────────────────────────
│  宿主壳：Activity / GameActivity（路线 B）或自研薄壳（路线 A）
│  SurfaceView / ANativeWindow / Choreographer / SAF / InputMethodManager
│  原生服务：Skia CPU + FreeType/HarfBuzz、WinTab HLE、HLE 桩、字体与剪贴板
├─ ABI 与调度边界 ──────────────────────────────────────────────────────────────
│  MS x64 ↔ AAPCS64 Thunk；call_guest_from_host；四级消息队列；SPSC 输入环
│  GuestHeap / GuestVma（低 39 位、无 TBI）；COM Proxy；SAF 影子路径租约
├─ Guest x64 语义运行层 ───────────────────────────────────────────────────────
│  重编译 ARM64 代码与 Lifter 产物、CPUContext、异常展开、模块管理、HLE 分发
│  文件/对话框、Win32 状态机（窗口、HDC、IMM32）、WinTab 上下文与数据包封包
└────────────────────────────────────────────────────────────────────────────────
```

详细边界历史与映射见 [runtime 概念图](docs/x64-runtime-concept-map.zh-cn.md)。

## 仓库布局

| 路径 | 用途 |
|---|---|
| `runtime/include/`、`runtime/src/` | 通用 C++ runtime：loader、JNI bridge、Win32/GDI/IME/WinTab HLE、内存/线程、输入路由 |
| `apps/sai2/` | SAI2 manifest、overrides、SFL/窗口/光标/手势策略、PE 指纹绑定 profile 与 SAI2 专属 Kotlin 宿主适配器（`apps/sai2/android/kotlin/`） |
| `apps/7za_cli/`、`apps/sqlite3_cli/` | loader/runtime 的 `cli_only` 验证载体，不是 Android GUI/APK 目标 |
| `tools/` | Python x64 lifter/PE 元数据、LPK 提取/重绑定以及可选 Wine PE 构建辅助工具 |
| `cmake/` | RecompModule 集成、生成源构建及 SDK strip 辅助 |
| `android/`、通过 manifest 引用的 `apps/sai2/{res,android/kotlin}` | 目标中立的 Kotlin/JNI 壳（`RecompTargetHostAdapter`）、Gradle 工程、资源与构建期 launcher icon 生成 |
| `scripts/` | Windows `p0-workflow.ps1`、工具链发现与本地配置示例 |
| `tests/` | 主机/设备独立的探针以及 ARM64 设备端回归套件 |
| `docs/` | 架构映射、ADR、SBOM、四语言本地手册与资产流水线说明 |
| `.github/workflows/android.yml` | 源码 ARM64 检查、固定载荷 lift/APK 构建以及 artifact 上传 |

## 私有构建输入

以下文件刻意**不提交**（见 `.gitignore`）：

| 输入 | 位置 / 原因 |
|---|---|
| SAI2 x64 可执行文件 | `private/.../sai2.exe` 或通过 `-PeFile` 传入的路径；执行 lift 必需，版本元数据来自该 PE |
| 可选 INI 与 `init/` 数据 | 本地构建时放在 PE 同目录；存在时会复制到 APK assets |
| 本地化 LPK 基线 | 内部派生自本机提供的本地化 `userenv.dll`；不可再分发且不提交。`tools/rebind_lpk.py` 按源字符串把翻译重绑到新 PE 的指针槽位。没有基线就不打包中文词典，HUD 会一致地回退到官方原生 `ja`。 |
| Launcher 美术资源 | `private/.../sai-icon.ico`（或 `-PlauncherIconIco=<路径>`）。Kotlin 构建任务生成 `ic_launcher_sai2` 资源。缺少时构建保留继承的图标并警告。 |

**R-17 / 发布门禁：** 提取的翻译、私有 ICO、生成的 launcher PNG 和厂商二进制仅供内部开发/测试，**尚未获准公开再分发**。任何公开发布前必须换成 clean-room 创作或明确获授权的素材，或直接移除。见 [SBOM](docs/SBOM.md)、[LPK 重绑定](docs/localization-lpk.md) 与 [launcher icon](docs/sai2-launcher-icons.md)。

## 构建与 CI

[`.github/workflows/android.yml`](.github/workflows/android.yml) 是 CI 路径：

1. 安装 Python 3.11 + Capstone 5.0.9、JDK 17、Gradle 8.13、Android SDK 36 和 NDK 28.2.13676358，并递归 checkout 子模块；
2. 始终先从源码编译不依赖厂商二进制的 ARM64 runtime 和测试可执行文件；
3. 下载**固定版本的 SYSTEMAX 官方 Alpha ZIP**，校验 SHA-256，只解压到被忽略的 `private/`，校验解出的 PE SHA-256，再由 CMake 调 lifter 并组装 debug APK；
4. 可选下载私有 LPK 基线归档，为目标 PE 复用或重绑定翻译词典；
5. 可选从同一私有 release 下载 `sai-icon.ico` 来生成图标；
6. 上传短期 Actions artifact：debug APK 与 SHA-256。

LPK 基线配置使用仓库变量 `SAI2_LPK_BASELINE_REPO`、`SAI2_LPK_BASELINE_TAG`、`SAI2_LPK_BASELINE_SHA256` 和 secret `SAI2_LPK_BASELINE_TOKEN`。可选图标 pin 使用 `SAI2_LAUNCHER_ICON_SHA256`。没有私有 LPK 基线时 APK 不含中文 LPK；没有私有图标时保留继承图标。含下载所得厂商 PE 的 CI artifact 是**私有/受控的测试产物**，不是公开发布渠道。托管 runner 只能编译 ARM64 测试，不能在设备上执行。

## 已知限制

- **尚不是任意 Windows 应用的通用 Android 转换器。** 可复用核心与目标 manifest 机制已经存在，但目前只有 SAI2 参考目标完成 Android GUI/APK 的端到端验证。新 GUI 目标仍需自己的 manifest/profile、HLE 覆盖、输入/UI 集成和设备验证。
- **开发预览，不是成熟移植。** 预期会有未完成功能、设备特有问题和可能破坏兼容性的改动。
- **Build 专属 profile。** 新版 SAI2 Alpha 需要重新验证指纹、SFL style capability 的偏移/掩码和工具状态字段。不受支持的构建会让这些功能 fail closed，而不是猜测地址。
- **设备验证范围窄。** 本工作区的开发与检查主要使用一台 ARM64 Android 设备；其它 Adreno/Mali/PowerVR GPU、OEM ROM、Android 版本、手写笔、键盘与控制器没有广泛验证。
- **本地化有限且有条件。** 重绑翻译来自现有 1908 条测试语料；较新的字符串（以及语料从未覆盖的标签）可能保持原生语言。受当前 R-17 门禁约束，LPK 数据不能公开再分发。
- **Launcher 美术资源和厂商二进制不是公开资产。** 生成的图标只是构建期且按 target 区分；发布构建前要移除或用私有/获授权替代。
- **可选 Wine 模块的覆盖按 recipe。** `tools/build_wine_pe.py` 当前只有显式的 `version` recipe；SBOM 中更长的列表不等于承诺自动生成所有生产模块。
- **Windows PowerShell 流程是标准本地路径。** Linux/macOS 的直接 CMake/Gradle 命令有文档，但在此工作区得到的本地验证较少。
- 根目录下诸如继承的旧 `runtime/*.cpp` 源码不应作为当前 SAI2 架构指南；请使用最新文档和当前 CMake 源列表。

## 许可证

除非某个文件或组件另有说明，仓库作者创作的代码按 [GNU General Public License v3.0](LICENSE) 分发。第三方组件保留自己的许可证：FreeType（FTL）、HarfBuzz（MIT）、AndroidX GameActivity（Apache-2.0）、可选 Skia/mimalloc 以及单独构建的 Wine PE 模块（适用时为 LGPL-2.1-or-later）等，其通知、源码和重新链接责任见 [SBOM](docs/SBOM.md)。不要将仓库许可证理解为授予 SAI2 本身、其商标、厂商证书、私有翻译数据或借用美术资源的权利。

## 法律与商标

这是非官方、非商业的研究项目，与 SYSTEMAX Software Development 没有关联，未获其认可或赞助。**PaintTool SAI** 是 SYSTEMAX 的产品和商标。请仅通过 SYSTEMAX 官方渠道取得 SAI，并在你自己的许可下使用。本仓库不包含 SAI 可执行文件或许可证；不要用它绕过授权，也不要再分发私有 APK 或提取出的厂商资产。

## 文档

- [Software Bill of Materials 与许可证矩阵](docs/SBOM.md)
- [Runtime 概念图](docs/x64-runtime-concept-map.zh-cn.md)（[English](docs/x64-runtime-concept-map.en.md)、[日本語](docs/x64-runtime-concept-map.ja.md)、[Русский](docs/x64-runtime-concept-map.ru.md)）
- [工作区顶栏注入、圆角安全区与原生全屏模式设计说明](docs/sai2-workspace-hud-fullscreen.zh-cn.md)（[English](docs/sai2-workspace-hud-fullscreen.en.md)、[日本語](docs/sai2-workspace-hud-fullscreen.ja.md)、[Русский](docs/sai2-workspace-hud-fullscreen.ru.md)）
- [本地化 LPK 重绑定](docs/localization-lpk.md)
- [Kotlin launcher icon 生成](docs/sai2-launcher-icons.md)
- [Android workflow](.github/workflows/android.yml)
- [四语言本地重编译手册](docs/local-recompile-manual.zh-cn.md)

报告可复现问题时，请包含设备型号、Android 版本、GPU/手写笔、确切的 SAI2 Alpha 构建/profile 指纹、是否提供 LPK/图标，以及相关的 `SAI2 Profile:`/崩溃日志行。绝对不要在公开 issue 中附加专有 SAI 文件或证书。
