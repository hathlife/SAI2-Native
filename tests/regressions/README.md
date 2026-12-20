# Single-Instruction Regression Fixtures

JSON fixtures exported automatically by `tools/diff_compare.py --export-regression` whenever
the ARM64 recompiled execution trace diverges from the Unicorn x86_64 golden oracle.

Each fixture records the failing instruction address (`rip`), flags mask, and pre/post state hash
so the bug can be replayed deterministically before merging a lifter fix.
