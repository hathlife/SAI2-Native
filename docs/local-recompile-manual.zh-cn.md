# SAI2-Native 本地 x64 重编译手册

语言：[English](local-recompile-manual.en.md) · **简体中文** · [日本語](local-recompile-manual.ja.md) · [Русский](local-recompile-manual.ru.md)

本手册说明当前的 **Python x64 lifter → CMake/NDK → Ninja → Gradle** 流水线。lifter 离线把用户提供的 x64 PE32+ 可执行文件静态翻译为 C++ chunks；生成代码在 Android ARM64 上运行，不需要 PC 模拟器。

> 本仓库**从不提交或再分发** SAI2 二进制及其它专有输入。请使用你有权使用的文件。`private/` 已被 Git 忽略；lifter 生成物只放在 `build/` 下。

## 1. 流水线

```text
private/sai2/sai2.exe  （用户提供，x64 PE32+）
        │
        ▼
tools/lifter_x64.py + tools/reg_promote_pass.py   [Python 3.11+、Capstone 5.0.9]
        │  CMake configure 对每个 RECOMP_EXTRA_PE_MODULES 条目调用
        ▼
build/<dir>/gen_sai2/
  chunk_*.cpp、dispatch_table.cpp、recomp_decls.hpp、
  chunk_manifest.cmake、eh_anchors_report.json、.lift_args.stamp
        │
        ▼
CMake RecompModule + Android NDK LLVM（C++20、ARM64/NEON）
        │
        ├── librecomp_sai2.so            （生成的重编译 PE 模块）
        └── librecomp_runtime_core.so    （runtime + apps/sai2 应用层）
        │
        ▼
Gradle :app:assembleDebug
  -PtargetApp=sai2 -PpeFile=<sai2.exe>
  -PprebuiltJniLibsDir=... -PprebuiltAssetsDir=...
        │
        ▼
android/app/build/outputs/apk/debug/app-debug.apk
```

归属边界：

- 通用 runtime 位于 `runtime/include/`、`runtime/src/`。
- SAI2 专用 HLE、profile/LPK 适配、窗口/光标/手势策略、`apps/sai2/profiles/*.json` 及 SAI2 专属 Android Kotlin 源码（`apps/sai2/android/kotlin/`，通过 `apps/sai2/manifest.json` 接入）位于 `apps/sai2/`；runtime 通过 `runtime/include/application_runtime.hpp` 调用应用层，Android 宿主壳通过 `RecompTargetHostAdapter` 调用应用适配层。
- lifter 入口是 `tools/lifter_x64.py`，辅助分析是 `tools/reg_promote_pass.py`。旧 RA3 的 C++ `tools/analyze.cpp` / `lift_pe.cpp` 不参与 SAI2 流水线。
- CMake configure 通过 `cmake/RecompModule.cmake` 调用 lifter；正常构建无需预先手工运行 lifter。

## 2. 工具要求

| 组件 | 已验证 / 推荐 | 用途 |
|---|---|---|
| Python | 3.11+ | 运行 lifter 与 PE 元数据工具 |
| Capstone | Python 包 `5.0.9` | lifter 内的 x86-64 反汇编 |
| CMake | ≥ 3.22；已验证 `3.31.6` | 配置 ARM64 构建并调用 lifter |
| Ninja | 已验证 `1.13.2` | CMake generator |
| Android SDK | platform `android-36`、build-tools `36.0.0` | APK 构建 |
| Android NDK | `28.2.13676358`（r28c） | ARM64 编译器、链接器、sysroot、`libc++_shared.so` |
| JDK | 17 | Gradle / Android Gradle Plugin |
| Gradle | `8.13` | Android 构建；AGP `8.11.1`、Kotlin `2.1.20` |
| Git | 较新版本 | 用 `--recursive` 检出 FreeType/HarfBuzz 子模块 |

可选 Wine PE 模块还需要 LLVM-MinGW UCRT（基线 `23.1.8`）及锁定的 Wine `12.0-rc3` 源码树（`c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32`）。普通仅 SAI2 的 APK 不依赖 Wine host runtime。

## 3. 私有输入布局

把自己的文件放在 `private/sai2/`（或 Git 之外的任意路径）：

```text
private/sai2/
  sai2.exe          必需：x64 目标 PE
  sai2.ini          可选
  sai2-cn.ini       可选
  sai2-ja.ini       可选
  init/             可选 SAI 笔刷/纹理预设
```

