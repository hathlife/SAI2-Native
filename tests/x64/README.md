# x64 Base Tests & Golden Baselines (P0+)

This directory holds host/device golden baseline outputs for the `feature/x64-base` worktree.
Canonical test sources live one level up under `tests/`:

- `../tier1_semantics.c`: Bits 0..7 x86_64 integer/flag/SIMD semantics suite.
- `../bench_sai2_blend.c`: Zero-CRT x64 16-bit Q15 Alpha blend micro-benchmark (Appendix H.2).
- `../eh_tests.cpp`: Win64 SEH/EH ABI layout assertions and 100k host-stack zero-leak stress test.
- `../regressions/`: JSON single-instruction regression fixtures exported by `tools/diff_compare.py`.
- `baselines/windows-native/` *(generated during WP0.4)*: Native Windows x64 golden hashes, exit codes, and environment metadata (`host=windows-native`).
- `baselines/android-arm64/` *(generated on device)*: Android ARM64 device measurements kept strictly separate from Windows reference results.

## Entrypoint

```powershell
powershell -File scripts/p0-workflow.ps1 -Action verify-simd
```
