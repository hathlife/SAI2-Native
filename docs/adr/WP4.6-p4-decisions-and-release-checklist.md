# WP4.6 Phase-4 Architecture Decisions (`D-04`..`D-06`) & Product Release Sign-Off Checklist

- **Branch**: `feature/x64-base`
- **Milestone**: P4 / M4 Productization Closure (`WP4.1`–`WP4.6`)
- **Date**: 2026-12-20
- **Build & Verification Host**: Native Windows x64 (`AMD64`, LLVM-MinGW UCRT `23.1.8`, Android NDK `28.2.13676358`, CMake `3.31.6`, Ninja `1.13.2`, ccache `4.14.4`, Gradle `8.13`). **Zero Wine host runtime dependency.**
- **Verified Target Hardware**: Android 16 (API 36), `arm64-v8a`, `SM8750P` / `Adreno (TM) 830` (`OPD2413`).

---

## 1. Frozen Phase-4 Decisions (`D-04`, `D-05`, `D-06`)

### D-04: GDI + 3D Hybrid Composition Architecture
- **Decision**: **Single-Presenter Shared `VkDevice` + `AHardwareBuffer` Zero-Copy Transport** (`runtime/include/hybrid_compositor.hpp`, `runtime/src/gfx/hybrid_compositor.cpp`).
- **Rules**:
  - `PresentMode::CpuGdiOnly` remains the default for 2D GDI applications (including SAI 2) with zero Vulkan swapchain overhead and event-driven presentation (no Swappy).
  - `PresentMode::HybridVulkanSharedDevice` shares the exact `VkDevice` exposed by `get_shared_vulkan_handles()` (`WP4.1`) and allocates an Android API 29+ `AHardwareBuffer` (`AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM`) for GDI UI + 3D viewport composition.
  - Concurrent CPU `ANativeWindow_lock` while 3D Vulkan owns the surface is intercepted cleanly (`PresentStatus::RejectedOwnershipConflict`), preventing kernel `EINVAL` crashes.
- **Verification**: Passed live on Android 16 (`Adreno 830`, `shared_vk=1`, `ahb=1`, `rejected_dual=2`, GDI toolbar + Vulkan 3D viewport pixels exact in `tests/x64/baselines/android-arm64/wp46-p4-device.json`).

### D-05: Win32 OpenGL / WGL Backend Policy
- **Decision**: **App-Manifest Selection with `AngleVulkan` Default; `Gl4esFixedFunction` Strictly Opt-In** (`runtime/include/wgl_angle_proxy.hpp`, `runtime/src/gfx/wgl_angle_proxy.cpp`).
- **Rules**:
  - Default OpenGL/WGL path uses Android `libEGL.so` + `libGLESv3.so` (ANGLE/Vulkan-GLES driver), keeping SAI 2 APK size unaffected (`0` bundled GL libraries).
  - Legacy fixed-pipeline OpenGL 1.x/2.x (`glBegin`/`glVertex3f`/`glColor4f`/`glEnd`) is enabled only when a target app manifest explicitly selects `Gl4esFixedFunction`.
  - All `wglGetProcAddress` dynamic stubs live strictly inside low-39-bit synthetic HLE VA space (`(va >> 39) == 0`) with 64-bit `GLsizeiptr`/`GLintptr`/pointer and XMM float ABI marshaling.
- **Verification**: Passed live on Android 16 (`Adreno 830`, OpenGL ES 3.2 hardware context, `4,253 fps`, lifted x64 OpenGL guest + fixed-pipeline mode verified in `tests/x64/baselines/android-arm64/wp46-p4-device.json`).

### D-06: Quantified Performance, Build, & Diagnostic Baselines
- **Decision**: Freeze the following verified baselines as regression gates for future PRs:
  - **SAI 2 Q15 Alpha Blend Throughput (`wp2b-sai2-device.json`)**: Exact mode `>= 1,500 MPixels/s` (measured `1,570`–`1,574 MPixels/s`, deterministic FNV-1a `0x3C979C9DB88FA157` matching `wp04-golden.json`); Fast mode (`-DRECOMP_FAST_PMULHRSW`) `>= 2,000 MPixels/s` (measured `2,142 MPixels/s`); hotspot inner loop `0` `x0` memory ops & `0` vector stack spills (re-confirmed after WP4.5 per-insn `#line` + low-page UB guard).
  - **3D Hardware Acceleration (`wp46-p4-device.json`)**: `>= 60 fps` sustained (measured D3D11/Vulkan `3,408.6 fps`, WGL/EGL `4,253.1 fps`), `100%` of COM proxies and `Map()` pointers satisfy `(va >> 39) == 0` with transparent shadow copy-back on high-VA/TBI pointers.
  - **10 MB Multi-Module Incremental Build (`wp44-incremental-build.json`)**: `< 15 s` per local edit (measured `1.617 s` for 1 generated chunk, `1.148 s` for 1 HLE file, `0.052 s` Ninja no-op, `0` mtime changes on Write-If-Changed re-lift, `4.766 s` `ccache` warm rebuild with `46/46` hits, `0.390 s` Wine deterministic cache hit, `link_pool=2` peak memory bounded).
  - **Crash Symbolization Accuracy (`wp46-p4-device.json`)**: `0`-byte drift from Android 16 stripped-`.so` hardware `SIGSEGV` -> offline `tools/symbolize_crash.py` + archived unstripped `.so` (`crash_carrier.dll!0x0000101c` -> `mov dword ptr [rax], 0xdeadbeef`; Wine `version.dll!VerInstallFileA @ version.c:113`).