`apps/sai2/profiles/` 下受版本控制的 profile 会在加载时与 PE（`TimeDateStamp`、`SizeOfImage` 与 SHA-256）严格校验：

- **Alpha 2026-12-21（当前主力基线）：** `apps/sai2/profiles/sai2_6b28887b.json`（timestamp `0x6b28887b` / SizeOfImage `0x00536000` / SHA-256 `41cbbaa6bc0bbf593031ae5cd1787d520a58e52ae6989de4100bd111dc027109`）。
- **Alpha 2026-12-06（上一版基线）：** `apps/sai2/profiles/sai2_6b1540f5.json`（timestamp `0x6b1540f5` / SizeOfImage `0x00534000` / SHA-256 `d99005f5c28366b6576eecf2deee714e420a8df54a7e8fd0ef8102d2bb46c491`）。

其它 SAI2 构建可以尝试编译，但不保证 runtime 地址兼容；更新 profile 必须先重新验证地址与布局字段。未知构建会对 profile 门控功能（手写笔工具槽 POC、SFL 菜单注入、语义文字/笔刷光标工具探测及 WININFO 全屏状态追踪）安全 fail closed，而不是回退到旧地址。

## 4. Windows：标准本地流程

在仓库根目录的 PowerShell 中：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action doctor
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action build-debug-apk `
  -TargetApp sai2 -PeFile C:\Users\you\sai2-input\sai2.exe
```

Gradle 依赖已有缓存时可给构建命令加 `-Offline`。若工具自动发现失败，复制 `scripts/toolchain.local.psd1.example` 为被忽略的 `scripts/toolchain.local.psd1`，填入 Python、Android SDK/NDK、CMake、Ninja、Java/Gradle 及可选 LLVM-MinGW 路径。`-Action doctor` 会报告发现的工具与 Python 模块。

`-Action build-debug-apk` 的步骤：

1. `tools/pe_version.py` 解析 PE ProductVersion 与应用 manifest，并自动为 `versionName` 追加 7 位小写 Git 短哈希后缀（如 `2026.12.21-<7hex>`，`versionCode` 仍仅基于基础 PE 版本推导）。
2. CMake 以 NDK toolchain、`RECOMP_EXTRA_PE_MODULES=sai2|<绝对PE路径>` 配置 `build/apk-arm64`。
3. `RecompModule` 调 Python lifter，然后 Ninja 编译 `recomp_runtime_core` 与 `recomp_sai2`。
4. 将 `librecomp_runtime_core.so`、`librecomp_sai2.so`、NDK `libc++_shared.so` 放到 `build/apk-jniLibs/arm64-v8a/`；将 PE、可选 INI/`init/`、`apps/sai2/profiles/` 放到 `build/apk-assets/sai2/`。
5. Gradle 运行 `:app:assembleDebug -PtargetApp=sai2 -PprebuiltJniLibsDir=... -PprebuiltAssetsDir=...`。
6. 输出：`android/app/build/outputs/apk/debug/app-debug.apk`。

## 5. 直接使用 Python + CMake + Gradle（Linux/macOS/Git Bash）

CI 在 Ubuntu runner 上走此路线。请用绝对路径，不要把二进制放入 Git。

```bash
# 1. 源码与 Python lifter 依赖
git submodule update --init --recursive
python3 -m venv .venv
. .venv/bin/activate
python -m pip install "capstone==5.0.9"
python -c 'import capstone; print(capstone.__version__)'

# 2. Android 工具
export ANDROID_HOME="${ANDROID_HOME:-$HOME/Android/Sdk}"
export ANDROID_NDK_HOME="${ANDROID_NDK_HOME:-$ANDROID_HOME/ndk/28.2.13676358}"
export PREBUILT="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64"
export PE="$PWD/private/sai2/sai2.exe"
export PYTHON_EXE="$(command -v python3)"
test -f "$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake"
test -f "$PE"
```

只看 PE 信息、不写生成 C++：

```bash
python tools/lifter_x64.py --input "$PE" --inspect-only
```

先构建不依赖专有二进制文件的 portable runtime 与测试（CI 总会执行这一步）：

```bash
cmake -S . -B build/local-runtime-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" \
  -DPython3_EXECUTABLE="$PYTHON_EXE" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTARGET_APP=sai2 \
  -DRECOMP_BUILD_CLI=ON -DRECOMP_BUILD_TESTS=ON -DRECOMP_STRIP_APK_SO=OFF
cmake --build build/local-runtime-arm64 --parallel 2
```

配置含 lift 的 APK 构建。模块列表包含 `|` 与 `;`，必须整体加引号：

