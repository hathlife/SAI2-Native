# SAI2-Native Local x64 Recompile Manual

Languages: **English** · [简体中文](local-recompile-manual.zh-cn.md) · [日本語](local-recompile-manual.ja.md) · [Русский](local-recompile-manual.ru.md)

This manual describes the current **Python x64 lifter → CMake/NDK → Ninja → Gradle** pipeline. The lifter performs offline static translation of a user-supplied x64 PE32+ executable into C++ chunks; the generated code runs on Android ARM64 without a PC emulator.

> SAI2 binaries and other proprietary inputs are **never committed or redistributed by this repository**. Obtain and use them under your own rights. `private/` is ignored by Git; generated lift output stays under `build/`.

## 1. Pipeline

```text
private/sai2/sai2.exe  (user supplied, x64 PE32+)
        │
        ▼
tools/lifter_x64.py + tools/reg_promote_pass.py   [Python 3.11+, Capstone 5.0.9]
        │  invoked by CMake configure for each RECOMP_EXTRA_PE_MODULES entry
        ▼
build/<dir>/gen_sai2/
  chunk_*.cpp, dispatch_table.cpp, recomp_decls.hpp,
  chunk_manifest.cmake, eh_anchors_report.json, .lift_args.stamp
        │
        ▼
CMake RecompModule + Android NDK LLVM (C++20, ARM64/NEON)
        │
        ├── librecomp_sai2.so            (generated recompiled PE module)
        └── librecomp_runtime_core.so    (runtime + apps/sai2 application layer)
        │
        ▼
Gradle :app:assembleDebug
  -PtargetApp=sai2 -PpeFile=<sai2.exe>
  -PprebuiltJniLibsDir=... -PprebuiltAssetsDir=...
        │
        ▼
android/app/build/outputs/apk/debug/app-debug.apk
```

Important ownership details:

- Generic runtime code lives in `runtime/include/` and `runtime/src/`.
- SAI2-specific HLE, profile/LPK adapter, window/cursor/gesture policies, `apps/sai2/profiles/*.json`, and SAI2-specific Android Kotlin host sources (`apps/sai2/android/kotlin/`, wired via `apps/sai2/manifest.json`) live in `apps/sai2/`; the runtime calls the application layer through `runtime/include/application_runtime.hpp` and the Android shell calls it through `RecompTargetHostAdapter`.
- The lifter code is `tools/lifter_x64.py`; its helper is `tools/reg_promote_pass.py`. The old RA3 C++ `tools/analyze.cpp` / `lift_pe.cpp` programs are not used by the SAI2 pipeline.
- CMake calls the lifter during configure through `cmake/RecompModule.cmake`. You normally do not run the lifter manually before configuring.

## 2. Required tools

| Component | Tested / recommended | Purpose |
|---|---|---|
| Python | 3.11+ | Runs the lifter and PE metadata tools |
| Capstone | Python package `5.0.9` | x86-64 disassembly inside the lifter |
| CMake | ≥ 3.22; tested `3.31.6` | Configures the ARM64 build and invokes the lifter |
| Ninja | tested `1.13.2` | CMake generator |
| Android SDK | platform `android-36`, build-tools `36.0.0` | APK build |
| Android NDK | `28.2.13676358` (r28c) | ARM64 compiler, linker, sysroot, `libc++_shared.so` |
| JDK | 17 | Gradle / Android Gradle Plugin |
| Gradle | `8.13` | Android build; AGP `8.11.1`, Kotlin `2.1.20` |
| Git | any recent version | Checkout with `--recursive` for FreeType/HarfBuzz submodules |

Optional for extra Wine PE modules: LLVM-MinGW UCRT (`23.1.8` baseline) and a locked Wine `12.0-rc3` source tree (`c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32`). Normal SAI2-only APK builds do not require a Wine host runtime.

## 3. Private input layout

Place your own files under `private/sai2/` (or any path outside Git):

```text
private/sai2/
  sai2.exe          required: the x64 target PE
  sai2.ini          optional
  sai2-cn.ini       optional
  sai2-ja.ini       optional
  init/             optional SAI brush/texture presets
```

The tracked profiles under `apps/sai2/profiles/` are verified against the loaded PE (`TimeDateStamp`, `SizeOfImage`, and SHA-256):

- **Alpha 2026-12-21 (current baseline):** `apps/sai2/profiles/sai2_6b28887b.json` (timestamp `0x6b28887b` / SizeOfImage `0x00536000` / SHA-256 `41cbbaa6bc0bbf593031ae5cd1787d520a58e52ae6989de4100bd111dc027109`).
- **Alpha 2026-12-06 (previous baseline):** `apps/sai2/profiles/sai2_6b1540f5.json` (timestamp `0x6b1540f5` / SizeOfImage `0x00534000` / SHA-256 `d99005f5c28366b6576eecf2deee714e420a8df54a7e8fd0ef8102d2bb46c491`).

