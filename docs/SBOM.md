# Software Bill of Materials (SBOM) & License Compliance Matrix

- **Project**: `SAI2-Native` (`feature/x64-base`)
- **Last Updated**: 2026-12-20 (WP0.3 P0 Closure)
- **Related ADR**: `docs/adr/WP0.3-decisions.md`

---

## 1. Runtime & APK-Bundled Components

| Component | Version / Pinned Ref | License | Ships in APK | Compliance Obligations & Architectural Isolation |
| :--- | :--- | :--- | :--- | :--- |
| **Wine Pure-PE System DLLs** (`ucrtbase`, `shlwapi`, `shcore`, `comctl32`, `usp10`, `shell32`, `ole32`, `combase`, `oleaut32`, `rpcrt4`; optional `uxtheme`, `version`, `propsys`, `msvcrt`, `vcruntime140`) | Tag `wine-12.0-rc3` / Commit `c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32` (`https://github.com/wine-mirror/wine.git`) | **LGPL-2.1-or-later** | Yes (independent `.so`) | 1) Each DLL is compiled from pinned Wine source via reproducible controlled-LLVM scripts (`Corresponding Source` archive).<br>2) Strictly linked and loaded as independent `librecomp_<name>.so` via `dlopen` so users can relink/replace LGPL modules without altering proprietary or Apache/MIT host code.<br>3) Zero `unixlib` dependencies verified across all 15 DLL directories in `wine-12.0-rc3`. |
| **mimalloc** | v2.x (WP1.2 pin) | **MIT** | Yes | Include MIT copyright notice in APK `NOTICE`; forced `mi_option_disallow_os_alloc=1` bound to low-39-bit Guest VMA. |
| **Skia** | Prebuilt CPU Raster (WP2.2 pin) | **BSD-3-Clause** | Yes | Include BSD-3-Clause notice in APK `NOTICE`. |
| **FreeType** | Paired with Skia (WP2.2 pin) | **FTL** (dual FTL / GPLv2) | Yes | Explicitly elect **FreeType License (FTL)** and include credit notice in APK `NOTICE`. |
| **HarfBuzz** | Paired with Skia (WP2.2 pin) | **MIT (Old MIT)** | Yes | Include MIT copyright notice in APK `NOTICE`. |
| **Android Game Development Kit (`GameActivity`)** | AndroidX Prefab AAR (WP2.5 pin, `D-01` Route B) | **Apache-2.0** | Yes | Retain Apache-2.0 `NOTICE`; document any subclass overrides / patches per R-12. |
| **Localization Dictionaries (`.lpk`)** | Build-time extracted from local `userenv.dll` (**testing only**) | **Internal test only — NOT cleared for public redistribution** | Local dev/test builds only | **Release Gate (R-17)**: Never commit `userenv.dll` or extracted `.lpk` files to Git; replace with clean-room authored or explicitly licensed translations (or omit bundled third-party dictionaries) before any public release. |

---

## 2. Host-Only Offline Toolchain (Never Bundled in APK)

| Component | Version / Pinned Ref | License | Ships in APK | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **LLVM-MinGW (UCRT)** (`D-07`) | `23.1.8-20261215` (Clang `23.1.8`, LLVM `8bd1f7f0e77138b8a5a310dd1d74e74510aa32a3`) | Apache-2.0 with LLVM-exception / ISC | **No** | Primary Windows x64 reference compiler & controlled-LLVM Wine PE builder. |
| **Android NDK / Clang** | `28.2.13676358` (Clang `19.0.1`) | Apache-2.0 with LLVM-exception | `libc++_shared.so` only | ARM64 cross-compilation (`aarch64-linux-android34`) + `llvm-objdump`/`llvm-strip`/`llvm-symbolizer`. |
| **Capstone** | `5.0.9` | **BSD-3-Clause** | **No** | Offline x86_64 disassembly in `tools/lifter_x64.py` & `tools/reg_promote_pass.py`. |
| **Unicorn Engine** | Optional host install | **GPL-2.0** | **No** | **Strict Isolation**: Used exclusively in offline `tools/diff_oracle.py`; never linked into Android runtime or packaged into APK. |
| **pefile** | Optional host install | **MIT** | **No** | Optional offline helper for `tools/symbolize_crash.py`; `tools/pe_version.py` and `lifter_x64.py --inspect-only` use Python stdlib. |
| **CMake / Ninja / ccache / Gradle** | CMake `3.31.6`, Ninja `1.13.2`, ccache `4.14.4`, Gradle `8.13` | BSD-3 / Apache-2.0 / GPL-3.0 (build tools) | **No** | Build orchestration only. |

---

## 3. Deferred Optional Phase-4 Graphics Libraries (Not Used by SAI 2)

| Component | License | Status |
| :--- | :--- | :--- |
| **DXVK Native** | zlib/libpng | Deferred (`D-04`, Phase 4) |
| **ANGLE** | BSD-3-Clause | Deferred (`D-05`, Phase 4) |
| **gl4es** | MIT | Deferred (`D-05`, Phase 4, opt-in only) |

---

## 4. User-Supplied Proprietary Binaries

Target Windows applications (e.g., `sai2.exe`, user-supplied plugins or localized `userenv.dll`) remain strictly user-supplied local inputs. They are **never committed** to this repository and are excluded from source distribution.