```bash
cmake -S . -B build/local-apk-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" \
  -DPython3_EXECUTABLE="$PYTHON_EXE" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTARGET_APP=sai2 \
  -DRECOMP_BUILD_CLI=OFF -DRECOMP_BUILD_TESTS=OFF -DRECOMP_STRIP_APK_SO=ON \
  -DRECOMP_ENABLE_TRACE=OFF -DRECOMP_FAST_PMULHRSW=OFF \
  "-DRECOMP_EXTRA_PE_MODULES=sai2|$PE"

cmake --build build/local-apk-arm64 --target recomp_runtime_core recomp_sai2 --parallel 2

ls -lh build/local-apk-arm64/librecomp_runtime_core.so \
       build/local-apk-arm64/librecomp_sai2.so
ls build/local-apk-arm64/gen_sai2/chunk_manifest.cmake
```

按 Gradle 期望布局暂存，然后 assemble：

```bash
JNI_DIR="$PWD/build/local-jniLibs/arm64-v8a"
ASSET_DIR="$PWD/build/local-assets/sai2"
mkdir -p "$JNI_DIR" "$ASSET_DIR"
cp build/local-apk-arm64/librecomp_runtime_core.so "$JNI_DIR/"
cp build/local-apk-arm64/librecomp_sai2.so "$JNI_DIR/"
cp "$PREBUILT/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$JNI_DIR/"
cp "$PE" "$ASSET_DIR/sai2.exe"
cp -R apps/sai2/profiles "$ASSET_DIR/profiles"
for ini in sai2.ini sai2-cn.ini sai2-ja.ini; do
  [ -f "private/sai2/$ini" ] && cp "private/sai2/$ini" "$ASSET_DIR/$ini"
done
[ -d private/sai2/init ] && cp -R private/sai2/init "$ASSET_DIR/init"

gradle --no-daemon -p android :app:assembleDebug \
  -PtargetApp=sai2 -PpeFile="$PE" -PbuildId=local \
  -PprebuiltJniLibsDir="$PWD/build/local-jniLibs" \
  -PprebuiltAssetsDir="$PWD/build/local-assets"
```

结果：`android/app/build/outputs/apk/debug/app-debug.apk`。传入 `-PpeFile` 且没有显式覆盖版本属性时，Gradle 会从 PE 推导 `versionName`/`versionCode`，并按 `-PgitCommit` / `-PbuildId` / `GITHUB_SHA` / `git rev-parse --short=7 HEAD` 顺序向 `versionName` 追加 `-<7hex>` 后缀（`versionCode` 保持纯 PE 版本推导）。macOS 上若 NDK 使用其它 host 目录，把 `PREBUILT` 中的 `linux-x86_64` 换成实际目录（常见为 `darwin-x86_64`）。

### Lifter 调用与增量行为

CMake 对每个模块执行等价命令：

```bash
python tools/lifter_x64.py \
  --input "$PE" \
  --out-dir build/local-apk-arm64/gen_sai2 \
  --emit-trace-hooks off \
  --opt-promote on \
  --chunk-max-funcs 200 \
  --emit-line-directives \
  --emit-cmake-manifest build/local-apk-arm64/gen_sai2/chunk_manifest.cmake
```

若模块 spec 提供 metadata，`cmake/RecompModule.cmake` 会追加 `--metadata <文件>`。调用属性缓存在 `gen_sai2/.lift_args.stamp`；PE、lifter 输入、metadata 路径或选项变化会重新 lift。生成的 chunks 使用 write-if-changed，因此只改 runtime 时可增量编译。若要强制重新 lift，删除对应 build 目录的 `gen_sai2/` 或换 build 目录。

高级独立选项以 lifter 源码 docstring 为准（`--emit-trace-hooks off|bb|insn`、`--opt-promote off|on`、`--max-functions`、`--metadata`）。当前顶层 CMake 集成为模块启用寄存器提升、trace hooks off，每 chunk 最多200函数。

## 6. 可选重编译 Wine PE 模块

`RECOMP_EXTRA_PE_MODULES` 是用分号分隔的 `module_name|pe_path` 或 `module_name|pe_path|metadata_path` 列表。例如可用受控 LLVM-MinGW helper 单独构建 `wine_version`：

```bash
python tools/build_wine_pe.py \
  --wine-src /path/to/pinned/wine-12.0-rc3 \
  --dll version \
  --out-dir build/wine_version
```