A different SAI2 build may still compile but is not assumed compatible with the runtime addresses; update a profile only after re-validating those addresses and layout fields. Unknown builds fail closed on profile-gated features (such as the stylus-slot POC, SFL menu injection, semantic Text/brush-cursor tool probing, and WININFO fullscreen tracking) rather than falling back to stale addresses.

## 4. Windows: canonical local workflow

From PowerShell in the repository root:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action doctor
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action build-debug-apk `
  -TargetApp sai2 -PeFile C:\Users\you\sai2-input\sai2.exe
```

Add `-Offline` to the build command when Gradle dependencies are already cached. If tool discovery is not automatic, copy `scripts/toolchain.local.psd1.example` to the ignored `scripts/toolchain.local.psd1` and fill in Python, Android SDK/NDK, CMake, Ninja, Java/Gradle, and optional LLVM-MinGW paths. `-Action doctor` reports the resolved tools and Python modules.

What `-Action build-debug-apk` does:

1. `tools/pe_version.py` resolves the target PE product version, appends the 7-char lowercase Git commit SHA suffix to `versionName` (e.g. `2026.12.21-<7hex>`, keeping `versionCode` derived from the base PE version), and resolves app manifest metadata.
2. CMake configures `build/apk-arm64` with the NDK toolchain and `RECOMP_EXTRA_PE_MODULES=sai2|<absolute-pe-path>`.
3. CMake's `RecompModule` runs the Python lifter, then Ninja builds `recomp_runtime_core` and `recomp_sai2`.
4. It stages `librecomp_runtime_core.so`, `librecomp_sai2.so`, and NDK `libc++_shared.so` under `build/apk-jniLibs/arm64-v8a/`, and stages the PE plus optional INI/`init/` and `apps/sai2/profiles/` under `build/apk-assets/sai2/`.
5. Gradle runs `:app:assembleDebug -PtargetApp=sai2 -PprebuiltJniLibsDir=... -PprebuiltAssetsDir=...`.
6. Output: `android/app/build/outputs/apk/debug/app-debug.apk`.

## 5. Direct Python + CMake + Gradle build (Linux/macOS/Git Bash)

The workflow uses this route on an Ubuntu runner. Use absolute paths; do not put binaries in Git.

```bash
# 1. Source and Python lifter dependencies
git submodule update --init --recursive
python3 -m venv .venv
. .venv/bin/activate
python -m pip install "capstone==5.0.9"
python -c 'import capstone; print(capstone.__version__)'

# 2. Android tools
export ANDROID_HOME="${ANDROID_HOME:-$HOME/Android/Sdk}"
export ANDROID_NDK_HOME="${ANDROID_NDK_HOME:-$ANDROID_HOME/ndk/28.2.13676358}"
export PREBUILT="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64"
export PE="$PWD/private/sai2/sai2.exe"
export PYTHON_EXE="$(command -v python3)"
test -f "$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake"
test -f "$PE"
```

Inspect any PE without writing generated C++:

```bash
python tools/lifter_x64.py --input "$PE" --inspect-only
```

Build the portable runtime/tests without any proprietary binary (this is also the CI check that always runs):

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

Configure the lifted APK build. Quoting the module list is important because it contains `|` and `;`:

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

Stage the exact layout Gradle expects, then assemble:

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

Result: `android/app/build/outputs/apk/debug/app-debug.apk`. Gradle derives `versionName`/`versionCode` from the PE when `-PpeFile` is supplied and no explicit version properties override it, appending `-<7hex>` to `versionName` from `-PgitCommit` / `-PbuildId` / `GITHUB_SHA` / `git rev-parse --short=7 HEAD` (while keeping `versionCode` based on the PE version alone). On macOS, substitute `darwin-x86_64` in `PREBUILT` if the NDK package uses that host directory.

### Lifter invocation and incremental behavior

For each module CMake runs the equivalent of:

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

`cmake/RecompModule.cmake` adds `--metadata <file>` when the module spec supplies one. It caches the invocation in `gen_sai2/.lift_args.stamp`; changing the PE, lifter inputs, metadata path, or options triggers a fresh lift. Generated chunks use write-if-changed behavior so runtime-only rebuilds are incremental. If you need to force a clean re-lift, remove that build directory's `gen_sai2/` or use a new build directory.

The lifter source docstring is authoritative for advanced standalone options (`--emit-trace-hooks off|bb|insn`, `--opt-promote off|on`, `--max-functions`, `--metadata`). The top-level CMake integration currently builds modules with trace hooks off, register promotion on, and up to 200 functions per chunk.

## 6. Optional recompiled Wine PE modules

