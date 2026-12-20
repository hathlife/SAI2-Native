#!/usr/bin/env python3
"""Unicorn Engine x86_64 golden execution trace collector (P0/P1 differential oracle).

Emits binary TraceRecord entries matching runtime/include/recomp_trace.hpp:
  struct TraceRecord { uint64_t rip; uint32_t kind; uint32_t flags_low; uint64_t state_hash; };
"""

import argparse
import os
import struct
import sys

TRACE_MAGIC = b"RCTRACE1"
TRACE_RECORD_FMT = "<QIIQ"
TRACE_KIND_BB = 1
TRACE_KIND_INSN = 2

FNV1A_OFFSET = 0xCBF29CE484222325
FNV1A_PRIME = 0x00000100000001B3


def fnv1a_u64_words(words) -> int:
    h = FNV1A_OFFSET
    for w in words:
        h ^= (int(w) & 0xFFFFFFFFFFFFFFFF)
        h = (h * FNV1A_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def write_trace_file(out_path: str, records) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as fp:
        fp.write(TRACE_MAGIC)
        for rip, kind, flags_low, state_hash in records:
            fp.write(struct.pack(TRACE_RECORD_FMT, rip, kind, flags_low, state_hash))


def run_unicorn_oracle(code_bytes: bytes, base_addr: int, mode: str, max_steps: int):
    try:
        from unicorn import UC_ARCH_X86, UC_HOOK_BLOCK, UC_HOOK_CODE, UC_MODE_64, Uc
        from unicorn.x86_const import (
            UC_X86_REG_EFLAGS,
            UC_X86_REG_R8,
            UC_X86_REG_R9,
            UC_X86_REG_R10,
            UC_X86_REG_R11,
            UC_X86_REG_R12,
            UC_X86_REG_R13,
            UC_X86_REG_R14,
            UC_X86_REG_R15,
            UC_X86_REG_RAX,
            UC_X86_REG_RBP,
            UC_X86_REG_RBX,
            UC_X86_REG_RCX,
            UC_X86_REG_RDI,
            UC_X86_REG_RDX,
            UC_X86_REG_RSI,
            UC_X86_REG_RSP,
        )
    except ImportError as exc:
        raise RuntimeError(
            "Unicorn Engine is not installed. Run `pip install unicorn` to enable x86_64 oracle collection."
        ) from exc

    gpr_regs = [
        UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
        UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
        UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
        UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15,
    ]

    mu = Uc(UC_ARCH_X86, UC_MODE_64)
    code_size = ((len(code_bytes) + 0xFFFF) // 0x10000) * 0x10000
    stack_base = 0x0000000010000000
    stack_size = 0x00100000
    mu.mem_map(base_addr, max(0x10000, code_size))
    mu.mem_write(base_addr, code_bytes)
    mu.mem_map(stack_base, stack_size)
    mu.reg_write(UC_X86_REG_RSP, stack_base + stack_size - 0x100)

    records = []
    kind_val = TRACE_KIND_INSN if mode == "insn" else TRACE_KIND_BB

    def on_step(uc, address, _size, _user_data):
        gprs = [uc.reg_read(r) for r in gpr_regs]
        rflags = uc.reg_read(UC_X86_REG_EFLAGS)
        h = fnv1a_u64_words(gprs + [rflags & 0x8D5])
        records.append((address, kind_val, rflags & 0xFFFFFFFF, h))
        if len(records) >= max_steps:
            uc.emu_stop()

    hook_type = UC_HOOK_CODE if mode == "insn" else UC_HOOK_BLOCK
    mu.hook_add(hook_type, on_step)
    mu.emu_start(base_addr, base_addr + len(code_bytes), count=max_steps)
    return records


def main() -> int:
    ap = argparse.ArgumentParser(description="Unicorn x86_64 golden trace collector")
    ap.add_argument("--bin", required=True, help="Flat x86_64 machine-code snippet (or PE in P1)")
    ap.add_argument("--base", default="0x140001000", help="Guest virtual base address")
    ap.add_argument("--mode", choices=["bb", "insn"], default="bb")
    ap.add_argument("--max-steps", type=int, default=100000)
    ap.add_argument("--out", required=True, help="Output binary trace path (.rctrace)")
    args = ap.parse_args()

    with open(args.bin, "rb") as fp:
        code = fp.read()
    try:
        records = run_unicorn_oracle(code, int(args.base, 0), args.mode, args.max_steps)
    except RuntimeError as exc:
        sys.stderr.write(f"[diff_oracle] {exc}\n")
        return 2

    write_trace_file(args.out, records)
    print(f"[diff_oracle] Wrote {len(records)} {args.mode} trace records to {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
