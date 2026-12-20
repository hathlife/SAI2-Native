# WP0.3 Architecture Decision Records (ADR)

- **Branch**: `feature/x64-base`
- **Milestone**: P0 / M0 Closure (`WP0.3`)
- **Date**: 2026-12-20
- **Status**: Accepted (Frozen for P1–P3; deferred items `D-04`..`D-06` tracked separately)

This document formally records the P0 architectural and compliance decisions required by WP0.3 (`D-01`, `D-02`, `D-03`, `D-07`, and the localization `.lpk` sourcing policy).

---

## D-01: Android Host Shell Route

- **Decision**: **Route B — Restricted / Customized AGDK `GameActivity`**.
- **Scope & Guardrails**:
  - Maintain a **single** product shell line (Route B); do not maintain parallel Route A/B product shells.
  - Disable AGDK `GameTextInput` (use custom lightweight `Win32InputConnection` -> IMM32 bridge) and disable Phase-2 continuous `Swappy` frame pacing (replace with event-driven wakeup on message/dirty-surface updates).
  - Open motion event filters and enable full stylus/mouse/touchpad axes (`X`, `Y`, `PRESSURE`, `TILT`, `ORIENTATION`, `DISTANCE`, `TOUCH_MAJOR`, `VSCROLL`, `HSCROLL`), apply edge-gesture exclusion (`systemGestureExclusionRects`), and suppress right-click / stylus-button back navigation.
  - Keep custom hooks against `GameActivity` strictly bounded and covered by WP2.5 integration tests so AAR upgrades remain manageable.
- **Migration Note**: P0 shell classes under `android/app/src/main/kotlin/com/recomp/host/` compile cleanly on platform `Activity` while `android.useAndroidX=false`; WP2.5 enables AndroidX + AGDK Prefab (`androidx.games:games-activity`) and switches `RecompGameActivity` to extend `GameActivity`.

---

## D-02: Minimum Android API Level & System Font Discovery

- **Decision**: **Lock `minSdk = 29` (Android 10+)** (`targetSdk = 34`, `compileSdk = 36`).
- **Rationale**:
  - Guarantees native NDK `ASystemFontIterator` / `AFontMatcher` / `AFont_getCollectionIndex` for deterministic `en` / `ja` / `zh-cn` / `zh-tw` CJK TTC face selection without maintaining legacy `/system/etc/fonts.xml` parsers.
  - Guarantees native ARM64 ELF TLS (`-fno-emulated-tls`) and `View.setSystemGestureExclusionRects` for stylus canvas edge protection.
- **Consequences**: Devices below Android 10 are explicitly out of scope unless a future ADR adds a dedicated font-discovery fallback package.

---

## D-03: CRT & Pure-PE Wine System DLL Recompilation Boundary and Pipeline

- **Decision**:
  1. **Pinned Upstream Wine Source**:
     - Repository: `https://github.com/wine-mirror/wine.git`
     - Tag: **`wine-12.0-rc3`** (annotated tag object `2578fa8d52380cde71faae923be60e35be48050d`)
     - Commit SHA: **`c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32`** (`2026-12-18`, `Release 12.0-rc3.`)
     - Local checkout convention: sibling directory `../wine` (overridable via `WINE_SRC_DIR` or `scripts/toolchain.local.psd1` `WineSrcDir`; never committed inside `SAI2-Native`).
  2. **Pipeline**: **"Controlled LLVM Compile/Link + Companion Metadata"** (`x86_64-w64-mingw32-clang` + `lld-link` with `-DWINE_NO_DEBUG_MSGS`, constrained ISA `-mno-avx*`, `-fno-optimize-sibling-calls`, `-fno-reorder-blocks-and-partition`, unstripped DWARF + jump-table/leaf metadata sidecar -> unified `tools/lifter_x64.py` -> independent `librecomp_<name>.so`).
     - Never bypass `lld-link` to feed raw `.s` into the lifter, and do not disassemble opaque upstream binary releases.
  3. **Module Boundary** (empirically verified `unixlib_hint=False` in `wine-12.0-rc3`):
     - **Recompiled Wine Pure-PE Track** (each built as an independent `librecomp_<name>.so` for LGPL-2.1 compliance):
       - Core CRT: `ucrtbase.dll` (on-demand: `msvcrt.dll`, `vcruntime140.dll`)
       - Batch 1 (M2/M3): `shlwapi.dll`, `shcore.dll`, `comctl32.dll`, `usp10.dll`
       - Batch 2 (M3/M4 Shell & COM closure): `shell32.dll`, `ole32.dll`, `combase.dll`, `oleaut32.dll`, `rpcrt4.dll`
       - Optional on-demand: `uxtheme.dll`, `version.dll`, `propsys.dll`
     - **Native HLE Direct Track (Strictly NOT Wine)**: `ntdll.dll`, `kernel32.dll`, `kernelbase.dll`, `user32.dll`, `gdi32.dll`, `advapi32.dll`, `imm32.dll`, `wintab32.dll`, `comdlg32.dll`, `userenv.dll`, `dwmapi.dll`, `mscms.dll`, `winmm.dll` (plus SAF `CLSID_FileOpen/SaveDialog` intercepts inside `ole32`/`shell32`).