`RECOMP_EXTRA_PE_MODULES` is a semicolon-separated list of `module_name|pe_path` or `module_name|pe_path|metadata_path`. For example, `wine_version` can be built separately with the controlled LLVM-MinGW helper:

```bash
python tools/build_wine_pe.py \
  --wine-src /path/to/pinned/wine-12.0-rc3 \
  --dll version \
  --out-dir build/wine_version
```

Then add `wine_version|$PWD/build/wine_version/version.dll|$PWD/build/wine_version/version.meta.json` to the quoted `RECOMP_EXTRA_PE_MODULES` value alongside `sai2|$PE`. The Windows `p0-workflow.ps1 -Action build-debug-apk` path currently compiles the main `sai2` module only; use direct CMake when you need extra modules. `tools/build_wine_pe.py` has an explicit recipe for `version`; other Wine DLLs require a recipe/pipeline validated separately. No Wine toolchain is needed to lift or execute the normal SAI2 runtime path that uses HLE.

## 7. GitHub Actions workflow

[`.github/workflows/android.yml`](../.github/workflows/android.yml) is the SAI2 workflow. It always compiles the source-only ARM64 runtime and tests first; it then downloads the pinned official vendor alpha ZIP, verifies both hashes, lifts the PE through CMake, and builds/uploads the debug APK artifact.

Pinned payload for this revision:

- URL: `https://www.systemax.jp/bin/sai2-Alpha-20261221-64bit-ja.zip` (HTTP 200, 3,543,750 bytes when validated on 2026-12-24).
- ZIP SHA-256: `b26a0da225a632d500b9ac623980d111514079759b4337c3e5899d43c87f8898`.
- Extracted `sai2.exe`: 5,271,040 bytes, SHA-256 `41cbbaa6bc0bbf593031ae5cd1787d520a58e52ae6989de4100bd111dc027109`, timestamp `0x6b28887b`, SizeOfImage `0x536000`, ProductVersion `2026.12.21`.
- The workflow stores the download only in `private/payload` (Git-ignored), never commits it, and uploads only the APK/sha256 as a short-lived Actions artifact (`sai2-native-debug-<sha>`).

The download is public and needs no repository secret. Availability is controlled by the vendor; if the URL or bytes change, update all three pins and the matching `apps/sai2/profiles/sai2_<timestamp>.json` together. Run this workflow only in a private/controlled repository or fork where the Actions artifact visibility and vendor terms permit it; do not redistribute the APK as a public release. GitHub-hosted runners compile but do not execute the ARM64 test binaries; hardware validation remains a device step.

## 8. On-device checks

After installing the debug APK, use the regular test build and `adb`. From a local Linux/macOS shell:

```bash
adb -s <device> push build/local-runtime-arm64/p2b_wintab_tests /data/local/tmp/
adb -s <device> shell 'cd /data/local/tmp && chmod 755 p2b_wintab_tests && LD_LIBRARY_PATH=. ./p2b_wintab_tests'
```

On a normal development device the 9 suites used by this repository are `p0_constraints_probe`, `recomp_cli`, `eh_tests`, `gui_p2a_tests`, `p2b_wintab_tests`, `p3_multimod_saf_tests`, `p4_gfx_diag_tests`, `tier1_on_arm64`, and `bench_on_fast_arm64`; push `librecomp_runtime_core.so` and the matching test assets alongside them. `p4_gfx_diag_tests` needs its `p4_assets` and `p4_work` directories; `p3_multimod_saf_tests` needs `p3_assets`.

A successful build is not a hardware verification by itself. Check `SAI2 Profile: matched(... text=semantic+vma slot=matched sfl=matched+fs menu=matched(...))` in logcat for the expected PE build, and keep manual stylus/eraser/cursor/keyboard verification for changes that touch input or settings.

## 9. Troubleshooting and reproducibility rules

- `ModuleNotFoundError: capstone`: install `capstone==5.0.9` into the **same** Python executable passed to CMake via `-DPython3_EXECUTABLE`.
- Lifter fails during CMake configure: run `python tools/lifter_x64.py --input "$PE" --inspect-only` first; errors point to PE parsing/metadata. Remove stale `build/<dir>/gen_<module>` only when intentional.
- Wrong/stale generated code: verify `RECOMP_EXTRA_PE_MODULES`, check `.lift_args.stamp`, then clean the generated directory and reconfigure.
- Missing `init/` or INI files only reduces presets/localization; the executable and `apps/sai2/profiles/` are the important runtime inputs.
- Keep user-supplied PE files, extracted localization dictionaries, Wine PEs, and generated `build/` outputs out of commits. `private/` is ignored by Git.
- The four language versions of this manual describe the same commands. Update all four with any workflow or lifter CLI change.
