# Native Windows x64 Toolchain & P0 Workflow Baseline

Branch: `feature/x64-base` (worktree `SAI2-Native/`, forked from `RA3-Native` `main` HEAD).

This document is the P0 operational baseline aligned with the native Windows x64 engineering plan (§2.5, WP0.1–WP0.4, Appendix H.3).

## 1. Host vs. Target Separation

- **Development & Reference Host**: Native Windows x64 (`AMD64`), PowerShell 7 (`pwsh`, with Windows PowerShell 5.1 fallback). x64 test binaries run natively as `.exe` golden references (no `wine64` gate).
- **Product Runtime Target**: Android ARM64 (`arm64-v8a`, `minSdk 29`). All product gates require Android ARM64 device execution and separate baseline metadata (`android-arm64` vs `windows-native`).

## 2. Local Workflow Entrypoint

All P0 local checks go through `scripts/p0-workflow.ps1` (backed by `scripts/toolchain.ps1`). To pin machine-local tool locations without touching tracked files, copy `scripts/toolchain.local.psd1.example` to `scripts/toolchain.local.psd1` (gitignored).

| Action | Command | Purpose (WBS) |
| :--- | :--- | :--- |
| Toolchain preflight | `powershell -File scripts/p0-workflow.ps1 -Action doctor` | Inspects local tools, writes `build/p0/env-report.json` (WP0.1 / WP0.4) |
| App manifest & PE version | `powershell -File scripts/p0-workflow.ps1 -Action resolve-app-meta -TargetApp sai2 -PeFile <sai2.exe>` | Resolves `applicationId` (`jp.systemax.painttool.sai2`) and dynamically extracts `versionName`/`versionCode` from PE `ProductVersion` |
| Kotlin Android shell check | `powershell -File scripts/p0-workflow.ps1 -Action android-kotlin -TargetApp sai2 -PeFile <sai2.exe> -Offline` | Compiles Kotlin shell (legacy flavors when `-TargetApp` omitted, or declarative app mode with dynamic PE `versionName`) and verifies `MainActivity` JNI signatures |
| WP0.2 constraints probe build | `powershell -File scripts/p0-workflow.ps1 -Action p0-probe-build` | Cross-compiles `runtime/src/p0_constraints_probe.cpp` with NDK ARM64 Clang for device verification of low-39-bit `mmap`, host page size, and 4 MiB host thread stack (WP0.2) |
| Native x64 SIMD benchmark | `powershell -File scripts/p0-workflow.ps1 -Action verify-simd` | Compiles and runs `tests/bench_sai2_blend.c` with LLVM-MinGW, then runs `tools/lifter_x64.py --inspect-only` (WP0.4 / Appendix H.3) |
| ARM64 hotspot disasm audit | `powershell -File scripts/p0-workflow.ps1 -Action disasm-hotspot -Binary <elf> -Symbol <fn>` | Runs NDK `llvm-objdump.exe` and counts `x0` memory ops / `[sp]` vector spills (Appendix H.3.1) |
| Crash symbolization | `powershell -File scripts/p0-workflow.ps1 -Action symbolize -LogFile <log> -SymDir <dir> -PeDir <dir>` | Wraps `tools/symbolize_crash.py` with NDK `llvm-symbolizer.exe` (WP4.5) |

## 3. Repository Skeleton Added for P0

- `CMakeLists.txt`, `CMakePresets.json`, `cmake/RecompModule.cmake`, `cmake/AndroidStripArchive.cmake`: Dual-mode CLI + Android APK CMake entry, Windows/Linux ARM64 NDK presets, multi-module PCH/link-pool macro, and unstripped `.so` symbol archiving.
- `apps/{sai2,sqlite3_cli,7za_cli}/manifest.json` & `apps/sai2/overrides.cpp`: Declarative per-app manifests decoupling APK `applicationId` (`jp.systemax.painttool.sai2`) and dynamic PE `ProductVersion` resolution from the generic x64 runtime core.
- `android/app/src/main/kotlin/org/ra3native/` & `com/recomp/host/`: Converted legacy Kotlin activities plus P0 Route-B shell skeletons (`RecompGameActivity.kt`, `Win32InputConnection.kt`, `SafDialogBridge.kt`) and `-PtargetApp` / `-PpeFile` Gradle wiring.
- `scripts/toolchain.ps1`, `scripts/p0-workflow.ps1`, `scripts/toolchain.local.psd1.example`: Native Windows PowerShell workflow and toolchain discovery.
- `runtime/include/` & `runtime/src/{core,mem,os,gui,input,dialog,gfx}/`: Core P0 C++20 headers (`recomp_trace`, `recomp_helpers`, `recomp_neon_fixed`, `guest_vma`, `guest_heap`, `guest_path`, `guest_io`, `guest_sync`, `guest_fls`, `guest_unwind`, `module_manager`, `user32_queue`, `wintab_hle`, `sai2_base_abi`), modular runtime skeletons, and WP0.2 constraints probe.
- `tools/`: `pe_version.py`, `lifter_x64.py`, `reg_promote_pass.py`, `diff_oracle.py`, `diff_compare.py`, `symbolize_crash.py`.
- `tests/`: `tier1_semantics.c`, `bench_sai2_blend.c`, `eh_tests.cpp`, `regressions/`, and `x64/README.md`.
- `third_party/{freetype,harfbuzz}/`: Shallow Git submodules pinned to FreeType `VER-2-15-0` / HarfBuzz `15.2.0`; static, feature-pruned WP2.3 text-shaping dependencies.
- `third_party/{mimalloc,skia,gfx}/`: Integration guides and conditional CMake hooks.

## 4. P0 Entry Checklist (Next Steps)

1. **WP0.1 / WP0.4 Tooling Gaps**: Run `-Action doctor` and install/pin any `MISSING` P0 prerequisites (in particular `LLVM_MINGW_ROOT` for `x86_64-w64-mingw32-clang.exe`, `pip install pefile`, `ninja.exe`, and optional `unicorn` / `ccache.exe`).
2. **WP0.2 On-Device Probe**: Build `build/p0/p0_constraints_probe_arm64` via `-Action p0-probe-build`, push to `/data/local/tmp/` with `adb`, and record `host_page`, `low39_ok`, and `stack_ok`.
3. **WP0.3 Decisions & Compliance**: Record ADR decisions `D-01` (shell Route A vs Route B), `D-02` (`minSdk 29`), `D-03` (pinned Wine commit + controlled LLVM pure-PE pipeline), and `D-07` (LLVM-MinGW UCRT baseline).
4. **WP0.4 Reference Re-baselining**: Run `-Action verify-simd` and archive `windows-native` hashes and environment metadata under `tests/x64/baselines/windows-native/`.