---

## D-07: Native Windows x64 Reference Compiler & Runtime Baseline

- **Decision**: **Lock `MartinStorsjo.LLVM-MinGW.UCRT` `23.1.8` (`23.1.8-20261215`, Clang `23.1.8` / LLVM `8bd1f7f0e77138b8a5a310dd1d74e74510aa32a3`)** as the sole primary x64 reference compiler and Wine pure-PE compiler.
- **Guardrails**:
  - `windows-native` baselines (`tests/x64/baselines/windows-native/`) and `android-arm64` device results (`tests/x64/baselines/android-arm64/`) are strictly separated and carry compiler/OS/host metadata.
  - MSVC / `clang-cl` may only be added later as a separate candidate baseline directory and must never be cross-compared against LLVM-MinGW UCRT hashes or timings.
- **Verification**: Verified in commit `7e9fb34` (`tests/x64/baselines/windows-native/wp04-golden.json`: `tier1_semantics.exe` exit `0`, `bench_sai2_blend.exe` deterministic 3/3 pixel hash `0x3C979C9DB88FA157`).

---

## Localization `.lpk` Sourcing Policy (Testing Stage vs. Release Gate)

- **Decision (Current Development & Testing Stage)**:
  - Do **not** recompile or load third-party MinHook/RWX-trampoline `userenv.dll` hijackers.
  - During internal P1–P3 development and testing, generate pure-data `sai2_zh_cn.lpk` / `sai2_zh_tw.lpk` dictionaries at **build time** via an offline extractor script reading a locally supplied `userenv.dll`, paired with `target_exe_sha256` verification, pre-boot `.rdata` pointer-table patching, and clean-room `sai2.ini` `[Locale]` HLE interception.
- **Compliance Guardrail (Mandatory Pre-Release Gate — R-17)**:
  - Never commit `userenv.dll`, extracted `.lpk` payloads, or proprietary `sai2.exe` binaries to the repository.
  - Before any public APK release, replace test-extracted `.lpk` dictionaries with clean-room authored or explicitly licensed translation packs (or ship without bundled third-party translations, falling back cleanly to native `en`/`ja`).

---

## Deferred Decisions (Not Blocking P0 Exit)

| ID | Topic | Target Freeze | Status |
| :--- | :--- | :--- | :--- |
| `D-04` | GDI + D3D11 hybrid composition (`VkDevice` sharing vs `AHardwareBuffer`) | Post-M3 / before WP4.3 | Deferred (SAI 2 uses CPU GDI + Skia Raster) |
| `D-05` | Legacy OpenGL 1.x/2.x (`ANGLE` vs `gl4es`) | P4 scope freeze | Deferred |
| `D-06` | Quantified stylus latency & brush throughput release thresholds | M2 review | Deferred until M2 on-device SAI 2 baseline |

---

## P0 / M0 Exit Verification Summary

- **WP0.1**: Local Windows x64 toolchain 100% `READY` (`LLVM-MinGW UCRT 23.1.8`, `Ninja 1.13.2`, `ccache 4.14.4`, `CMake 3.31.6`, `NDK 28.2`, `Gradle 8.13`, `Python 3.11 + capstone`, `adb 1.0.41`, `Wine wine-12.0-rc3`).
- **WP0.2**: On-device Android 16 (API 36, `SM8750P`, `arm64-v8a`) probe passed (`tests/x64/baselines/android-arm64/wp02-device-probe.json`: `low39_ok=true` at `0x100000000`, `4 MiB` host stack `ok=true`, `eh_tests` 100k unwinds `sp_delta=0`).
- **WP0.3**: Decisions `D-01`, `D-02`, `D-03`, `D-07`, `.lpk` testing policy, and `docs/SBOM.md` finalized; `wine-12.0-rc3` (`c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32`) verified pure-PE across all 15 candidate DLLs.
- **WP0.4**: Native Windows x64 golden baseline archived (`tests/x64/baselines/windows-native/wp04-golden.json`).
