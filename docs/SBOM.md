# Software Bill of Materials (SBOM) & License Compliance Matrix

- **Project**: `SAI2-Native` (`feature/x64-base`)
- **Last Updated**: 2026-12-24 (runtime/app boundary migration and HRESULT consolidation; no dependency or license change)
- **Related ADRs**: `docs/adr/WP0.3-decisions.md`, `docs/adr/WP4.6-p4-decisions-and-release-checklist.md`

**Revision note (2026-12-24):** SAI2-specific runtime sources moved to `apps/sai2/`, the application boundary was made explicit, and common Win32 HRESULT/window-style constants were centralized. These are source-organization changes only: no new third-party component, license obligation, or linkage was introduced. The component inventory and compliance obligations below remain unchanged.

---

## 1. Runtime & APK-Bundled Components

| Component | Version / Pinned Ref | License | Ships in APK | Compliance Obligations & Architectural Isolation |
| :--- | :--- | :--- | :--- | :--- |
| **SAI2-Native Core Runtime (`librecomp_runtime_core.so`)** (`ntdll`/`KernelCore`/`advapi32`/`userenv`, clean-room line-preserving INI HLE, Win32 User32/GDI/IMM32/WinTab HLE, SAF/COM dialogs, D3D11/WGL/Hybrid HLE proxies, Dual-Stack Crash Reporter) | Workspace clean-room C++20 | Project license (clean-room, zero GPL/LGPL linkage) | Yes (stripped; unstripped archived) | Strictly zero third-party INI libraries, zero Wine C/Unixlib source, and zero GPL dependencies linked into `librecomp_runtime_core.so`. |
| **Wine Pure-PE System DLLs** (`ucrtbase`, `shlwapi`, `shcore`, `comctl32`, `usp10`, `shell32`, `ole32`, `combase`, `oleaut32`, `rpcrt4`; optional `uxtheme`, `version`, `propsys`, `msvcrt`, `vcruntime140`) | Tag `wine-12.0-rc3` / Commit `c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32` (`https://github.com/wine-mirror/wine.git`) | **LGPL-2.1-or-later** | Yes (independent `.so`) | 1) Compiled from pinned Wine source via reproducible controlled-LLVM scripts (`tools/build_wine_pe.py` + `Corresponding Source` archive).<br>2) Strictly isolated as independent `-fvisibility=hidden` `librecomp_<name>.so` modules loaded via `dlopen` so users can relink/replace LGPL modules without modifying host code.<br>3) Zero `unixlib` dependencies verified across all 15 DLL directories in `wine-12.0-rc3`. |
| **Android System Native Libraries** (`libvulkan.so`, `libEGL.so`, `libGLESv3.so`, `libandroid.so`, `liblog.so`) | Android API 29+ (`D-02`, verified API 36) | Android Platform System Library (OS-provided) | **No** (dynamically loaded via `dlopen` / NDK stubs) | Dynamically opened on demand by WP4.1–WP4.3 HLE proxies; zero static link overhead for CPU GDI apps such as SAI 2. |
| **mimalloc** | v2.x (optional `third_party/mimalloc`) | **MIT** | Optional | Include MIT copyright notice in APK `NOTICE` when enabled; forced `mi_option_disallow_os_alloc=1` bound to low-39-bit Guest VMA. |
| **FreeType** | `VER-2-15-0` / commit `37515cf56ba3349656049edbed89ffc6f6466f2d` (`third_party/freetype`, shallow submodule) | **FreeType License (FTL)** option (not GPLv2) | Yes (static in `librecomp_runtime_core.so`) | Pure C, static, self-contained. Provides face/TTC metrics and antialiased glyph masks. Disable system zlib/bzip2/PNG/HarfBuzz integrations/Brotli; FreeType's own internal gzip remains. Include FTL notice and source provenance in `NOTICE`. |
| **HarfBuzz** | `15.2.0` / commit `ed51d202cfd0c29372d3ee056eb0dc715688a410` (`third_party/harfbuzz`, shallow submodule) | **MIT** | Yes (static in `librecomp_runtime_core.so`) | Static shaping with FreeType interop only; subset, tests, utils, raster, vector and GPU helpers disabled. Include MIT notice and source provenance in `NOTICE`. |
| **Skia** | Optional prebuilt CPU Raster (`third_party/skia`) | **BSD-3-Clause** and bundled third-party notices | Optional | Include BSD-3/FTL/MIT notices for the Skia artifact actually linked. FreeType/HarfBuzz text shaping no longer depends on this optional prebuilt directory. |
| **Android Game Development Kit (`GameActivity`)** | AndroidX Prefab AAR (`D-01` Route B) | **Apache-2.0** | Yes | Retain Apache-2.0 `NOTICE`; keep subclass overrides bounded and regression-tested. |
| **Localization Dictionaries (`.lpk`)** | Build-time extracted from local `userenv.dll`, then per-PE rebound with `tools/rebind_lpk.py` (**internal testing only**) | **NOT cleared for public redistribution** | Internal dev/test only | **Mandatory Release Gate (R-17)**: Never commit `userenv.dll` or extracted `.lpk` payloads to Git; private CI baselines and `docs/localization-lpk.md` are testing-only. Replace with clean-room authored or explicitly licensed translation packs (or omit third-party dictionaries, falling back to native `en`/`ja`) prior to any public release. |
| **SAI2 Launcher Artwork (`sai-icon.ico` → generated PNGs)** | Build-time Kotlin/JVM `GenerateSai2LauncherIcons` from locally supplied private ICO (**internal testing only**) | **NOT cleared for public redistribution** | Internal dev/test only | Never commit the private ICO or generated launcher resources. See `docs/sai2-launcher-icons.md`; replace/omit before public release. |

