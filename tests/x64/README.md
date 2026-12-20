# x64 Base Tests & Golden Baselines (P0+)

This directory holds native Windows x64 reference tests and benchmarks for the `feature/x64-base` worktree.

## Layout

- `bench_sai2_blend.c`: Zero-CRT x64 16-bit Q15 Alpha blend micro-benchmark (Appendix H.2).
- `baselines/windows-native/` *(generated during WP0.4)*: Native Windows x64 golden hashes, exit codes, and environment metadata (`host=windows-native`).
- `baselines/android-arm64/` *(generated on device)*: Android ARM64 device measurements kept strictly separate from Windows reference results.

## Entrypoint

```powershell
pwsh -File scripts/p0-workflow.ps1 -Action verify-simd
```

Windows PowerShell 5.1 is also supported via `powershell -File scripts/p0-workflow.ps1 ...`.
