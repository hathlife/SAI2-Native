#!/usr/bin/env python3
"""SAI2-Native x64 PE32+ offline lifter CLI skeleton (P0 baseline).

Supports --inspect-only in P0 using a built-in PE32+ reader (with optional capstone/pefile
integration when installed) so local Windows workflows and CMake wiring can be verified before
P1/P2 codegen passes land.
"""

import argparse
import json
import os
import struct
import sys
from typing import Dict, List, Optional

from pe_version import extract_pe_version_info


def _read_cstr(buf: bytes, off: int) -> str:
    if off < 0 or off >= len(buf):
        return ""
    end = buf.find(b"\x00", off)
    if end == -1:
        end = len(buf)
    return buf[off:end].decode("ascii", errors="replace")


def _rva_to_off(sections: List[Dict], rva: int) -> Optional[int]:
    for s in sections:
        vaddr = s["vaddr"]
        span = max(s["vsize"], s["raw_size"])
        if vaddr <= rva < vaddr + span:
            off = s["raw_ptr"] + (rva - vaddr)
            return off
    return None


def inspect_pe32plus(path: str) -> Dict:
    with open(path, "rb") as fp:
        data = fp.read()

    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ValueError(f"Not a valid MZ/PE file: {path}")

    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 > len(data) or data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise ValueError(f"Missing PE signature in: {path}")

    machine, num_sections, _ts, _sym_ptr, _sym_cnt, opt_size, chars = struct.unpack_from(
        "<HHIIIHH", data, pe_off + 4
    )
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    is_pe32plus = (magic == 0x20B)
    if not is_pe32plus:
        raise ValueError(f"Expected PE32+ (x64, magic=0x20B), got 0x{magic:x} in {path}")

    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    image_base = struct.unpack_from("<Q", data, opt_off + 24)[0]
    size_of_image = struct.unpack_from("<I", data, opt_off + 56)[0]
    num_rva_and_sizes = struct.unpack_from("<I", data, opt_off + 108)[0]

    data_dirs = []
    dd_off = opt_off + 112
    for idx in range(min(num_rva_and_sizes, 16)):
        rva, size = struct.unpack_from("<II", data, dd_off + idx * 8)
        data_dirs.append({"rva": rva, "size": size})

    sec_off = opt_off + opt_size
    sections = []
    for idx in range(num_sections):
        off = sec_off + idx * 40
        raw_name = data[off:off + 8].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        vsize, vaddr, raw_size, raw_ptr, _rp, _lp, _nr, _nl, schars = struct.unpack_from(
            "<IIIIIIHHI", data, off + 8
        )
        sections.append({
            "name": raw_name,
            "vaddr": vaddr,
            "vsize": vsize,
            "raw_ptr": raw_ptr,
            "raw_size": raw_size,
            "characteristics": f"0x{schars:08x}",
        })

    # Exception directory (index 3): 12-byte RUNTIME_FUNCTION entries
    pdata_entries = 0
    if len(data_dirs) > 3 and data_dirs[3]["size"] > 0:
        pdata_entries = data_dirs[3]["size"] // 12

    # Import directory (index 1): list imported DLL names
    imports = []
    if len(data_dirs) > 1 and data_dirs[1]["rva"] != 0:
        imp_off = _rva_to_off(sections, data_dirs[1]["rva"])
        if imp_off is not None:
            cur = imp_off
            while cur + 20 <= len(data):
                ilt, _ts2, _fwd, name_rva, iat = struct.unpack_from("<IIIII", data, cur)
                if ilt == 0 and name_rva == 0 and iat == 0:
                    break
                name_off = _rva_to_off(sections, name_rva)
                if name_off is not None:
                    imports.append(_read_cstr(data, name_off))
                cur += 20

    relocs_stripped = bool(chars & 0x0001)
    low39_image_base = ((image_base + size_of_image) >> 39) == 0

    version_info = extract_pe_version_info(path)

    return {
        "input": os.path.basename(path),
        "file_size": len(data),
        "machine": f"0x{machine:04x}",
        "is_amd64": machine == 0x8664,
        "image_base": f"0x{image_base:016x}",
        "size_of_image": size_of_image,
        "entry_rva": f"0x{entry_rva:08x}",
        "relocs_stripped": relocs_stripped,
        "low39_image_base_ok": low39_image_base,
        "pdata_runtime_functions": pdata_entries,
        "imported_dll_count": len(imports),
        "imported_dlls": imports,
        "version_info": {
            "has_rt_version": version_info["has_rt_version"],
            "product_name": version_info["product_name"],
            "product_version": version_info["product_version"],
            "file_version": version_info["file_version"],
            "fixed_product_version": version_info["fixed_product_version"],
            "file_description": version_info["file_description"],
        },
        "sections": sections,
    }


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")

    ap = argparse.ArgumentParser(description="SAI2-Native x64 PE32+ offline lifter (P0 skeleton)")
    ap.add_argument("--input", required=True, help="Input x64 PE32+ (.exe or .dll)")
    ap.add_argument("--out-dir", default="", help="Output directory for generated C++ chunks")
    ap.add_argument("--emit-trace-hooks", choices=["off", "bb", "insn"], default="off")
    ap.add_argument("--opt-promote", choices=["off", "on"], default="on")
    ap.add_argument("--emit-line-directives", action="store_true")
    ap.add_argument("--emit-cmake-manifest", default="")
    ap.add_argument("--metadata", default="", help="Optional companion JSON metadata from controlled LLVM Wine build")
    ap.add_argument("--inspect-only", action="store_true", help="Inspect PE32+ headers/imports/.pdata and exit")
    args = ap.parse_args()

    info = inspect_pe32plus(args.input)
    if args.metadata:
        info["companion_metadata_exists"] = os.path.exists(args.metadata)

    if args.inspect_only:
        print(json.dumps(info, indent=2, ensure_ascii=False))
        return 0

    sys.stderr.write(
        "[lifter_x64] P0 skeleton inspected PE32+ successfully "
        f"(entry={info['entry_rva']}, pdata={info['pdata_runtime_functions']}, "
        f"imports={info['imported_dll_count']}); C++ codegen is scheduled for P1.\n"
    )
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