---

## 2. Optional Phase-4 Third-Party 3D Backends (Per-App Manifest Opt-In)

| Component | License | Decision (`WP4.6`) | Ships in SAI 2 APK | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **DXVK Native** (optional shader/full-D3D11 backend behind `d3d11_dxvk_proxy.cpp`) | zlib/libpng | `D-04` (Shared `VkDevice` + `AHardwareBuffer`) | **No** | SAI 2 uses `PresentMode::CpuGdiOnly`; D3D11 apps opt in via `apps/<app>/manifest.json`. |
| **ANGLE (Vulkan Backend)** | BSD-3-Clause | `D-05` (Default OpenGL backend) | **No** | Default WGL/OpenGL Core backend on Android Vulkan; include BSD-3 notice when bundled. |
| **gl4es** | MIT | `D-05` (Opt-in only for OpenGL 1.x/2.x) | **No** | Strictly excluded unless a target app manifest explicitly requests fixed-pipeline OpenGL 1.x/2.x. |

---

## 3. Host-Only Offline Toolchain (Never Bundled in APK)

| Component | Version / Pinned Ref | License | Ships in APK | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **LLVM-MinGW (UCRT)** (`D-07`) | `23.1.8-20261215` (Clang `23.1.8`) | Apache-2.0 with LLVM-exception / ISC | **No** | Sole primary Windows x64 reference compiler & controlled-LLVM Wine PE builder. |
| **Android NDK / Clang** | `28.2.13676358` (Clang `19.0.1`) | Apache-2.0 with LLVM-exception | `libc++_shared.so` only | ARM64 cross-compilation (`aarch64-linux-android34`), `llvm-objdump.exe`, `llvm-strip.exe`, `llvm-symbolizer.exe`. |
| **Capstone** | `5.0.9` | **BSD-3-Clause** | **No** | Offline x86_64 disassembly in `tools/lifter_x64.py`, `tools/reg_promote_pass.py`, and `tools/symbolize_crash.py`. |
| **Unicorn Engine** | Optional host install | **GPL-2.0** | **No** | **Strict Isolation**: Offline `tools/diff_oracle.py` only; never linked into Android runtime or packaged in APK. |
| **CMake / Ninja / ccache / Gradle** | CMake `3.31.6`, Ninja `1.13.2`, ccache `4.14.4`, Gradle `8.13` | BSD-3 / Apache-2.0 / GPL-3.0 (build tools) | **No** | Native Windows x64 build orchestration only (zero Wine host dependency). |

---

## 4. User-Supplied Proprietary Binaries

Target Windows applications (e.g., `sai2.exe`, user-supplied plugins or localized `userenv.dll`) remain strictly user-supplied local inputs. They are **never committed** to this repository and are excluded from source distribution. CI may download the official public alpha ZIP into the ephemeral, Git-ignored `private/payload` directory solely to build a non-redistributable debug artifact; no vendor binary is committed or published by the repository.
