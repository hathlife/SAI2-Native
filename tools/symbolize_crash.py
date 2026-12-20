#!/usr/bin/env python3
"""Symbolize Android Tombstone / runtime crash logs from ARM64 PC to x64 RVA or Wine C source."""

import argparse
import os
import re
import subprocess
import sys

try:
    import pefile
except ImportError:
    pefile = None

try:
    from capstone import CS_ARCH_X86, CS_MODE_64, Cs
except ImportError:
    Cs = None

# Matches Android Tombstone or runtime crash log frames:
# #00 pc 000000000048a12c .../librecomp_sai2.so
FRAME_RE = re.compile(r"pc\s+([0-9a-fA-F]+)\s+\S*/(librecomp_([a-zA-Z0-9_]+)\.so)")


def query_dwarf_location(symbolizer_bin: str, unstripped_so: str, arm64_off_hex: str):
    """Query DWARF #line metadata for (fn_name, x64_mod, x64_rva, source_loc)."""
    cmd = [symbolizer_bin, "--output-style=GNU", "-e", unstripped_so, f"0x{arm64_off_hex}"]
    out = subprocess.check_output(cmd, text=True, encoding="utf-8", errors="replace", stderr=subprocess.DEVNULL)
    lines = out.strip().splitlines()
    fn_name = lines[0] if len(lines) >= 1 else "??"
    loc = lines[1] if len(lines) >= 2 else "??:0"
    if ".x64:" in loc:
        mod_file, line_str = loc.rsplit(":", 1)
        if line_str.isdigit():
            return fn_name, mod_file[:-4], int(line_str), None
    return fn_name, None, None, loc


def disasm_x64_rva(pe, md, rva: int) -> str:
    if pe is None or md is None:
        return "<install pefile+capstone for disasm>"
    try:
        off = pe.get_offset_from_rva(rva)
        raw = pe.__data__[off:off + 15]
        insns = list(md.disasm(raw, pe.OPTIONAL_HEADER.ImageBase + rva, count=1))
        if insns:
            return f"{insns[0].mnemonic} {insns[0].op_str}".strip()
    except Exception:
        pass
    return "<disasm unavailable>"


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")

    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True, help="Android Tombstone or crash log text file")
    ap.add_argument("--sym-dir", required=True, help="Directory holding unstripped librecomp_*.so archives")
    ap.add_argument("--pe-dir", required=True, help="Directory holding original x64 PE (.exe/.dll) binaries")
    ap.add_argument("--llvm-symbolizer", default="llvm-symbolizer")
    args = ap.parse_args()

    md = Cs(CS_ARCH_X86, CS_MODE_64) if Cs is not None else None
    pe_cache = {}
    with open(args.log, "r", encoding="utf-8", errors="ignore") as fp:
        for line in fp:
            m = FRAME_RE.search(line)
            if not m:
                continue
            arm64_off, so_name = m.group(1), m.group(2)
            so_path = os.path.join(args.sym_dir, so_name)
            if not os.path.exists(so_path):
                print(f"[MISS] {so_name}+0x{arm64_off} (unstripped .so not found)")
                continue
            fn_name, x64_mod, x64_rva, src_loc = query_dwarf_location(args.llvm_symbolizer, so_path, arm64_off)
            if x64_rva is None:
                loc_tag = f" @ {src_loc}" if src_loc and src_loc != "??:0" else ""
                print(f"[SRC ] {so_name}+0x{arm64_off} -> {fn_name}{loc_tag}")
                continue
            asm = "<pe not found>"
            pe_path = os.path.join(args.pe_dir, x64_mod)
            if os.path.exists(pe_path):
                if pefile is None:
                    asm = "<install pefile>"
                else:
                    if pe_path not in pe_cache:
                        pe_cache[pe_path] = pefile.PE(pe_path, fast_load=True)
                    asm = disasm_x64_rva(pe_cache[pe_path], md, x64_rva)
            print(f"[X64 ] {x64_mod}!0x{x64_rva:08x} ({asm:<32}) <- {so_name}+0x{arm64_off} ({fn_name})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