---

## 2. Full Phase P0–P4 Verification Matrix

| Phase | Baseline Artifact | Scope Verified | Status |
| :--- | :--- | :--- | :--- |
| **P0** | `tests/x64/baselines/windows-native/wp04-golden.json`<br>`tests/x64/baselines/android-arm64/wp02-device-probe.json` | Native Windows x64 toolchain, golden pixel hash `0x3C979C9DB88FA157`, Android 16 low-39-bit VMA & 4 MiB stack probe | **PASS** |
| **P1** | `tests/x64/baselines/windows-native/wp15-eh-golden.json`<br>`tests/x64/baselines/android-arm64/wp15-eh-device.json` | Win64 SEH (`__C_specific_handler`), C++ EH (`__CxxFrameHandler3`), 100k unwinds `sp_delta=0`, EH-5 `SIGSEGV`/div-by-zero | **PASS** |
| **P2A** | `tests/x64/baselines/android-arm64/wp2a-gui-device.json` | User32 4-level pump/reentrancy, GDI top-down/bottom-up DIB & XOR ROP, `ASystemFontIterator` TTC fonts, IMM32/IME | **PASS** |
| **P2B** | `tests/x64/baselines/android-arm64/wp2b-sai2-device.json` | WinTab 1.4 HLE, anti-pen/mouse double-fire, `RegPromoteAnalysis` (`off/on`), 4 NEON peepholes, `bench_sai2_blend` exact/fast | **PASS** |
| **P3** | `tests/x64/baselines/android-arm64/wp34-p3-device.json` | 7 Appendix I.4 gates: multi-module loader, Wine `12.0-rc3` controlled LLVM PE (`version.dll`), `ntdll`/`KernelCore`/clean-room INI, 4-locale `.lpk`, SAF shadow lease & COM `IFileDialog` | **PASS** |
| **P4** | `tests/x64/baselines/windows-native/wp44-incremental-build.json`<br>`tests/x64/baselines/android-arm64/wp46-p4-device.json` | D3D11/Vulkan (`Adreno 830`), WGL/EGL, Hybrid GDI+3D (`AHardwareBuffer`), 10 MB incremental build + `ccache` + strip/archive, Dual-Stack `SIGSEGV` + offline symbolization, P1–P3 full regression + Gradle `sai2` Kotlin check | **PASS** |

---

## 3. Product Release Sign-Off Checklist

- [x] **Native Windows x64 Pipeline Only**: All reference builds, benchmarks, Wine pure-PE builds, and crash symbolization execute natively on Windows x64 (`LLVM-MinGW UCRT 23.1.8`, `NDK 28.2`, `Ninja`, `ccache`, `Python 3.11`). Wine is never used as a host validation oracle.
- [x] **APK Stripping & Symbol Archiving**: `RECOMP_STRIP_APK_SO=ON` archives full `-gline-tables-only` unstripped binaries under `<build>/symbols/arm64-v8a/librecomp_*.so` (verified `.debug_line` present) and strips all `.debug_*` sections from APK-facing `.so` artifacts (verified `0` debug sections, `-72.0%` size reduction on `librecomp_runtime_core.so`).
- [x] **Module Symbol Isolation**: All recompiled PE shared libraries compile with `-fvisibility=hidden` (exporting only `recomp_get_module_desc`), preventing cross-module ELF interposition and PLT overhead.
- [x] **SBOM & LGPL-2.1 Compliance**: `docs/SBOM.md` updated; Wine `12.0-rc3` (`c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32`) modules ship strictly as independent `librecomp_<name>.so` dynamic libraries with reproducible build scripts (`tools/build_wine_pe.py`); `librecomp_runtime_core.so` remains clean-room.
- [ ] **Pre-Public-Release Mandatory Gate (R-17)**: Replace build-time test-extracted `.lpk` files (never committed to Git) with clean-room authored or explicitly licensed localization packs—or omit third-party `.lpk` payloads so runtime defaults cleanly to native `en`/`ja`—before publishing any external APK.
- [x] **Crash Diagnostics Runbook**:
  1. Collect Android Tombstone or `RECOMP_CRASH_LOG_PATH` dual-stack crash report from device.
  2. Retrieve matching release archive `symbols/arm64-v8a/librecomp_*.so` and Wine `*.meta.json`.
  3. Run on Windows x64:
     `powershell -File scripts/p0-workflow.ps1 -Action symbolize -LogFile <crash.log> -SymDir <symbols/arm64-v8a> -PeDir <pe_dir>`
- [x] **Rollback & Support Notes**:
  - Each recompiled Wine module and app override is decoupled behind `ModuleManager` (`librecomp_<name>.so`) and `apps/<app>/manifest.json`; rolling back a Wine tag or app patch requires only reverting the pinned `wineCommit` or replacing the single `.so` artifact.
  - Users encountering GPU driver regressions in hybrid 3D apps can force `PresentMode::CpuGdiOnly` or switch OpenGL backend between `AngleVulkan` and `Gl4esFixedFunction` via manifest without rebuilding core runtime.
  - Known residual constraints: Multi-vendor GPU matrix (Mali / older Adreno) and external stylus ROM IME quirks require device-lab sampling prior to wide public rollout (per Section 7.3).