然后在加引号的 `RECOMP_EXTRA_PE_MODULES` 值中与 `sai2|$PE` 一起加入 `wine_version|$PWD/build/wine_version/version.dll|$PWD/build/wine_version/version.meta.json`。Windows 的 `p0-workflow.ps1 -Action build-debug-apk` 当前只编译主 `sai2` 模块；需要额外模块时直接使用 CMake。`tools/build_wine_pe.py` 当前只有 `version` 的显式 recipe；其余 Wine DLL 需另行验证 recipe/流水线。正常走 HLE 的 SAI2 runtime 执行不依赖 Wine 工具链。

## 7. GitHub Actions 工作流

[`.github/workflows/android.yml`](../.github/workflows/android.yml) 是 SAI2 工作流。它始终先编译不依赖私有文件的 ARM64 runtime 与测试，然后下载锁定的官方 Alpha ZIP、校验 ZIP 与 PE 双重哈希、由 CMake 调 Python lifter，最后构建并上传 debug APK artifact。

本修订锁定的载荷：

- URL：`https://www.systemax.jp/bin/sai2-Alpha-20261221-64bit-ja.zip`（2026-12-24 实测 HTTP 200，3,543,750 字节）。
- ZIP SHA-256：`b26a0da225a632d500b9ac623980d111514079759b4337c3e5899d43c87f8898`。
- 解出的 `sai2.exe`：5,271,040 字节，SHA-256 `41cbbaa6bc0bbf593031ae5cd1787d520a58e52ae6989de4100bd111dc027109`，timestamp `0x6b28887b`，SizeOfImage `0x536000`，ProductVersion `2026.12.21`。
- 下载只放在被 Git 忽略的 `private/payload`；不提交二进制，只上传短期 Actions artifact `sai2-native-debug-<sha>`（APK 与 sha256）。

该下载公开、不需要仓库 secret。URL 可用性由厂商控制；若 URL 或内容变化，必须同时更新三处 pin 与对应的 `apps/sai2/profiles/sai2_<timestamp>.json`。请只在能控制 Actions artifact 可见性的私有仓库或 fork 中运行，并遵守厂商条款；不要把 APK 作为公开发行版再分发。Ubuntu runner 只能编译 ARM64 测试，真实设备验证仍需人工执行。

## 8. 设备端检查

安装 debug APK 后，用普通测试构建与 `adb`。本地 Linux/macOS shell 示例：

```bash
adb -s <device> push build/local-runtime-arm64/p2b_wintab_tests /data/local/tmp/
adb -s <device> shell 'cd /data/local/tmp && chmod 755 p2b_wintab_tests && LD_LIBRARY_PATH=. ./p2b_wintab_tests'
```

仓库使用的 9 个 ARM64 回归套件包括 `p0_constraints_probe`、`recomp_cli`、`eh_tests`、`gui_p2a_tests`、`p2b_wintab_tests`、`p3_multimod_saf_tests`、`p4_gfx_diag_tests`、`tier1_on_arm64`、`bench_on_fast_arm64`；需同时推送 `librecomp_runtime_core.so` 与相应测试资源。`p4_gfx_diag_tests` 需要 `p4_assets`、`p4_work`；`p3_multimod_saf_tests` 需要 `p3_assets`。

构建成功不等于设备验证通过。请检查 logcat 中是否符合预期 PE 的 `SAI2 Profile: matched(... text=semantic+vma slot=matched sfl=matched+fs menu=matched(...))`，并对触及输入/光标/设置的改动保留真实手写笔、数位板与物理键盘人工验证。

## 9. 排错与可复现规则

- `ModuleNotFoundError: capstone`：把 `capstone==5.0.9` 安装到传给 CMake `-DPython3_EXECUTABLE` 的**同一个** Python。
- CMake configure 时 lifter 失败：先运行 `python tools/lifter_x64.py --input "$PE" --inspect-only`；错误通常指向 PE 解析/metadata。不要随意删除 `gen_<module>`，只在确认生成物过期时重建。
- 生成代码错误/陈旧：核对 `RECOMP_EXTRA_PE_MODULES`、`.lift_args.stamp`，然后清理生成的目录并重新 configure。
- 缺少 `init/` 或 INI 只会减少预设/本地化；`sai2.exe` 与 `apps/sai2/profiles/` 是关键 runtime 输入。
- 用户提供的 PE、提取的本地化字典、Wine PE 与生成的 `build/` 产物都不要提交。`private/` 已被 Git 忽略。
- 四语言版本描述同一套命令；workflow 或 lifter CLI 改动时请同步四份。
