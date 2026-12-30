# SAI2-Native

**An experimental, app-extensible Windows x64 PE → Android ARM64 static recompilation and packaging toolchain. Current end-to-end reference target: PaintTool SAI Ver.2 x64.**

Languages: **English** · [简体中文](README.zh-cn.md) · [日本語](README.ja.md) · [Русский](README.ru.md)

> [!IMPORTANT]
> **No public SAI2-Native APK is offered here, and this is not a consumer-ready download page.** This is an experimental developer/research workspace. You must build it yourself with your own legally obtained, compatible SAI2 x64 executable and understand the current per-build limitations below.

> [!WARNING]
> This is an unofficial interoperability research project. It is not affiliated with, endorsed by, or sponsored by SYSTEMAX Software Development. PaintTool SAI is a product and trademark of SYSTEMAX. No SAI executable, licence, certificate, artwork, or third-party translation pack is committed to this repository. A private build or CI artifact may contain a vendor binary supplied for testing; do not redistribute it or treat it as licensed public distribution.

> [!NOTE]
> **Lineage:** SAI2-Native builds on the codebase and experimental runtime foundations of the earlier **[RA3-Native](https://github.com/blackorange-sketch/RA3-Native)** project for Red Alert 3. Some inherited RA3 runtime/GPU sources remain in the tree, but the active direction, target integration, build pipeline and validation baseline have moved to SAI2-Native. This shared history is provenance only: it is not an endorsement, and it does not imply that RA3 gameplay or the former release flow is still a maintained or validated path. This README replaces the inherited RA3 landing page.

## Contents

- [Project status](#project-status)
- [Reference development device](#reference-development-device)
- [What is implemented](#what-is-implemented)
- [Quick start for developers](#quick-start-for-developers)
- [Input and HUD](#input-and-hud)
- [How it works](#how-it-works)
- [Repository layout](#repository-layout)
- [Private build inputs](#private-build-inputs)
- [Build and CI](#build-and-ci)
- [Known limitations](#known-limitations)
- [License](#license)
- [Legal and trademarks](#legal-and-trademarks)
- [Documentation](#documentation)

## Project status

**Maturity: developer/research preview.** Expect rough edges, missing device coverage, and API/profile assumptions that can change between Alpha builds. There is no promise of a stable installer, broad hardware compatibility, or schedule.

The architecture is being generalized around per-application manifests, hooks and runtime boundaries. That is a direction, not a claim of universal compatibility: `apps/sai2` is currently the only `android_gui` target with end-to-end validation. `apps/7za_cli` and `apps/sqlite3_cli` are `cli_only` runtime/loader verification carriers; they do not demonstrate arbitrary Windows GUI application support or ready-made Android packaging.

The maintained SAI2 profiles at the time of writing are:

| Target | Profile | Evidence level |
|---|---|---|
| Alpha **2026-12-21** (`sai2.exe`) | `apps/sai2/profiles/sai2_6b28887b.json` | Current validated baseline: lift/build, APK launch, profile-matched titlebar policy, stylus-slot POC and localized UI were exercised on the development device |
| Alpha **2026-12-06** (previous x64 baseline) | `apps/sai2/profiles/sai2_6b1540f5.json` | Previous working baseline; kept with its validated profile and SFL policy |

A profile is matched by the PE `TimeDateStamp`, `SizeOfImage`, and SHA-256 in the target manifest. Other SAI2 Alpha builds may pass through the lifter and compile if their PE layout is compatible, but app-specific detection and overrides **fail closed** until a new profile has been reverse-engineered and validated. This is not a generic "any SAI version" build.

## Reference development device

The current SAI2 Android baseline was exercised on the following hardware (observed via ADB on 2026-12-24). It is a development reference snapshot, not a minimum requirement, recommended-device list, or compatibility guarantee.

| Component | Reference configuration |
|---|---|
| Tablet | OnePlus Pad 2 Pro (Chinese market name 一加平板 2 Pro), model OPD2413 (`OP615EL1`), 2400×3392 physical display at 420 dpi |
| Platform | Android 16 (API 36), arm64-v8a, Qualcomm SM8750P with Adreno 830 |
| Stylus | OnePlus Pencil Pro paired over Bluetooth; active pen events come from the built-in `touchpanel_pen` digitizer layer (`TOUCHSCREEN` and `STYLUS` sources, with pressure, tilt and orientation axes), while the paired pen also exposes HID "OnePlus Pencil Pro Mouse" / "Keyboard" endpoints |
| Other paired input | OnePlus Pad 2 Pro Keyboard; observed with the reference setup, not broad keyboard validation |
| External pen tablet | **Wacom Intuos Pro M**, connected by USB (Wacom USB `056a:0357`). Linux input exposes three logical devices: `Wacom Intuos Pro M Pen` (pressure 0–8191, tilt, distance, wheel and tip/eraser/side-button key events), `Wacom Intuos Pro M Pad` (ExpressKeys/wheel controls) and `Wacom Intuos Pro M Finger` (multitouch touchpad) |

The tablet is USB-enumerated with the axes/buttons above; complete SAI-side behavior for every axis and control still requires explicit device testing. Only the behavior observed on this reference setup should be treated as current evidence. Do not generalize pressure, button mapping, latency, or GPU results to other tablets, pens or drawing tablets without fresh testing.

## What is implemented

The reusable framework pieces and the current SAI2 reference target are separate evidence levels:

| Area | Current state |
|---|---|
| x64 lifter and ARM64 build | `tools/lifter_x64.py` emits C++ chunks, a dispatch table, manifest and unwind metadata; CMake/NDK builds `librecomp_sai2.so` and `librecomp_runtime_core.so`. The current Alpha lifter run reports 10,662 emitted functions, 78 chunks and zero unsupported instructions. |
| Android application | A custom Kotlin/JNI Activity (`jp.systemax.painttool.sai2`) hosts the SAI window on a SurfaceView. Debug APKs have been installed and launched on the development device. This is a single-device development baseline, not a compatibility matrix. |
| Win32/platform runtime | Clean-room C++ runtime with Win32/GDI/User32/IME/WinTab/SAF/Shell HLE (including FileViewer rename/delete with native delete confirmation and PE `RT_CURSOR` decoding), persistent low-39-bit guest memory, and profile-bound SAI2 app policies. The inherited legacy RA3 runtime and GPU code remain in the tree but are not the SAI2 primary path. |
| Input and UI shell | Target-neutral Kotlin/JNI host shell (`RecompTargetHostAdapter`) with SAI2-specific adapters isolated under `apps/sai2/android/kotlin/`, pen/touch routing, WinTab pressure path, hardware-keyboard Pre-IME hotkey routing + on-screen IME bridge, canvas PE tool cursors for USB drawing tablets (`PointerIcon.TYPE_NULL` + hardware-layered GPU overlay), stylus button mappings, and an experimental alternate-tool-slot POC under active device testing. |
| Build-time assets | PE fingerprints, SFL titlebar capabilities, profiles, LPK localization rebinding, and ICO→Android launcher icon generation are build inputs. LPK/ICO material is private and intentionally not committed. |
| CI | The Android workflow compiles a source-only ARM64 runtime/test pass first, then fetches the pinned official vendor alpha ZIP (ZIP + PE SHA-256 checked), lifts it and assembles a debug APK artifact. LPK and icon assets are optional private inputs. |

“Implemented” does not mean every feature is complete or verified on every pen, keyboard, GPU, Android version, or OEM ROM. Treat the tests and device notes in the linked manuals as the current evidence, not marketing claims.

## Quick start for developers

### Requirements

- Windows 10/11 x64 for the standard `scripts/p0-workflow.ps1` path (PowerShell). Linux/macOS can follow the direct command sequence in the local recompile manual.
- Python 3.11+ with Capstone **5.0.9** installed in the **same** interpreter passed to CMake.
- CMake ≥ 3.22 (tested 3.31.6), Ninja, Git with submodules.
- Android SDK platform/build-tools 36, NDK **28.2.13676358**, JDK 17, Gradle **8.13**.
- A legally obtained x64 `sai2.exe` from a supported Alpha build and an Android arm64 device for testing. Android `minSdk` is 29 (Android 10+); `targetSdk` is 34.

### Windows development build

The commands below build the current SAI2 Android reference target. From the repository root:

```powershell
git submodule update --init --recursive
powershell -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action doctor
powershell -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action build-debug-apk `
  -TargetApp sai2 -PeFile C:\path\to\sai2.exe
```

If automatic tool discovery needs help, copy `scripts/toolchain.local.psd1.example` to the Git-ignored `scripts/toolchain.local.psd1` and fill in local paths. `-Action doctor` reports the resolved Python/Android/CMake/Ninja/Java/Gradle tools.

The canonical local build:

1. resolves version metadata from the PE;
2. configures `build/apk-arm64` with the NDK toolchain and `RECOMP_EXTRA_PE_MODULES=sai2|<absolute-pe-path>`;
3. invokes the Python lifter from CMake and compiles `recomp_runtime_core` + `recomp_sai2`;
4. stages JNI libraries, the PE, optional INI/`init/` files and profiles;
5. runs Gradle and writes `android/app/build/outputs/apk/debug/app-debug.apk`.

Generated code stays under `build/`; the private executable is never committed. See the full manual for prerequisites, direct CMake commands, on-device checks and troubleshooting:

- [Local x64 Recompile Manual (English)](docs/local-recompile-manual.en.md)
- [本地 x64 重编译手册 (简体中文)](docs/local-recompile-manual.zh-cn.md)
- [ローカル x64 リコンパイル手順 (日本語)](docs/local-recompile-manual.ja.md)
- [Локальная перекомпиляция x64 (Русский)](docs/local-recompile-manual.ru.md)

## Input and HUD

The current shell is tailored around SAI2 and an Android tablet/phone with stylus and touch input:

- **Stylus and pressure:** routed through the guest WinTab/WM_POINTER bridge; actual pressure and pen behavior depend on the device and are still under device-level validation.
- **External USB pen-tablet tool cursors:** on the canvas, the OS pointer stays on `PointerIcon.TYPE_NULL` (avoiding Android `TYPE_CUSTOM` Binder bitmap uploads that flash the system arrow on pen-down) while SAI2's decoded PE `.rsrc` tool cursors (marquee, lasso, magic wand, move, text, zoom, hand, eyedropper, bucket, gradient, etc.) are rendered in a hardware-layered GPU overlay above the SurfaceView and brush-circle tools keep only SAI2's canvas-drawn brush outline; toolbars/panels keep Android's native system pointer and built-in active stylus behavior remains unchanged.
- **Touch gestures:** the HUD/runtime includes canvas gesture recognition and routing for touch input; keep device-specific findings explicit in issues.
- **On-screen IME & hardware keyboard hotkeys:** text input is bridged through per-HWND IMM32 tracking and semantic PE-table Text-tool detection, while external Bluetooth/USB keyboard shortcuts bypass Android IME in `dispatchKeyEventPreIme` (with queue-synchronized key state and automatic soft-keyboard suppression when a hardware keyboard is attached); the HUD also provides an input-method button for showing or hiding the Android keyboard.
- **Stylus button mapping:** the HUD exposes primary button, secondary button and physical eraser-end mapping choices.
- **Alternate tool slot POC:** a checkbox in that mapping dialog temporarily redirects SAI's primary tool slot to `Eraser`. It is in-memory only and restores the saved slot when disabled/closed. It requires the matching SAI profile and supports only validated builds. It is a proof of concept, not a promised general remapping system.
- **HUD controls & workspace full-screen:** the SAI2-Native strip provides language switching/restart, IME, stylus mapping, live diagnostics and the existing certificate-replacement research path. On profile-matched builds, host entries can optionally be injected into SAI2's SFL **Other** menu (hiding the Kotlin top/bottom chrome with four-corner cutout/rounded-corner safe padding, clean exit to Launcher, native `Window → Full Screen` `0/1/2` support with an entry exit-hint Toast on stage 2, and Back-key recovery). See [Workspace HUD, rounded-corner safe area & native Full Screen](docs/sai2-workspace-hud-fullscreen.en.md).

Do not assume undocumented gestures or shortcuts from other SAI Android projects. The shell and guest consume different input paths, and unsupported combinations remain experimental.

## How it works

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

- The SAI2 x64 code is statically translated **offline** and compiled to ARM64. There is no Winlator, Box64, or x64 CPU interpreter in this execution path.
- Win32 user32/GDI/IME/WinTab, SAF/COM and related operating-system services are provided by the clean-room runtime HLE. SAI2-specific hooks and validated profiles live under `apps/sai2/`.
- Optional Wine PE modules can be built separately with controlled LLVM/MinGW and supplied through `RECOMP_EXTRA_PE_MODULES`. This is distinct from running full Wine and is only exercised for recipes/artifacts that have been validated.
- The older inherited RA3 D3D9/OpenGL/Vulkan runtime sources remain for tree compatibility only. They are not evidence that those paths are used by SAI2.

### Runtime architecture

The product-runtime layering below is extracted from the host-Windows x64 architecture plan. It is intentionally separate from the Windows x64 development host and the build pipeline above; the route labels are those of the plan.

```text
┌─ Android ARM64 host ───────────────────────────────────────────────────────────
│  Host shell: Activity / GameActivity (Route B) or a custom thin shell (Route A)
│  SurfaceView / ANativeWindow / Choreographer / SAF / InputMethodManager
│  Native services: Skia CPU + FreeType/HarfBuzz, WinTab HLE, HLE stubs, fonts, clipboard
├─ ABI and scheduling boundary ──────────────────────────────────────────────────
│  MS x64 ↔ AAPCS64 thunk; call_guest_from_host; four-level message queue; SPSC input ring
│  GuestHeap / GuestVma (low 39-bit, no TBI); COM proxy; SAF shadow-path lease
├─ Guest x64 semantic runtime ───────────────────────────────────────────────────
│  Recompiled ARM64 code and lifter output, CPUContext, exception unwind, module manager, HLE dispatch
│  File/dialog HLE, Win32 state machines (windows, HDC, IMM32), WinTab context and packet packing
└────────────────────────────────────────────────────────────────────────────────
```

See the [runtime concept map](docs/x64-runtime-concept-map.en.md) for the detailed boundary history and maps.

## Repository layout

| Path | Purpose |
|---|---|
| `runtime/include/`, `runtime/src/` | Generic C++ runtime: loader, JNI bridge, Win32/GDI/IME/WinTab HLE, memory/threading, input routing |
| `apps/sai2/` | SAI2 manifest, overrides, SFL/window/cursor/gesture policies, PE-fingerprinted profiles, and SAI2-specific Kotlin host adapters (`apps/sai2/android/kotlin/`) |
| `apps/7za_cli/`, `apps/sqlite3_cli/` | `cli_only` verification carriers for the loader/runtime; not Android GUI/APK targets |
| `tools/` | Python x64 lifter/PE metadata, LPK extraction/rebind and optional Wine PE build helpers |
| `cmake/` | RecompModule integration, generated-source build and SDK stripping helpers |
| `android/`, `apps/sai2/{res,android/kotlin}` via manifest | Target-neutral Kotlin/JNI shell (`RecompTargetHostAdapter`), Gradle project, resources and build-time launcher icon generation |
| `scripts/` | Windows `p0-workflow.ps1`, toolchain discovery and local configuration example |
| `tests/` | Host/device independent probes and ARM64 on-device regression suites |
| `docs/` | Architecture maps, ADRs, SBOM, four-language local manuals and asset-pipeline notes |
| `.github/workflows/android.yml` | Source-only ARM64 check plus pinned-payload lift/APK build and artifact upload |

## Private build inputs

These files are intentionally **not committed** (see `.gitignore`):

| Input | Where / why |
|---|---|
| SAI2 x64 executable | `private/.../sai2.exe` or a path passed with `-PeFile`; required to lift, version metadata comes from the PE |
| Optional INI and `init/` data | Beside the PE for the local build; copied into APK assets if present |
| Localized LPK baseline | Derived internally from a locally supplied localization `userenv.dll`; never redistributable and not committed. `tools/rebind_lpk.py` rebinds translations by source string to the new PE's pointer slots. Missing baseline simply omits Chinese dictionaries; the HUD falls back coherently to native `ja`. |
| Launcher artwork | `private/.../sai-icon.ico` (or `-PlauncherIconIco=<path>`). The Kotlin build task generates `ic_launcher_sai2` resources. Without it the build keeps the inherited icon and logs a warning. |

**R-17 / release gate:** extracted translations, the private ICO, generated launcher PNGs and vendor binaries are for internal development/testing only and are **not cleared for public redistribution**. Replace them with clean-room authored or explicitly licensed assets, or omit them, before any public release. See [SBOM](docs/SBOM.md), [LPK rebinding](docs/localization-lpk.md), and [launcher icons](docs/sai2-launcher-icons.md).

## Build and CI

[`.github/workflows/android.yml`](.github/workflows/android.yml) is the CI path:

1. installs Python 3.11 + Capstone 5.0.9, JDK 17, Gradle 8.13, Android SDK 36 and NDK 28.2.13676358 and checks out submodules recursively;
2. always compiles the ARM64 runtime and test executables from source without a vendor binary;
3. downloads the **pinned official SYSTEMAX alpha ZIP**, verifies its SHA-256, extracts it only under ignored `private/`, verifies the extracted PE SHA-256, then lets CMake invoke the lifter and assembles the debug APK;
4. optionally downloads a private LPK baseline archive to reuse or rebind translation dictionaries for the target PE;
5. optionally downloads `sai-icon.ico` from the same private release for launcher generation;
6. uploads the debug APK + SHA-256 as a short-lived Actions artifact.

LPK baseline configuration uses repository variables `SAI2_LPK_BASELINE_REPO`, `SAI2_LPK_BASELINE_TAG`, `SAI2_LPK_BASELINE_SHA256` and secret `SAI2_LPK_BASELINE_TOKEN`. Optional icon pinning uses `SAI2_LAUNCHER_ICON_SHA256`. With no private baseline, the APK has no Chinese LPK; with no private icon asset, it keeps the inherited icon. CI artifacts containing the downloaded vendor PE are **private/controlled testing artifacts**, not a public release channel. Hosted runners compile ARM64 tests but cannot execute them on a device.

## Known limitations

- **Not yet a general-purpose Windows-to-Android converter.** The reusable core and target manifest plumbing exist, but only the SAI2 reference target has an end-to-end validated Android GUI/APK path. A new GUI target needs its own manifest/profile, HLE coverage, input/UI integration and device validation.
- **Development preview, not a mature port.** Expect incomplete features, device-specific issues and likely breaking changes.
- **Per-build profiles.** A new SAI2 Alpha needs its fingerprint, SFL style capability offsets/masks and tool-state fields validated. Unsupported builds fail closed for those features rather than guessing addresses.
- **Narrow device validation.** Development and checks in this workspace used an ARM64 Android device; other Adreno/Mali/PowerVR GPUs, OEM ROMs, Android versions, pens, keyboards and controllers are not broadly validated.
- **Localization is partial and conditional.** Rebound translations come from an existing 1908-entry test corpus; newer strings (and labels never covered by that corpus) may stay in their native language. LPK data cannot be publicly redistributed under the current R-17 gate.
- **Launcher artwork and vendor binary are not public assets.** The generated icon is target-specific and build-time only; remove/private-replace such assets before publishing a build.
- **Optional Wine module coverage is recipe-specific.** `tools/build_wine_pe.py` has only an explicit `version` recipe at present; the larger SBOM list is not a promise of automatic production module generation.
- **Windows PowerShell workflow is the canonical local path.** Direct CMake/Gradle commands for Linux/macOS are documented but receive less local validation in this workspace.
- Root-level files such as the inherited legacy `runtime/*.cpp` sources should not be used as a guide to the current SAI2 architecture; use the current docs and CMake source list.

## License

Repository-authored code is distributed under the [GNU General Public License v3.0](LICENSE), unless a file or component says otherwise. Third-party components remain under their own licences: FreeType (FTL), HarfBuzz (MIT), AndroidX GameActivity (Apache-2.0), optional Skia/mimalloc and separately built Wine PE modules (LGPL-2.1-or-later where applicable) are covered by the notices and source/relink responsibilities in the [SBOM](docs/SBOM.md). Do not interpret the repository licence as granting rights to SAI2 itself, its trademarks, vendor certificates, private translation data or borrowed artwork.

## Legal and trademarks

This is an unofficial, non-commercial research project and is not affiliated with, endorsed by, or sponsored by SYSTEMAX Software Development. **PaintTool SAI** is a product and trademark of SYSTEMAX. Obtain SAI only from SYSTEMAX's official channels and use it under your own licence. This repository contains no SAI executable or licence; do not use it to bypass licensing, and do not redistribute private APKs or extracted vendor assets.

## Documentation

- [Software Bill of Materials & licence matrix](docs/SBOM.md)
- [Runtime concept map](docs/x64-runtime-concept-map.en.md) ([中文](docs/x64-runtime-concept-map.zh-cn.md), [日本語](docs/x64-runtime-concept-map.ja.md), [Русский](docs/x64-runtime-concept-map.ru.md))
- [Workspace HUD, SFL "Other" menu injection, rounded-corner safe area & native Full Screen](docs/sai2-workspace-hud-fullscreen.en.md) ([简体中文](docs/sai2-workspace-hud-fullscreen.zh-cn.md), [日本語](docs/sai2-workspace-hud-fullscreen.ja.md), [Русский](docs/sai2-workspace-hud-fullscreen.ru.md))
- [Localization LPK rebinding](docs/localization-lpk.md)
- [Kotlin launcher-icon generation](docs/sai2-launcher-icons.md)
- [Android workflow](.github/workflows/android.yml)
- [Four-language local recompile manuals](docs/local-recompile-manual.en.md)

For actionable bugs, include device model, Android version, GPU/pen, the exact SAI2 Alpha build/profile fingerprint, whether LPK/icon were supplied, and the relevant `SAI2 Profile:`/crash log lines. Never attach proprietary SAI files or certificates to a public issue.
