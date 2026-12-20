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
| Kotlin Android shell check | `powershell -File scripts/p0-workflow.ps1 -Action android-kotlin -Offline` | Compiles `:app:compileClassicDebugKotlin` & `:app:compileSteamDebugKotlin` and verifies `MainActivity` JNI signatures via `javap` |
| WP0.2 constraints probe build | `powershell -File scripts/p0-workflow.ps1 -Action p0-probe-build` | Cross-compiles `runtime/src/p0_constraints_probe.cpp` with NDK ARM64 Clang for device verification of low-39-bit `mmap`, host page size, and 4 MiB host thread stack (WP0.2) |
| Native x64 SIMD benchmark | `powershell -File scripts/p0-workflow.ps1 -Action verify-simd` | Compiles and runs `tests/x64/bench_sai2_blend.c` with LLVM-MinGW, then runs `tools/lifter_x64.py --inspect-only` (WP0.4 / Appendix H.3) |
| ARM64 hotspot disasm audit | `powershell -File scripts/p0-workflow.ps1 -Action disasm-hotspot -Binary <elf> -Symbol <fn>` | Runs NDK `llvm-objdump.exe` and counts `x0` memory ops / `[sp]` vector spills (Appendix H.3.1) |
| Crash symbolization | `powershell -File scripts/p0-workflow.ps1 -Action symbolize -LogFile <log> -SymDir <dir> -PeDir <dir>` | Wraps `tools/symbolize_crash.py` with NDK `llvm-symbolizer.exe` (WP4.5) |

## 3. Repository Skeleton Added for P0

- `android/app/src/main/kotlin/org/ra3native/`: All 4 legacy `.java` files (`MainActivity`, `MainActivity113`, `LauncherActivity`, `GamepadEditor`) converted to Kotlin (`AGP 8.11.1`, `Kotlin 2.1.20`, `compileSdk 36`, `minSdk 29`, JVM 17), preserving exact JNI `@JvmStatic external` and instance method signatures.
- `scripts/toolchain.ps1`, `scripts/p0-workflow.ps1`, `scripts/toolchain.local.psd1.example`: Native Windows PowerShell workflow and toolchain discovery.
- `runtime/include/sai2_base_abi.hpp` & `runtime/src/p0_constraints_probe.cpp`: Low-39-bit no-TBI pointer invariants, Win32 4KB/64KB constants, `CPUContext` / `RecompModuleDesc` skeleton, and ARM64 WP0.2 probe binary.
- `cmake/RecompModule.cmake`: Multi-module incremental CMake macro with `link_pool`, PCH, unstripped symbol archiving, and optional `--metadata` support for controlled-LLVM Wine pure-PE DLLs.
- `tools/lifter_x64.py` & `tools/symbolize_crash.py`: P0 PE32+ inspector / lifter CLI skeleton and ARM64-to-x64/Wine-source crash symbolizer.
- `tests/x64/bench_sai2_blend.c` & `tests/x64/README.md`: Standalone zero-CRT x64 reference benchmark and baseline layout.

## 4. P0 Entry Checklist (Next Steps)

1. **WP0.1 / WP0.4 Tooling Gaps**: Run `-Action doctor` and install/pin any `MISSING` P0 prerequisites (in particular `LLVM_MINGW_ROOT` for `x86_64-w64-mingw32-clang.exe`, `pip install pefile`, `ninja.exe`, and optional `unicorn` / `ccache.exe`).
2. **WP0.2 On-Device Probe**: Build `build/p0/p0_constraints_probe_arm64` via `-Action p0-probe-build`, push to `/data/local/tmp/` with `adb`, and record `host_page`, `low39_ok`, and `stack_ok`.
3. **WP0.3 Decisions & Compliance**: Record ADR decisions `D-01` (shell Route A vs Route B), `D-02` (`minSdk 29`), `D-03` (pinned Wine commit + controlled LLVM pure-PE pipeline), and `D-07` (LLVM-MinGW UCRT baseline).
4. **WP0.4 Reference Re-baselining**: Run `-Action verify-simd` and archive `windows-native` hashes and environment metadata under `tests/x64/baselines/windows-native/`.
