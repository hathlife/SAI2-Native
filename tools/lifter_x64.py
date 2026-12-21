#!/usr/bin/env python3
"""SAI2-Native x64 PE32+ offline lifter (P1 EH anchors + P2B real ARM64/NEON codegen).

Key invariants enforced:
  1. Parses PE32+ .pdata (RUNTIME_FUNCTION, including indirect UnwindData & 1) and
     .xdata (UNWIND_INFO, UNW_FLAG_CHAININFO, UNW_FLAG_EHANDLER/UHANDLER, SCOPE_TABLE),
     plus discovers leaf functions without .pdata via entry_rva & recursive direct call targets.
  2. Emits double-stack GuestUnwindTransfer try/catch anchors + switch(resume_rva)
     landing-pad routers ONLY for functions with UNW_FLAG_EHANDLER (ordinary functions
     carry zero try/catch overhead).
  3. Integrates RegPromoteAnalysis (--opt-promote=off/on): promotes intra-function
     GPR/XMM/RFLAGS to unaddressed locals with exact MayDirty flush & LiveOut reload,
     plus backward RFLAGS liveness DCE.
  4. Implements all 4 Appendix G.3 ARM64 NEON peepholes:
     - CFG-wide known_zero_xmm -> punpcklbw_zero / punpckhbw_zero (UXTL/UXTL2)
     - .rdata 16B pshufb mask inspection -> pshufb_clean_mask (TBL) or pshufb_rev32 (VREV32)
       (STRICTLY NEVER folds scalar .rdata [rip+disp] loads!)
     - Immediate SIMD shifts -> psrlw_imm<Imm> / psraw_imm<Imm> / psllw_imm<Imm>
     - pmulhrsw exact by default, single SQRDMULH when compiled with -DRECOMP_FAST_PMULHRSW.
  5. Emits RVA-bucketed C++ chunks with Write-If-Changed (Ninja mtime safe), optional
     #line <rva> DWARF directives, recomp_decls.hpp, dispatch_table.cpp,
     chunk_manifest.cmake, and eh_anchors_report.json.
"""

import argparse
import bisect
from collections import OrderedDict
import json
import os
import re
import struct
import sys
from typing import Any, Dict, List, Optional, Set, Tuple

from pe_version import extract_pe_version_info
from reg_promote_pass import (
    GPR_BIT,
    RSP_BIT,
    XMM_BIT,
    RegPromoteAnalysis,
    emit_flush_mask,
    emit_prologue_loads,
    emit_reload_mask,
)

UNW_FLAG_EHANDLER = 0x01
UNW_FLAG_UHANDLER = 0x02
UNW_FLAG_CHAININFO = 0x04

# RFLAGS bitmasks matching runtime/include/recomp_helpers.hpp
K_CF = 1 << 0
K_PF = 1 << 2
K_AF = 1 << 4
K_ZF = 1 << 6
K_SF = 1 << 7
K_DF = 1 << 10
K_OF = 1 << 11
K_ALL_ARITH = K_CF | K_PF | K_AF | K_ZF | K_SF | K_OF

# Complete x86_64 GPR register name -> (CPUContext::gpr index, width_kind)
REG_MAP: Dict[str, Tuple[int, str]] = {
    "rax": (0, "64"), "eax": (0, "32"), "ax": (0, "16"), "al": (0, "8l"), "ah": (0, "8h"),
    "rcx": (1, "64"), "ecx": (1, "32"), "cx": (1, "16"), "cl": (1, "8l"), "ch": (1, "8h"),
    "rdx": (2, "64"), "edx": (2, "32"), "dx": (2, "16"), "dl": (2, "8l"), "dh": (2, "8h"),
    "rbx": (3, "64"), "ebx": (3, "32"), "bx": (3, "16"), "bl": (3, "8l"), "bh": (3, "8h"),
    "rsp": (4, "64"), "esp": (4, "32"), "sp": (4, "16"), "spl": (4, "8l"),
    "rbp": (5, "64"), "ebp": (5, "32"), "bp": (5, "16"), "bpl": (5, "8l"),
    "rsi": (6, "64"), "esi": (6, "32"), "si": (6, "16"), "sil": (6, "8l"),
    "rdi": (7, "64"), "edi": (7, "32"), "di": (7, "16"), "dil": (7, "8l"),
    "r8": (8, "64"), "r8d": (8, "32"), "r8w": (8, "16"), "r8b": (8, "8l"),
    "r9": (9, "64"), "r9d": (9, "32"), "r9w": (9, "16"), "r9b": (9, "8l"),
    "r10": (10, "64"), "r10d": (10, "32"), "r10w": (10, "16"), "r10b": (10, "8l"),
    "r11": (11, "64"), "r11d": (11, "32"), "r11w": (11, "16"), "r11b": (11, "8l"),
    "r12": (12, "64"), "r12d": (12, "32"), "r12w": (12, "16"), "r12b": (12, "8l"),
    "r13": (13, "64"), "r13d": (13, "32"), "r13w": (13, "16"), "r13b": (13, "8l"),
    "r14": (14, "64"), "r14d": (14, "32"), "r14w": (14, "16"), "r14b": (14, "8l"),
    "r15": (15, "64"), "r15d": (15, "32"), "r15w": (15, "16"), "r15b": (15, "8l"),
}

# Condition suffix -> (C++ predicate name, RFLAGS bits read)
CC_MAP: Dict[str, Tuple[str, int]] = {
    "e": ("cc_e", K_ZF),
    "z": ("cc_e", K_ZF),
    "ne": ("cc_ne", K_ZF),
    "nz": ("cc_ne", K_ZF),
    "b": ("cc_b", K_CF),
    "c": ("cc_b", K_CF),
    "nae": ("cc_b", K_CF),
    "ae": ("cc_ae", K_CF),
    "nb": ("cc_ae", K_CF),
    "nc": ("cc_ae", K_CF),
    "be": ("cc_be", K_CF | K_ZF),
    "na": ("cc_be", K_CF | K_ZF),
    "a": ("cc_a", K_CF | K_ZF),
    "nbe": ("cc_a", K_CF | K_ZF),
    "s": ("cc_s", K_SF),
    "ns": ("cc_ns", K_SF),
    "o": ("cc_o", K_OF),
    "no": ("cc_no", K_OF),
    "p": ("cc_p", K_PF),
    "pe": ("cc_p", K_PF),
    "np": ("cc_np", K_PF),
    "po": ("cc_np", K_PF),
    "l": ("cc_l", K_SF | K_OF),
    "nge": ("cc_l", K_SF | K_OF),
    "ge": ("cc_ge", K_SF | K_OF),
    "nl": ("cc_ge", K_SF | K_OF),
    "le": ("cc_le", K_ZF | K_SF | K_OF),
    "ng": ("cc_le", K_ZF | K_SF | K_OF),
    "g": ("cc_g", K_ZF | K_SF | K_OF),
    "nle": ("cc_g", K_ZF | K_SF | K_OF),
}

_REV32_MASK = bytes([3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12])


def _read_cstr(buf: bytes, off: int) -> str:
    if off < 0 or off >= len(buf):
        return ""
    end = buf.find(b"\x00", off)
    if end == -1:
        end = len(buf)
    return buf[off:end].decode("ascii", errors="replace")


def _rva_to_off(sections: List[Dict[str, Any]], rva: int) -> Optional[int]:
    for s in sections:
        vaddr = s["vaddr"]
        span = max(s["vsize"], s["raw_size"])
        if vaddr <= rva < vaddr + span:
            off = s["raw_ptr"] + (rva - vaddr)
            if off >= 0:
                return off
    return None


def _read_rdata_16b(data: bytes, sections: List[Dict[str, Any]], rva: int) -> Optional[bytes]:
    """Read 16 bytes ONLY if rva..rva+16 lies entirely inside a non-writable PE section (.rdata)."""
    for s in sections:
        chars = int(s["characteristics"], 16)
        is_writable = bool(chars & 0x80000000)
        if is_writable:
            continue
        vaddr = s["vaddr"]
        if vaddr <= rva and rva + 16 <= vaddr + s["raw_size"]:
            off = s["raw_ptr"] + (rva - vaddr)
            if 0 <= off and off + 16 <= len(data):
                return data[off:off + 16]
    return None


def _write_if_changed(path: str, content: str) -> bool:
    """Write UTF-8 text only when content changed, preserving Ninja incremental mtime."""
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    raw = content.encode("utf-8")
    if os.path.isfile(path):
        with open(path, "rb") as fp:
            if fp.read() == raw:
                return False
    with open(path, "wb") as fp:
        fp.write(raw)
    return True


def _parse_pdata_and_xdata(data: bytes, sections: List[Dict[str, Any]], data_dirs: List[Dict[str, int]]) -> List[Dict[str, Any]]:
    """Parse all PE32+ .pdata RUNTIME_FUNCTION entries and linked .xdata UNWIND_INFO/SCOPE_TABLE."""
    if len(data_dirs) <= 3 or data_dirs[3]["rva"] == 0 or data_dirs[3]["size"] < 12:
        return []

    pdata_off = _rva_to_off(sections, data_dirs[3]["rva"])
    if pdata_off is None:
        return []

    count = data_dirs[3]["size"] // 12
    funcs: List[Dict[str, Any]] = []

    for idx in range(count):
        ent_off = pdata_off + idx * 12
        if ent_off + 12 > len(data):
            break
        begin_rva, end_rva, unwind_rva = struct.unpack_from("<III", data, ent_off)
        if begin_rva == 0 and end_rva == 0:
            continue

        is_indirect = bool(unwind_rva & 1)
        cur_begin, cur_end, cur_unwind = begin_rva, end_rva, unwind_rva
        hops = 0
        while (cur_unwind & 1) and hops < 16:
            target_off = _rva_to_off(sections, cur_unwind & ~1)
            if target_off is None or target_off + 12 > len(data):
                break
            cur_begin, cur_end, cur_unwind = struct.unpack_from("<III", data, target_off)
            hops += 1

        flags = 0
        prolog_size = 0
        code_count = 0
        frame_reg = 0
        frame_off = 0
        is_chained = False
        chain_root_begin = begin_rva
        handler_rva = 0
        scope_hdata_off: Optional[int] = None

        walk_unwind = cur_unwind
        chain_hops = 0
        while walk_unwind != 0 and chain_hops < 16:
            u_off = _rva_to_off(sections, walk_unwind)
            if u_off is None or u_off + 4 > len(data):
                break
            ver_flags, p_sz, c_cnt, fr_byte = struct.unpack_from("<BBBB", data, u_off)
            u_flags = ver_flags >> 3
            if chain_hops == 0:
                prolog_size = p_sz
                code_count = c_cnt
                frame_reg = fr_byte & 0x0F
                frame_off = fr_byte >> 4
            trail_off = u_off + 4 + (((c_cnt + 1) & ~1) * 2)
            if u_flags & UNW_FLAG_CHAININFO:
                is_chained = True
                if trail_off + 12 > len(data):
                    break
                parent_begin, _parent_end, next_unwind = struct.unpack_from("<III", data, trail_off)
                chain_root_begin = parent_begin
                walk_unwind = next_unwind
                chain_hops += 1
                continue

            flags = u_flags
            if (u_flags & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)) and trail_off + 4 <= len(data):
                handler_rva = struct.unpack_from("<I", data, trail_off)[0]
                scope_hdata_off = trail_off + 4
            break

        funcs.append({
            "begin_rva": begin_rva,
            "end_rva": end_rva,
            "unwind_rva": unwind_rva,
            "is_indirect": is_indirect,
            "is_chained": is_chained,
            "chain_root_begin": chain_root_begin,
            "flags": flags,
            "has_ehandler": bool(flags & UNW_FLAG_EHANDLER),
            "has_uhandler": bool(flags & UNW_FLAG_UHANDLER),
            "prolog_size": prolog_size,
            "code_count": code_count,
            "frame_reg": frame_reg,
            "frame_off": frame_off,
            "handler_rva": handler_rva,
            "_scope_hdata_off": scope_hdata_off,
            "scope_records": [],
            "try_ranges": [],
            "landing_pads": [],
            "from_pdata": True,
        })

    # Merge contiguous UNW_FLAG_CHAININFO shrink-wrapped chunks into their root function.
    by_begin_raw = {f["begin_rva"]: f for f in funcs}
    grouped: Dict[int, List[Dict[str, Any]]] = {}
    for f in funcs:
        root_b = f["chain_root_begin"] if (f["is_chained"] and f["chain_root_begin"] in by_begin_raw) else f["begin_rva"]
        grouped.setdefault(root_b, []).append(f)

    merged_funcs: List[Dict[str, Any]] = []
    for root_b in sorted(grouped.keys()):
        chunk_list = sorted(grouped[root_b], key=lambda x: x["begin_rva"])
        root = by_begin_raw[root_b]
        cur_end = root["end_rva"]
        merged_children = 0
        detached: List[Dict[str, Any]] = []
        for ch in chunk_list:
            if ch is root:
                continue
            if ch["begin_rva"] == cur_end:
                cur_end = max(cur_end, ch["end_rva"])
                merged_children += 1
            else:
                detached.append(ch)
        root["end_rva"] = cur_end
        root["merged_chained_count"] = merged_children
        merged_funcs.append(root)
        for ch in detached:
            ch["merged_chained_count"] = 0
            merged_funcs.append(ch)

    # Validate C_specific_handler SCOPE_TABLE records against the full merged [begin_rva, end_rva] span.
    for f in merged_funcs:
        hdata_off = f.pop("_scope_hdata_off", None)
        if hdata_off is None or hdata_off + 4 > len(data):
            continue
        b_rva, e_rva = f["begin_rva"], f["end_rva"]
        sc_count = struct.unpack_from("<I", data, hdata_off)[0]
        if 0 < sc_count <= 256 and hdata_off + 4 + sc_count * 16 <= len(data):
            parsed_scopes: List[Dict[str, int]] = []
            valid_scope_tbl = True
            for s_idx in range(sc_count):
                s_beg, s_end, s_hdl, s_jmp = struct.unpack_from(
                    "<IIII", data, hdata_off + 4 + s_idx * 16
                )
                if not (b_rva <= s_beg < s_end <= e_rva):
                    valid_scope_tbl = False
                    break
                if s_jmp != 0 and not (b_rva <= s_jmp < e_rva):
                    valid_scope_tbl = False
                    break
                parsed_scopes.append({
                    "begin_rva": s_beg,
                    "end_rva": s_end,
                    "handler_rva": s_hdl,
                    "jump_target": s_jmp,
                })
            if valid_scope_tbl:
                f["scope_records"] = parsed_scopes
                f["try_ranges"] = [(rec["begin_rva"], rec["end_rva"]) for rec in parsed_scopes]
                f["landing_pads"] = sorted({rec["jump_target"] for rec in parsed_scopes if rec["jump_target"] != 0})

    merged_funcs.sort(key=lambda x: x["begin_rva"])
    return merged_funcs


def inspect_pe32plus(path: str) -> Dict[str, Any]:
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
    if magic != 0x20B:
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

    pdata_funcs = _parse_pdata_and_xdata(data, sections, data_dirs)
    ehandler_funcs = [f for f in pdata_funcs if f["has_ehandler"]]
    uhandler_funcs = [f for f in pdata_funcs if f["has_uhandler"]]
    chained_count = sum(f.get("merged_chained_count", 0) + (1 if f["is_chained"] else 0) for f in pdata_funcs)
    total_scope_records = sum(len(f["scope_records"]) for f in pdata_funcs)
    total_landing_pads = sum(len(f["landing_pads"]) for f in pdata_funcs)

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
        "image_base_int": image_base,
        "size_of_image": size_of_image,
        "entry_rva": f"0x{entry_rva:08x}",
        "entry_rva_int": entry_rva,
        "relocs_stripped": relocs_stripped,
        "low39_image_base_ok": low39_image_base,
        "pdata_runtime_functions": len(pdata_funcs),
        "eh_summary": {
            "total_functions": len(pdata_funcs),
            "ehandler_functions": len(ehandler_funcs),
            "uhandler_functions": len(uhandler_funcs),
            "chained_functions": chained_count,
            "scope_table_records": total_scope_records,
            "scope_landing_pads": total_landing_pads,
            "ehandler_ratio_pct": round((100.0 * len(ehandler_funcs) / len(pdata_funcs)), 2) if pdata_funcs else 0.0,
            "sample_ehandler_rvas": [f"0x{f['begin_rva']:08x}" for f in ehandler_funcs[:8]],
        },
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
        "_data": data,
        "_data_dirs": data_dirs,
        "_pdata_funcs": pdata_funcs,
    }


def _in_ranges(rva: int, ranges: List[Tuple[int, int]]) -> bool:
    return any(lo <= rva < hi for lo, hi in ranges)


def _exec_section_for_rva(sections: List[Dict[str, Any]], rva: int) -> Optional[Dict[str, Any]]:
    for s in sections:
        chars = int(s["characteristics"], 16)
        if not (chars & 0x20000000):  # IMAGE_SCN_MEM_EXECUTE
            continue
        end = s["vaddr"] + min(s["vsize"] if s["vsize"] > 0 else s["raw_size"], s["raw_size"])
        if s["vaddr"] <= rva < end:
            return s
    return None


def _discover_all_functions(
    data: bytes,
    sections: List[Dict[str, Any]],
    image_base: int,
    entry_rva: int,
    pdata_funcs: List[Dict[str, Any]],
    md: Any,
    companion_meta: Optional[Dict[str, Any]] = None,
    data_dirs: Optional[List[Dict[str, int]]] = None,
) -> List[Dict[str, Any]]:
    """Combine .pdata, PE Export Directory code RVAs, companion metadata, entry_rva & direct call targets."""
    by_begin: Dict[int, Dict[str, Any]] = {}
    for f in pdata_funcs:
        by_begin.setdefault(f["begin_rva"], f)

    def make_leaf(rva: int, end_rva: int = 0) -> Dict[str, Any]:
        return {
            "begin_rva": rva,
            "end_rva": end_rva,
            "unwind_rva": 0,
            "is_indirect": False,
            "is_chained": False,
            "flags": 0,
            "has_ehandler": False,
            "has_uhandler": False,
            "prolog_size": 0,
            "code_count": 0,
            "frame_reg": 0,
            "frame_off": 0,
            "handler_rva": 0,
            "scope_records": [],
            "try_ranges": [],
            "landing_pads": [],
            "from_pdata": False,
            "meta_name": "",
            "meta_source_file": "",
            "meta_source_line": 0,
            "meta_line_map": {},
        }

    # Merge deterministic function bounds & DWARF line maps from companion metadata (Appendix I.1.4 #4)
    if companion_meta:
        for mf in companion_meta.get("functions", []):
            brva = int(mf["begin_rva"])
            erva = int(mf.get("end_rva", 0))
            if not _exec_section_for_rva(sections, brva):
                continue
            if brva not in by_begin:
                by_begin[brva] = make_leaf(brva, erva)
            fn = by_begin[brva]
            fn["meta_name"] = mf.get("name", "")
            fn["meta_source_file"] = mf.get("source_file", "")
            fn["meta_source_line"] = int(mf.get("source_line", 0))
            fn["meta_line_map"] = {int(k, 0): v for k, v in mf.get("line_map", {}).items()}
            if erva > brva and fn["end_rva"] <= brva:
                fn["end_rva"] = erva

    if entry_rva != 0 and entry_rva not in by_begin and _exec_section_for_rva(sections, entry_rva):
        by_begin[entry_rva] = make_leaf(entry_rva)

    # Seed exported leaf code functions from PE Export Directory (Data Directory #0),
    # skipping Export Forwarder strings and data exports (non-executable sections)!
    if data_dirs and len(data_dirs) > 0 and data_dirs[0]["rva"] != 0 and data_dirs[0]["size"] >= 40:
        exp_rva = data_dirs[0]["rva"]
        exp_sz = data_dirs[0]["size"]
        exp_off = _rva_to_off(sections, exp_rva)
        if exp_off is not None and exp_off + 40 <= len(data):
            num_funcs = struct.unpack_from("<I", data, exp_off + 20)[0]
            addr_tbl_rva = struct.unpack_from("<I", data, exp_off + 28)[0]
            addr_tbl_off = _rva_to_off(sections, addr_tbl_rva)
            if addr_tbl_off is not None:
                for i in range(min(num_funcs, 65536)):
                    if addr_tbl_off + (i + 1) * 4 > len(data):
                        break
                    frva = struct.unpack_from("<I", data, addr_tbl_off + i * 4)[0]
                    if frva == 0 or (exp_rva <= frva < exp_rva + exp_sz):
                        continue  # Skip empty slot or Export Forwarder string
                    if frva not in by_begin and _exec_section_for_rva(sections, frva):
                        by_begin[frva] = make_leaf(frva)

    if md is None:
        return [by_begin[k] for k in sorted(by_begin.keys())]

    from capstone.x86_const import X86_OP_IMM, X86_OP_MEM

    # Build sorted .pdata interior spans so pointer/LEA discovery never splits a .pdata function.
    pdata_spans = sorted((f["begin_rva"], f["end_rva"]) for f in pdata_funcs if f["end_rva"] > f["begin_rva"])
    pdata_begins = [s[0] for s in pdata_spans]

    def in_pdata_interior(rva: int) -> bool:
        idx = bisect.bisect_right(pdata_begins, rva) - 1
        return idx >= 0 and pdata_spans[idx][0] < rva < pdata_spans[idx][1]

    def enclosing_pdata_end(rva: int, fallback_end: int) -> int:
        idx = bisect.bisect_right(pdata_begins, rva) - 1
        if idx >= 0 and pdata_spans[idx][0] < rva < pdata_spans[idx][1]:
            return min(fallback_end, pdata_spans[idx][1])
        return fallback_end

    def next_pdata_begin(rva: int, fallback_end: int) -> int:
        idx = bisect.bisect_right(pdata_begins, rva)
        return min(fallback_end, pdata_begins[idx]) if idx < len(pdata_begins) else fallback_end

    # Seed 8-byte-aligned code pointers from non-executable data sections (.rdata/.data:
    # catches MSVC .CRT$XCA static constructors, vtable leaf thunks, and callback tables).
    exec_ranges = []
    for s in sections:
        if int(s["characteristics"], 16) & 0x20000000:
            s_end = s["vaddr"] + min(s["vsize"] if s["vsize"] > 0 else s["raw_size"], s["raw_size"])
            exec_ranges.append((image_base + s["vaddr"], image_base + s_end))
    if exec_ranges:
        for s in sections:
            if int(s["characteristics"], 16) & 0x20000000:
                continue
            off0, rsz = s["raw_ptr"], min(s["raw_size"], max(0, len(data) - s["raw_ptr"]))
            for p in range(0, rsz - 7, 8):
                val = struct.unpack_from("<Q", data, off0 + p)[0]
                for elo, ehi in exec_ranges:
                    if elo <= val < ehi:
                        cand = val - image_base
                        if cand not in by_begin and not in_pdata_interior(cand):
                            by_begin[cand] = make_leaf(cand)
                        break

    # Recursively scan code for direct call targets, tail-jmp thunks, and RIP-relative LEA callbacks.
    scanned: Set[int] = set()
    queue: List[int] = sorted(by_begin.keys())
    while queue:
        fn_rva = queue.pop(0)
        if fn_rva in scanned:
            continue
        scanned.add(fn_rva)
        fn = by_begin[fn_rva]
        sec = _exec_section_for_rva(sections, fn_rva)
        if sec is None:
            continue
        sec_end = sec["vaddr"] + min(sec["vsize"] if sec["vsize"] > 0 else sec["raw_size"], sec["raw_size"])
        limit_rva = fn["end_rva"] if fn["end_rva"] > fn_rva else next_pdata_begin(fn_rva, sec_end)
        off = _rva_to_off(sections, fn_rva)
        if off is None:
            continue
        code_slice = data[off:min(len(data), off + (limit_rva - fn_rva))]
        max_branch_tgt = fn_rva
        for insn in md.disasm(code_slice, image_base + fn_rva):
            rva = insn.address - image_base
            nxt = rva + insn.size
            mnem = "ret" if insn.mnemonic == "repz ret" else insn.mnemonic
            if mnem == "call" and insn.operands and insn.operands[0].type == X86_OP_IMM:
                tgt = insn.operands[0].imm - image_base
                # Allow direct call targets even inside .pdata spans (hand-written MASM internal
                # helper subroutines like SAI 2's affine/MMX brush kernels at 0x224a28..0x233e39).
                if tgt not in by_begin and _exec_section_for_rva(sections, tgt):
                    by_begin[tgt] = make_leaf(tgt)
                    queue.append(tgt)
            elif mnem == "jmp" and insn.operands and insn.operands[0].type == X86_OP_IMM:
                tgt = insn.operands[0].imm - image_base
                if fn_rva <= tgt < limit_rva:
                    if tgt > max_branch_tgt:
                        max_branch_tgt = tgt
                elif tgt not in by_begin and _exec_section_for_rva(sections, tgt) and not in_pdata_interior(tgt):
                    by_begin[tgt] = make_leaf(tgt)
                    queue.append(tgt)
                if not fn["from_pdata"] and nxt > max_branch_tgt:
                    break
            elif mnem.startswith("j") and insn.operands and insn.operands[0].type == X86_OP_IMM:
                tgt = insn.operands[0].imm - image_base
                if fn_rva <= tgt < limit_rva and tgt > max_branch_tgt:
                    max_branch_tgt = tgt
            elif mnem == "lea" and len(insn.operands) == 2 and insn.operands[1].type == X86_OP_MEM:
                mem = insn.operands[1].mem
                if mem.base and insn.reg_name(mem.base) == "rip" and not mem.index:
                    cand = (nxt + mem.disp) & 0xFFFFFFFFFFFFFFFF
                    if cand not in by_begin and _exec_section_for_rva(sections, cand) and not in_pdata_interior(cand):
                        coff = _rva_to_off(sections, cand)
                        prev_b = data[coff - 1] if (coff is not None and coff > 0) else 0xCC
                        if (cand & 0xF) == 0 or prev_b in (0xCC, 0x90, 0xC3):
                            by_begin[cand] = make_leaf(cand)
                            queue.append(cand)
            if not fn["from_pdata"] and mnem in ("ret", "int3", "ud2") and nxt > max_branch_tgt:
                break

    # Assign exact end_rva for every synthetic (non-.pdata) leaf function.
    sorted_rvas = sorted(by_begin.keys())
    for idx, rva in enumerate(sorted_rvas):
        fn = by_begin[rva]
        if fn["end_rva"] > rva:
            continue
        sec = _exec_section_for_rva(sections, rva)
        if sec is None:
            fn["end_rva"] = rva
            continue
        sec_end = sec["vaddr"] + min(sec["vsize"] if sec["vsize"] > 0 else sec["raw_size"], sec["raw_size"])
        next_start = sorted_rvas[idx + 1] if (idx + 1) < len(sorted_rvas) else sec_end
        cap = min(sec_end, next_start, enclosing_pdata_end(rva, sec_end))
        off = _rva_to_off(sections, rva)
        if off is None:
            fn["end_rva"] = cap
            continue
        code_slice = data[off:min(len(data), off + (cap - rva))]
        end_rva = rva
        max_tgt = rva
        for insn in md.disasm(code_slice, image_base + rva):
            irva = insn.address - image_base
            nxt = irva + insn.size
            mnem = "ret" if insn.mnemonic == "repz ret" else insn.mnemonic
            if mnem == "int3" and irva >= max_tgt:
                break
            if mnem.startswith("j") and insn.operands and insn.operands[0].type == X86_OP_IMM:
                tgt = insn.operands[0].imm - image_base
                if rva <= tgt < cap and tgt > max_tgt:
                    max_tgt = tgt
            end_rva = nxt
            if mnem in ("ret", "jmp") and nxt > max_tgt:
                # Trim trailing alignment NOPs / INT3 after final ret or tail jump.
                if mnem == "ret" or (insn.operands and insn.operands[0].type == X86_OP_IMM and not (rva <= (insn.operands[0].imm - image_base) < cap)):
                    break
        fn["end_rva"] = max(rva, end_rva)

    return [by_begin[k] for k in sorted_rvas]


def _insn_flag_rw(insn: Any) -> Tuple[int, int]:
    """Return (read_flags, write_flags) bitmasks for backward RFLAGS liveness analysis."""
    from capstone.x86_const import X86_OP_IMM, X86_OP_MEM

    raw_mnem = insn.mnemonic
    mnem = "ret" if raw_mnem == "repz ret" else (raw_mnem[5:] if raw_mnem.startswith("lock ") else raw_mnem)
    ops = insn.operands
    if mnem in ("nop", "pause", "emms", "wait", "lea", "mov", "movabs", "movnti", "movzx", "movsx", "movsxd",
                "xchg", "bswap", "push", "pop", "leave", "cdq", "cqo", "cdqe", "cwde", "jmp", "jrcxz", "loop",
                "int3", "int1", "ud2", "cpuid", "xlatb", "stmxcsr", "ldmxcsr"):
        return 0, 0
    if mnem in ("call", "ret"):
        return 0, K_ALL_ARITH
    if mnem == "pushfq":
        return K_ALL_ARITH | K_DF, 0
    if mnem == "popfq":
        return 0, K_ALL_ARITH | K_DF
    if mnem == "lahf":
        return K_CF | K_PF | K_AF | K_ZF | K_SF, 0
    if mnem == "sahf":
        return 0, K_CF | K_PF | K_AF | K_ZF | K_SF
    if mnem in ("loope", "loopne"):
        return K_ZF, 0
    if mnem == "stc" or mnem == "clc":
        return 0, K_CF
    if mnem == "cmc":
        return K_CF, K_CF
    if mnem in ("cld", "std"):
        return 0, K_DF
    if mnem in ("ptest", "comisd", "ucomisd", "comiss", "ucomiss"):
        return 0, K_ALL_ARITH
    if mnem in ("bt", "bts", "btr", "btc"):
        return 0, K_CF
    if mnem in ("add", "sub", "cmp", "neg", "xadd"):
        return 0, K_ALL_ARITH
    if mnem in ("adc", "sbb"):
        return K_CF, K_ALL_ARITH
    if mnem in ("inc", "dec"):
        return 0, K_PF | K_AF | K_ZF | K_SF | K_OF
    if mnem in ("and", "or", "xor", "test"):
        return 0, K_ALL_ARITH
    if mnem in ("shl", "sal", "shr", "sar"):
        if len(ops) >= 2 and ops[1].type == X86_OP_IMM:
            cnt = ops[1].imm & (63 if ops[0].size == 8 else 31)
            if cnt == 0:
                return 0, 0
            return 0, K_CF | K_PF | K_ZF | K_SF | (K_OF if cnt == 1 else 0)
        # Variable count (CL) may be 0 at runtime -> preserves incoming flags!
        return K_ALL_ARITH, 0
    if mnem in ("rol", "ror"):
        if len(ops) >= 2 and ops[1].type == X86_OP_IMM:
            cnt = ops[1].imm & (63 if ops[0].size == 8 else 31)
            if cnt == 0:
                return 0, 0
            return 0, K_CF | (K_OF if cnt == 1 else 0)
        return K_CF | K_OF, 0
    if mnem in ("rcl", "rcr"):
        if len(ops) >= 2 and ops[1].type == X86_OP_IMM:
            cnt = ops[1].imm & (63 if ops[0].size == 8 else 31)
            if cnt == 0:
                return 0, 0
            return K_CF, K_CF | (K_OF if cnt == 1 else 0)
        return K_CF | K_OF, 0
    if mnem in ("mul", "imul"):
        return 0, K_CF | K_OF
    if mnem in ("div", "idiv"):
        return 0, K_ALL_ARITH
    if mnem in ("bsf", "bsr"):
        return 0, K_ZF
    # String instructions
    base_str = mnem.split()[-1] if mnem.startswith(("rep ", "repe ", "repne ")) else mnem
    if base_str in ("scasb", "scasw", "scasd", "scasq", "cmpsb", "cmpsw", "cmpsq") or (
        mnem == "cmpsd" and len(ops) == 2 and ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_MEM
    ):
        # rep* may execute 0 times if RCX==0 -> conservatively preserve incoming flags
        if mnem.startswith(("rep ", "repe ", "repne ")):
            return K_DF | K_ALL_ARITH, 0
        return K_DF, K_ALL_ARITH
    if base_str in ("movsb", "movsw", "movsq", "stosb", "stosw", "stosd", "stosq",
                    "lodsb", "lodsw", "lodsd", "lodsq") or (
        mnem == "movsd" and len(ops) == 2 and ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_MEM
    ):
        return K_DF, 0
    if mnem.startswith("cmov"):
        suf = mnem[4:]
        if suf in CC_MAP:
            return CC_MAP[suf][1], 0
    if mnem.startswith("set"):
        suf = mnem[3:]
        if suf in CC_MAP:
            return CC_MAP[suf][1], 0
    if mnem.startswith("j") and mnem != "jmp":
        suf = mnem[1:]
        if suf in CC_MAP:
            return CC_MAP[suf][1], 0
    return 0, 0


class FunctionCFG:
    """Basic-block CFG + backward RFLAGS liveness + forward known-zero XMM analysis."""

    def __init__(
        self,
        func: Dict[str, Any],
        insns: List[Any],
        image_base: int,
        data: Optional[bytes] = None,
        sections: Optional[List[Dict[str, Any]]] = None,
    ):
        self.func = func
        self.image_base = image_base
        self.begin_rva = func["begin_rva"]
        self.end_rva = func["end_rva"]
        self.blocks: "OrderedDict[int, Dict[str, Any]]" = OrderedDict()
        self.branch_targets: Set[int] = set(func["landing_pads"])
        self.switch_targets: Dict[int, List[int]] = {}
        self.insn_live_out: Dict[int, int] = {}
        self.known_zero_in: Dict[int, int] = {}
        self.try_mem_ops = 0
        self._build_blocks(insns, data=data, sections=sections)
        self._solve_flag_liveness()
        self._solve_known_zero_xmm()

    def _build_blocks(
        self,
        insns: List[Any],
        data: Optional[bytes] = None,
        sections: Optional[List[Dict[str, Any]]] = None,
    ) -> None:
        from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_OP_REG

        if not insns:
            return
        valid_rvas = {insn.address - self.image_base for insn in insns}

        # Recover MSVC x64 image-base-relative RVA switch jump tables (jmp reg)
        # and trim trailing inline jump-table data bytes from the instruction stream.
        inline_tbl_rvas: List[int] = []
        if data is not None and sections is not None:
            for i, insn in enumerate(insns):
                if insn.mnemonic == "jmp" and len(insn.operands) == 1 and insn.operands[0].type == X86_OP_REG:
                    jmp_rva = insn.address - self.image_base
                    tbl_rva: Optional[int] = None
                    aux_rvas: List[int] = []
                    for k in range(i - 1, max(-1, i - 10), -1):
                        prev = insns[k]
                        if (
                            prev.mnemonic in ("mov", "movsxd", "add", "movzx")
                            and len(prev.operands) == 2
                            and prev.operands[1].type == X86_OP_MEM
                        ):
                            m = prev.operands[1].mem
                            if tbl_rva is None and m.scale == 4 and m.disp > 0 and _rva_to_off(sections, m.disp) is not None:
                                tbl_rva = m.disp
                            elif m.disp > 0 and self.begin_rva < m.disp < self.end_rva:
                                aux_rvas.append(m.disp)
                    if tbl_rva is not None:
                        off0 = _rva_to_off(sections, tbl_rva)
                        tgts: List[int] = []
                        if off0 is not None:
                            p = off0
                            while p + 4 <= len(data) and len(tgts) < 1024:
                                v = struct.unpack_from("<I", data, p)[0]
                                if self.begin_rva <= v < self.end_rva and v in valid_rvas:
                                    tgts.append(v)
                                    p += 4
                                else:
                                    break
                        if tgts:
                            self.switch_targets[jmp_rva] = sorted(set(tgts))
                            if self.begin_rva < tbl_rva < self.end_rva:
                                inline_tbl_rvas.append(tbl_rva)
                            inline_tbl_rvas.extend(aux_rvas)

        if inline_tbl_rvas:
            # Find highest reachable code RVA referenced by branches, switches, or landing pads.
            max_ref_rva = max(self.switch_targets.keys())
            for tgts in self.switch_targets.values():
                max_ref_rva = max(max_ref_rva, max(tgts))
            for lp in self.func["landing_pads"]:
                if lp in valid_rvas:
                    max_ref_rva = max(max_ref_rva, lp)
            for insn in insns:
                mn = "ret" if insn.mnemonic == "repz ret" else insn.mnemonic
                if mn.startswith("j") and insn.operands and insn.operands[0].type == X86_OP_IMM:
                    tgt = insn.operands[0].imm - self.image_base
                    if tgt in valid_rvas and tgt < min(inline_tbl_rvas):
                        max_ref_rva = max(max_ref_rva, tgt)
            trim_rva = min(inline_tbl_rvas)
            if trim_rva > max_ref_rva:
                insns = [x for x in insns if (x.address - self.image_base) < trim_rva]
                valid_rvas = {x.address - self.image_base for x in insns}
                for jrva in list(self.switch_targets.keys()):
                    self.switch_targets[jrva] = [t for t in self.switch_targets[jrva] if t in valid_rvas]
                    if not self.switch_targets[jrva]:
                        del self.switch_targets[jrva]

        bb_starts: Set[int] = {insns[0].address - self.image_base}
        for lp in self.func["landing_pads"]:
            if lp in valid_rvas:
                bb_starts.add(lp)
        for tgts in self.switch_targets.values():
            for t in tgts:
                if t in valid_rvas:
                    bb_starts.add(t)
                    self.branch_targets.add(t)

        try_ranges = self.func["try_ranges"]
        for insn in insns:
            rva = insn.address - self.image_base
            nxt = rva + insn.size
            mnem = "ret" if insn.mnemonic == "repz ret" else insn.mnemonic
            if try_ranges and _in_ranges(rva, try_ranges):
                if any(op.type == X86_OP_MEM for op in insn.operands):
                    self.try_mem_ops += 1
            if mnem == "call" and self.func["has_ehandler"] and not self.func["scope_records"]:
                if nxt in valid_rvas:
                    bb_starts.add(nxt)
                    self.branch_targets.add(nxt)
            elif mnem.startswith("j") or mnem in ("loop", "loope", "loopne"):
                if insn.operands and insn.operands[0].type == X86_OP_IMM:
                    tgt = insn.operands[0].imm - self.image_base
                    if tgt in valid_rvas:
                        bb_starts.add(tgt)
                        self.branch_targets.add(tgt)
                if nxt in valid_rvas:
                    bb_starts.add(nxt)
            elif mnem in ("ret", "int3", "ud2"):
                if nxt in valid_rvas:
                    bb_starts.add(nxt)

        sorted_starts = sorted(bb_starts)
        rva_to_idx = {insn.address - self.image_base: i for i, insn in enumerate(insns)}

        for b_idx, start_rva in enumerate(sorted_starts):
            i0 = rva_to_idx[start_rva]
            i1 = rva_to_idx[sorted_starts[b_idx + 1]] if (b_idx + 1) < len(sorted_starts) else len(insns)
            bb_insns = insns[i0:i1]
            self.blocks[start_rva] = {"insns": bb_insns, "succs": []}

        for start_rva, bb in self.blocks.items():
            bb_insns = bb["insns"]
            if not bb_insns:
                continue
            last = bb_insns[-1]
            last_rva = last.address - self.image_base
            fall = last_rva + last.size
            mnem = "ret" if last.mnemonic == "repz ret" else last.mnemonic
            succs: List[int] = []
            if mnem in ("ret", "int3", "ud2"):
                pass
            elif mnem == "jmp":
                if last_rva in self.switch_targets:
                    for tgt in self.switch_targets[last_rva]:
                        if tgt in self.blocks and tgt not in succs:
                            succs.append(tgt)
                elif last.operands and last.operands[0].type == X86_OP_IMM:
                    tgt = last.operands[0].imm - self.image_base
                    if tgt in self.blocks:
                        succs.append(tgt)
            elif mnem.startswith("j") or mnem in ("loop", "loope", "loopne"):
                if last.operands and last.operands[0].type == X86_OP_IMM:
                    tgt = last.operands[0].imm - self.image_base
                    if tgt in self.blocks:
                        succs.append(tgt)
                if fall in self.blocks and fall not in succs:
                    succs.append(fall)
            else:
                if fall in self.blocks:
                    succs.append(fall)
            bb["succs"] = succs

    def _solve_flag_liveness(self) -> None:
        live_in: Dict[int, int] = {b: 0 for b in self.blocks}
        changed = True
        while changed:
            changed = False
            for b in reversed(list(self.blocks.keys())):
                live = 0
                for s in self.blocks[b]["succs"]:
                    live |= live_in[s]
                for insn in reversed(self.blocks[b]["insns"]):
                    rva = insn.address - self.image_base
                    self.insn_live_out[rva] = live
                    rf, wf = _insn_flag_rw(insn)
                    live = rf | (live & ~wf)
                if live != live_in[b]:
                    live_in[b] = live
                    changed = True

    def _solve_known_zero_xmm(self) -> None:
        from capstone.x86_const import X86_OP_REG

        if not self.blocks:
            return
        bb_order = list(self.blocks.keys())
        entry_bb = bb_order[0]
        preds: Dict[int, List[int]] = {b: [] for b in bb_order}
        for b, bb in self.blocks.items():
            for s in bb["succs"]:
                preds[s].append(b)

        zero_in: Dict[int, int] = {b: (0 if b == entry_bb else 0xFFFF) for b in bb_order}
        zero_out: Dict[int, int] = {b: 0xFFFF for b in bb_order}

        def step_zero(mask: int, insn: Any) -> int:
            mnem = insn.mnemonic
            ops = insn.operands
            if mnem == "call":
                return 0
            if (
                mnem in ("pxor", "xorps", "xorpd")
                and len(ops) == 2
                and ops[0].type == X86_OP_REG
                and ops[1].type == X86_OP_REG
                and ops[0].reg == ops[1].reg
            ):
                rn = insn.reg_name(ops[0].reg) or ""
                if rn.startswith("xmm"):
                    return mask | (1 << int(rn[3:]))
            if ops and ops[0].type == X86_OP_REG and mnem not in ("ptest", "ucomisd", "ucomiss", "comisd", "comiss"):
                rn = insn.reg_name(ops[0].reg) or ""
                if rn.startswith("xmm"):
                    return mask & ~(1 << int(rn[3:]))
            return mask

        changed = True
        while changed:
            changed = False
            for b in bb_order:
                if b == entry_bb:
                    zin = 0
                elif not preds[b]:
                    zin = 0
                else:
                    zin = 0xFFFF
                    for p in preds[b]:
                        zin &= zero_out[p]
                zero_in[b] = zin
                cur = zin
                for insn in self.blocks[b]["insns"]:
                    cur = step_zero(cur, insn)
                if cur != zero_out[b]:
                    zero_out[b] = cur
                    changed = True

        self.known_zero_in = zero_in


def _c_uint_type(size: int) -> str:
    return {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}[size]


def _c_sint_type(size: int) -> str:
    return {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}[size]


def _fmt_imm(imm: int, size: int) -> str:
    if size == 1:
        return f"uint8_t(0x{imm & 0xFF:02x}u)"
    if size == 2:
        return f"uint16_t(0x{imm & 0xFFFF:04x}u)"
    if size == 4:
        return f"uint32_t(0x{imm & 0xFFFFFFFF:08x}u)"
    return f"0x{imm & 0xFFFFFFFFFFFFFFFF:x}ULL"


class _RegEmitter:
    """Unified register accessor supporting both --opt-promote=on (locals) and --opt-promote=off (ctx->)."""

    def __init__(self, promote: bool, has_local_rf: bool = False):
        self.promote = promote
        self.has_local_rf = promote and has_local_rf

    def gpr_lval(self, idx: int) -> str:
        return f"r{idx}" if self.promote else f"ctx->gpr[{idx}]"

    def rf_lval(self) -> str:
        return "rf" if self.has_local_rf else "ctx->rflags"

    def rd_gpr(self, idx: int, width: str) -> str:
        lv = self.gpr_lval(idx)
        return {
            "64": lv,
            "32": f"recomp::local::rd32({lv})",
            "16": f"recomp::local::rd16({lv})",
            "8l": f"recomp::local::rd8l({lv})",
            "8h": f"recomp::local::rd8h({lv})",
        }[width]

    def wr_gpr(self, idx: int, width: str, val_expr: str) -> str:
        lv = self.gpr_lval(idx)
        return {
            "64": f"recomp::local::wr64({lv}, {val_expr});",
            "32": f"recomp::local::wr32({lv}, {val_expr});",
            "16": f"recomp::local::wr16({lv}, {val_expr});",
            "8l": f"recomp::local::wr8l({lv}, {val_expr});",
            "8h": f"recomp::local::wr8h({lv}, {val_expr});",
        }[width]

    def rd_xmm(self, idx: int) -> str:
        return f"x{idx}" if self.promote else f"recomp::rd_xmm(ctx, {idx})"

    def wr_xmm(self, idx: int, val_expr: str) -> str:
        if self.promote:
            return f"x{idx} = {val_expr};"
        return f"recomp::wr_xmm(ctx, {idx}, {val_expr});"


def _emit_mem_ea(insn: Any, op: Any, rva: int, re: _RegEmitter) -> Tuple[str, Optional[int]]:
    """Return (ea_cpp_expr, rip_relative_rva_or_None)."""
    mem = op.mem
    parts: List[str] = []
    rip_rva: Optional[int] = None

    if mem.segment:
        seg = insn.reg_name(mem.segment)
        if seg == "gs":
            parts.append("gs_base" if re.promote else "ctx->gs_base")

    if mem.base:
        bname = insn.reg_name(mem.base) or ""
        if bname == "rip":
            target_rva = (rva + insn.size + mem.disp) & 0xFFFFFFFFFFFFFFFF
            rip_rva = target_rva
            return f"(g_this_mod_base + 0x{target_rva:x}ULL)", rip_rva
        if bname in REG_MAP:
            bidx, bwidth = REG_MAP[bname]
            if bwidth == "64":
                parts.append(re.gpr_lval(bidx))
            else:
                parts.append(f"uint64_t({re.rd_gpr(bidx, bwidth)})")

    if mem.index:
        iname = insn.reg_name(mem.index) or ""
        if iname in REG_MAP:
            iidx, iwidth = REG_MAP[iname]
            ival = re.gpr_lval(iidx) if iwidth == "64" else f"uint64_t({re.rd_gpr(iidx, iwidth)})"
            if mem.scale == 1:
                parts.append(ival)
            else:
                parts.append(f"({ival} * {mem.scale}ULL)")

    if mem.disp != 0 or not parts:
        if mem.disp >= 0:
            parts.append(f"0x{mem.disp:x}ULL")
        else:
            parts.append(f"0x{mem.disp & 0xFFFFFFFFFFFFFFFF:x}ULL")

    expr = " + ".join(parts)
    return f"({expr})", rip_rva


def _emit_insn_cpp(
    insn: Any,
    rva: int,
    cfg: FunctionCFG,
    ana: Optional[RegPromoteAnalysis],
    re: _RegEmitter,
    known_fn_rvas: Set[int],
    data: bytes,
    sections: List[Dict[str, Any]],
    known_zero_mask: int,
    xmm_rdata_rva: Dict[int, int],
    stats: Dict[str, int],
    indent: str,
) -> Tuple[List[str], int]:
    """Lower one x86_64 instruction into C++20/NEON statements; return (lines, new_known_zero_mask)."""
    from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_OP_REG

    raw_mnem = insn.mnemonic
    is_lock = raw_mnem.startswith("lock ")
    mnem = "ret" if raw_mnem == "repz ret" else (raw_mnem[5:] if is_lock else raw_mnem)
    ops = insn.operands
    nxt_rva = rva + insn.size
    live = cfg.insn_live_out.get(rva, 0)
    rf = re.rf_lval()
    out: List[str] = []

    def op_reg_info(op: Any) -> Tuple[str, int, str]:
        rn = insn.reg_name(op.reg)
        if not rn:
            return "other", -1, ""
        if rn.startswith("xmm"):
            return "xmm", int(rn[3:]), "128"
        if rn.startswith("mm"):
            return "mm", int(rn[2:]), "64"
        if rn in REG_MAP:
            idx, w = REG_MAP[rn]
            return "gpr", idx, w
        return "other", -1, ""

    def is_gpr_op(op: Any) -> bool:
        return op.type == X86_OP_REG and op_reg_info(op)[0] == "gpr"

    def is_mm_op(op: Any) -> bool:
        return op.type == X86_OP_REG and op_reg_info(op)[0] == "mm"

    def is_xmm_op(op: Any) -> bool:
        return op.type == X86_OP_REG and op_reg_info(op)[0] == "xmm"

    def read_int_op(op: Any, width_bytes: int) -> str:
        if op.type == X86_OP_IMM:
            return _fmt_imm(op.imm, width_bytes)
        if op.type == X86_OP_REG:
            kind, idx, w = op_reg_info(op)
            if kind != "gpr":
                raise ValueError(f"Non-GPR reg operand in {mnem}")
            return re.rd_gpr(idx, w)
        if op.type == X86_OP_MEM:
            ea, _ = _emit_mem_ea(insn, op, rva, re)
            return f"recomp::mem_r<{_c_uint_type(width_bytes)}>({ea})"
        raise ValueError(f"Unsupported int operand in {mnem}")

    def read_xmm_op(op: Any) -> Tuple[str, Optional[int]]:
        """Return (xmm_cpp_expr, optional_rdata_rva_if_known)."""
        if op.type == X86_OP_REG:
            _, idx, _ = op_reg_info(op)
            return re.rd_xmm(idx), xmm_rdata_rva.get(idx)
        if op.type == X86_OP_MEM:
            ea, rip_rva = _emit_mem_ea(insn, op, rva, re)
            return f"recomp::mem_r_xmm({ea})", rip_rva
        raise ValueError(f"Unsupported xmm operand in {mnem}")

    def read_scalar_xmm_op(op: Any, mem_bytes: int) -> str:
        """Read XMM reg or exact-width (4B or 8B) memory scalar into lane 0 without 16B over-read."""
        if op.type == X86_OP_REG:
            _, idx, _ = op_reg_info(op)
            return re.rd_xmm(idx)
        if op.type == X86_OP_MEM:
            ea, _ = _emit_mem_ea(insn, op, rva, re)
            if mem_bytes == 8:
                return f"recomp::simd::movq_from_u64(recomp::mem_r<uint64_t>({ea}))"
            return f"recomp::simd::movd_from_u32(recomp::mem_r<uint32_t>({ea}))"
        raise ValueError(f"Unsupported scalar xmm operand in {mnem}")

    def read_mm_op(op: Any) -> str:
        if op.type == X86_OP_REG:
            _, idx, _ = op_reg_info(op)
            return f"ctx->mm[{idx}]"
        if op.type == X86_OP_MEM:
            ea, _ = _emit_mem_ea(insn, op, rva, re)
            return f"recomp::mem_r<uint64_t>({ea})"
        raise ValueError(f"Unsupported mm operand in {mnem}")

    def write_gpr_op(op: Any, val_expr: str) -> str:
        _, idx, w = op_reg_info(op)
        return re.wr_gpr(idx, w, val_expr)

    def emit_cond_branch(cond_cpp: str, tgt_rva: int) -> None:
        if tgt_rva in cfg.blocks:
            out.append(f"{indent}if ({cond_cpp}) goto L_{tgt_rva:08x};")
        else:
            out.append(f"{indent}if ({cond_cpp}) {{")
            if ana is not None:
                fmask = ana.sync_flush_map.get(rva, ana.touched_mask)
                out.extend(emit_flush_mask(fmask, ana.touches_flags, indent=indent + "    "))
            if tgt_rva in known_fn_rvas:
                out.append(f"{indent}    ctx->rip = g_this_mod_base + 0x{tgt_rva:08x}ULL;")
                out.append(f"{indent}    f_{tgt_rva:08x}(ctx); return;")
            else:
                out.append(f"{indent}    recomp::dispatch_indirect(ctx, g_this_mod_base + 0x{tgt_rva & 0xFFFFFFFFFFFFFFFF:08x}ULL); return;")
            out.append(f"{indent}}}")

    # Track known-zero and .rdata provenance updates for XMM destinations
    def update_xmm_meta_write(dst_idx: int, is_zero: bool = False, rdata_src_rva: Optional[int] = None) -> int:
        if rdata_src_rva is not None:
            xmm_rdata_rva[dst_idx] = rdata_src_rva
        else:
            xmm_rdata_rva.pop(dst_idx, None)
        if is_zero:
            return known_zero_mask | (1 << dst_idx)
        return known_zero_mask & ~(1 << dst_idx)

    # ---- NOP / Hints / Trap ----
    if mnem in ("nop", "pause", "emms", "wait",
                "prefetchnta", "prefetcht0", "prefetcht1", "prefetcht2", "prefetchw"):
        return out, known_zero_mask
    if mnem in ("int3", "int1", "ud2", "int"):
        out.append(f"{indent}std::abort();")
        return out, known_zero_mask

    # ---- Flag toggles & MXCSR / CPUID / XLATB ----
    if mnem == "stc":
        out.append(f"{indent}{rf} |= recomp::kCF;")
        return out, known_zero_mask
    if mnem == "clc":
        out.append(f"{indent}{rf} &= ~recomp::kCF;")
        return out, known_zero_mask
    if mnem == "cmc":
        out.append(f"{indent}{rf} ^= recomp::kCF;")
        return out, known_zero_mask
    if mnem == "cld":
        out.append(f"{indent}{rf} &= ~recomp::kDF;")
        return out, known_zero_mask
    if mnem == "std":
        out.append(f"{indent}{rf} |= recomp::kDF;")
        return out, known_zero_mask
    if mnem == "lahf":
        rax = re.gpr_lval(0)
        out.append(f"{indent}recomp::local::wr8h({rax}, static_cast<uint8_t>(({rf} & 0xD5ULL) | 0x02ULL));")
        return out, known_zero_mask
    if mnem == "sahf":
        rax = re.gpr_lval(0)
        out.append(f"{indent}{rf} = ({rf} & ~0xD5ULL) | (static_cast<uint64_t>(recomp::local::rd8h({rax})) & 0xD5ULL) | 0x02ULL;")
        return out, known_zero_mask
    if mnem == "cpuid":
        out.append(f"{indent}recomp::local::eval_cpuid({re.gpr_lval(0)}, {re.gpr_lval(3)}, {re.gpr_lval(1)}, {re.gpr_lval(2)});")
        return out, known_zero_mask
    if mnem == "xlatb":
        rax, rbx = re.gpr_lval(0), re.gpr_lval(3)
        out.append(f"{indent}recomp::local::wr8l({rax}, recomp::mem_r<uint8_t>({rbx} + static_cast<uint64_t>(recomp::local::rd8l({rax}))));")
        return out, known_zero_mask
    if mnem == "stmxcsr":
        ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
        out.append(f"{indent}recomp::mem_w<uint32_t>({ea}, ctx->mxcsr);")
        return out, known_zero_mask
    if mnem == "ldmxcsr":
        ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
        out.append(f"{indent}ctx->mxcsr = recomp::mem_r<uint32_t>({ea});")
        return out, known_zero_mask

    # ---- String operations (rep/repe/repne + single movs/stos/scas/cmps/lods) ----
    _STR_WIDTH = {"b": "uint8_t", "w": "uint16_t", "d": "uint32_t", "q": "uint64_t"}
    is_str_movsd = (mnem == "movsd" and len(ops) == 2 and ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_MEM)
    is_str_cmpsd = (mnem == "cmpsd" and len(ops) == 2 and ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_MEM)
    if mnem.startswith(("rep ", "repe ", "repne ")) or is_str_movsd or is_str_cmpsd or mnem in (
        "movsb", "movsw", "movsq", "stosb", "stosw", "stosd", "stosq",
        "scasb", "scasw", "scasd", "scasq", "cmpsb", "cmpsw", "cmpsq",
        "lodsb", "lodsw", "lodsd", "lodsq",
    ):
        parts = mnem.split()
        prefix = parts[0] if len(parts) == 2 else ""
        base = parts[-1]
        ut = _STR_WIDTH[base[-1]]
        rax, rcx, rsi, rdi = re.gpr_lval(0), re.gpr_lval(1), re.gpr_lval(6), re.gpr_lval(7)
        if base.startswith("movs"):
            if prefix:
                out.append(f"{indent}recomp::local::eval_rep_movs<{ut}>({rf}, {rcx}, {rsi}, {rdi});")
            else:
                out.append(f"{indent}recomp::local::eval_single_movs<{ut}>({rf}, {rsi}, {rdi});")
        elif base.startswith("stos"):
            if prefix:
                out.append(f"{indent}recomp::local::eval_rep_stos<{ut}>({rf}, {rcx}, {rax}, {rdi});")
            else:
                out.append(f"{indent}recomp::local::eval_single_stos<{ut}>({rf}, {rax}, {rdi});")
        elif base.startswith("scas"):
            if prefix:
                rep_eq = "true" if prefix in ("rep", "repe") else "false"
                out.append(f"{indent}recomp::local::eval_rep_scas<{ut}>({rf}, {rcx}, {rax}, {rdi}, {rep_eq});")
            else:
                out.append(f"{indent}recomp::local::eval_single_scas<{ut}>({rf}, {rax}, {rdi});")
        elif base.startswith("cmps"):
            if prefix:
                rep_eq = "true" if prefix in ("rep", "repe") else "false"
                out.append(f"{indent}recomp::local::eval_rep_cmps<{ut}>({rf}, {rcx}, {rsi}, {rdi}, {rep_eq});")
            else:
                out.append(f"{indent}recomp::local::eval_single_cmps<{ut}>({rf}, {rsi}, {rdi});")
        elif base.startswith("lods"):
            if prefix:
                out.append(f"{indent}recomp::local::eval_rep_lods<{ut}>({rf}, {rcx}, {rax}, {rsi});")
            else:
                out.append(f"{indent}recomp::local::eval_single_lods<{ut}>({rf}, {rax}, {rsi});")
        return out, known_zero_mask

    # ---- Stack ops ----
    if mnem == "push":
        if ops[0].type == X86_OP_REG and not is_gpr_op(ops[0]):
            out.append(f"{indent}std::abort();")
            return out, known_zero_mask
        rsp = re.gpr_lval(4)
        src = read_int_op(ops[0], 8)
        out.append(f"{indent}{{ const uint64_t _pv = {src}; {rsp} -= 8ULL; recomp::mem_w<uint64_t>({rsp}, _pv); }}")
        return out, known_zero_mask
    if mnem == "pop":
        if ops[0].type == X86_OP_REG and not is_gpr_op(ops[0]):
            out.append(f"{indent}std::abort();")
            return out, known_zero_mask
        rsp = re.gpr_lval(4)
        if ops[0].type == X86_OP_REG:
            out.append(f"{indent}{{ const uint64_t _pv = recomp::mem_r<uint64_t>({rsp}); {rsp} += 8ULL; {write_gpr_op(ops[0], '_pv')} }}")
        else:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}{{ const uint64_t _pv = recomp::mem_r<uint64_t>({rsp}); {rsp} += 8ULL; recomp::mem_w<uint64_t>({ea}, _pv); }}")
        return out, known_zero_mask
    if mnem == "leave":
        rsp, rbp = re.gpr_lval(4), re.gpr_lval(5)
        out.append(f"{indent}{rsp} = {rbp}; {rbp} = recomp::mem_r<uint64_t>({rsp}); {rsp} += 8ULL;")
        return out, known_zero_mask
    if mnem == "pushfq":
        rsp = re.gpr_lval(4)
        out.append(f"{indent}{rsp} -= 8ULL; recomp::mem_w<uint64_t>({rsp}, {rf} | 0x202ULL);")
        return out, known_zero_mask
    if mnem == "popfq":
        rsp = re.gpr_lval(4)
        out.append(f"{indent}{rf} = (recomp::mem_r<uint64_t>({rsp}) & 0x0000000000244FD5ULL) | 0x202ULL; {rsp} += 8ULL;")
        return out, known_zero_mask

    # ---- CALL / RET ----
    if mnem == "call":
        rsp = re.gpr_lval(4)
        direct_target_rva: Optional[int] = None
        if ops[0].type == X86_OP_IMM:
            tgt_rva = ops[0].imm - cfg.image_base
            if tgt_rva in known_fn_rvas:
                direct_target_rva = tgt_rva
        if direct_target_rva is None:
            tgt_expr = read_int_op(ops[0], 8)
            out.append(f"{indent}{{ const uint64_t _tgt = {tgt_expr};")
            inner = indent + "    "
        else:
            inner = indent
        out.append(f"{inner}{rsp} -= 8ULL;")
        out.append(f"{inner}recomp::mem_w<uint64_t>({rsp}, g_this_mod_base + 0x{nxt_rva:08x}ULL);")
        if ana is not None:
            fmask = ana.sync_flush_map.get(rva, ana.touched_mask)
            out.extend(emit_flush_mask(fmask, ana.touches_flags, indent=inner))
        if direct_target_rva is not None:
            out.append(f"{inner}ctx->rip = g_this_mod_base + 0x{direct_target_rva:08x}ULL;")
            out.append(f"{inner}f_{direct_target_rva:08x}(ctx);")
        else:
            out.append(f"{inner}recomp::dispatch_indirect(ctx, _tgt);")
        if ana is not None:
            rmask = ana.call_reload_map.get(rva, 0)
            out.extend(emit_reload_mask(rmask, ana.touches_flags, indent=inner))
        if direct_target_rva is None:
            out.append(f"{indent}}}")
        xmm_rdata_rva.clear()
        return out, 0

    if mnem == "ret":
        rsp = re.gpr_lval(4)
        out.append(f"{indent}ctx->rip = recomp::mem_r<uint64_t>({rsp});")
        pop_bytes = 8 + (ops[0].imm if ops and ops[0].type == X86_OP_IMM else 0)
        out.append(f"{indent}{rsp} += {pop_bytes}ULL;")
        if ana is not None:
            fmask = ana.sync_flush_map.get(rva, ana.touched_mask)
            out.extend(emit_flush_mask(fmask, ana.touches_flags, indent=indent))
        out.append(f"{indent}return;")
        return out, known_zero_mask

    # ---- Jumps & Loops ----
    if mnem == "jmp":
        if ops[0].type == X86_OP_IMM:
            tgt_rva = ops[0].imm - cfg.image_base
            if tgt_rva in cfg.blocks:
                out.append(f"{indent}goto L_{tgt_rva:08x};")
                return out, known_zero_mask
            # Tail jump to another lifted function or external address
            if ana is not None:
                fmask = ana.sync_flush_map.get(rva, ana.touched_mask)
                out.extend(emit_flush_mask(fmask, ana.touches_flags, indent=indent))
            if tgt_rva in known_fn_rvas:
                out.append(f"{indent}ctx->rip = g_this_mod_base + 0x{tgt_rva:08x}ULL;")
                out.append(f"{indent}f_{tgt_rva:08x}(ctx); return;")
            else:
                out.append(f"{indent}recomp::dispatch_indirect(ctx, g_this_mod_base + 0x{tgt_rva & 0xFFFFFFFFFFFFFFFF:08x}ULL); return;")
            return out, known_zero_mask
        # Indirect jump: intra-function MSVC switch jump table OR external indirect tail jump
        tgt_expr = read_int_op(ops[0], 8)
        sw_targets = cfg.switch_targets.get(rva)
        if sw_targets:
            out.append(f"{indent}{{ const uint64_t _tgt = {tgt_expr};")
            out.append(f"{indent}    switch (_tgt - g_this_mod_base) {{")
            for st in sw_targets:
                if st in cfg.blocks:
                    out.append(f"{indent}    case 0x{st:08x}ULL: goto L_{st:08x};")
            out.append(f"{indent}    default:")
            if ana is not None:
                fmask = ana.sync_flush_map.get(rva, ana.touched_mask)
                out.extend(emit_flush_mask(fmask, ana.touches_flags, indent=indent + "        "))
            out.append(f"{indent}        recomp::dispatch_indirect(ctx, _tgt); return;")
            out.append(f"{indent}    }}")
            out.append(f"{indent}}}")
            return out, known_zero_mask
        out.append(f"{indent}{{ const uint64_t _tgt = {tgt_expr};")
        if ana is not None:
            fmask = ana.sync_flush_map.get(rva, ana.touched_mask)
            out.extend(emit_flush_mask(fmask, ana.touches_flags, indent=indent + "    "))
        out.append(f"{indent}    recomp::dispatch_indirect(ctx, _tgt); return; }}")
        return out, known_zero_mask

    if mnem == "jrcxz":
        tgt_rva = ops[0].imm - cfg.image_base
        emit_cond_branch(f"{re.gpr_lval(1)} == 0ULL", tgt_rva)
        return out, known_zero_mask

    if mnem in ("loop", "loope", "loopne"):
        rcx = re.gpr_lval(1)
        tgt_rva = ops[0].imm - cfg.image_base
        out.append(f"{indent}--{rcx};")
        if mnem == "loop":
            cond = f"{rcx} != 0ULL"
        elif mnem == "loope":
            cond = f"{rcx} != 0ULL && recomp::local::cc_e({rf})"
        else:
            cond = f"{rcx} != 0ULL && recomp::local::cc_ne({rf})"
        emit_cond_branch(cond, tgt_rva)
        return out, known_zero_mask

    if mnem.startswith("j") and mnem[1:] in CC_MAP:
        cc_fn, _ = CC_MAP[mnem[1:]]
        tgt_rva = ops[0].imm - cfg.image_base
        emit_cond_branch(f"recomp::local::{cc_fn}({rf})", tgt_rva)
        return out, known_zero_mask

    # ---- Data movement ----
    if mnem in ("mov", "movabs", "movnti"):
        if (ops[0].type == X86_OP_REG and not is_gpr_op(ops[0])) or (ops[1].type == X86_OP_REG and not is_gpr_op(ops[1])):
            out.append(f"{indent}std::abort();")
            return out, known_zero_mask
        w = ops[0].size
        src = read_int_op(ops[1], w)
        if ops[0].type == X86_OP_REG:
            out.append(f"{indent}{write_gpr_op(ops[0], src)}")
        else:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::mem_w<{_c_uint_type(w)}>({ea}, {src});")
        return out, known_zero_mask

    if mnem == "xchg":
        w = ops[0].size
        ut = _c_uint_type(w)
        if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG:
            _, i0, w0 = op_reg_info(ops[0])
            _, i1, w1 = op_reg_info(ops[1])
            out.append(
                f"{indent}{{ const {ut} _xa = {re.rd_gpr(i0, w0)}; const {ut} _xb = {re.rd_gpr(i1, w1)}; "
                f"{re.wr_gpr(i0, w0, '_xb')} {re.wr_gpr(i1, w1, '_xa')} }}"
            )
        elif ops[0].type == X86_OP_MEM:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            _, i1, w1 = op_reg_info(ops[1])
            out.append(
                f"{indent}{{ const {ut} _old = recomp::local::eval_xchg_mem<{ut}>({ea}, {re.rd_gpr(i1, w1)}); "
                f"{re.wr_gpr(i1, w1, '_old')} }}"
            )
        else:
            ea, _ = _emit_mem_ea(insn, ops[1], rva, re)
            _, i0, w0 = op_reg_info(ops[0])
            out.append(
                f"{indent}{{ const {ut} _old = recomp::local::eval_xchg_mem<{ut}>({ea}, {re.rd_gpr(i0, w0)}); "
                f"{re.wr_gpr(i0, w0, '_old')} }}"
            )
        return out, known_zero_mask

    if mnem == "xadd":
        w = ops[0].size
        ut = _c_uint_type(w)
        _, i1, w1 = op_reg_info(ops[1])
        if ops[0].type == X86_OP_MEM:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            if is_lock:
                out.append(
                    f"{indent}{{ const {ut} _old = recomp::local::eval_lock_xadd_mem_rf<{ut}>({rf}, {ea}, {re.rd_gpr(i1, w1)}, 0x{live:x}ULL); "
                    f"{re.wr_gpr(i1, w1, '_old')} }}"
                )
            else:
                out.append(
                    f"{indent}{{ const uint64_t _ea = {ea}; const {ut} _old = recomp::mem_r<{ut}>(_ea); "
                    f"const {ut} _add = {re.rd_gpr(i1, w1)}; "
                    f"recomp::mem_w<{ut}>(_ea, recomp::local::eval_add_rf<{ut}>({rf}, _old, _add, 0x{live:x}ULL)); "
                    f"{re.wr_gpr(i1, w1, '_old')} }}"
                )
        else:
            _, i0, w0 = op_reg_info(ops[0])
            out.append(
                f"{indent}{{ const {ut} _old = {re.rd_gpr(i0, w0)}; const {ut} _add = {re.rd_gpr(i1, w1)}; "
                f"{re.wr_gpr(i0, w0, f'recomp::local::eval_add_rf<{ut}>({rf}, _old, _add, 0x{live:x}ULL)')} "
                f"{re.wr_gpr(i1, w1, '_old')} }}"
            )
        return out, known_zero_mask

    if mnem == "bswap":
        w = ops[0].size
        ut = _c_uint_type(w)
        _, didx, dw = op_reg_info(ops[0])
        out.append(f"{indent}{re.wr_gpr(didx, dw, f'recomp::local::eval_bswap<{ut}>({re.rd_gpr(didx, dw)})')}")
        return out, known_zero_mask

    if mnem == "lea":
        ea, _ = _emit_mem_ea(insn, ops[1], rva, re)
        dst_w = ops[0].size
        val = f"static_cast<{_c_uint_type(dst_w)}>({ea})" if dst_w != 8 else ea
        out.append(f"{indent}{write_gpr_op(ops[0], val)}")
        return out, known_zero_mask

    if mnem == "movzx":
        src = read_int_op(ops[1], ops[1].size)
        dst_t = _c_uint_type(ops[0].size)
        out.append(f"{indent}{write_gpr_op(ops[0], f'static_cast<{dst_t}>({src})')}")
        return out, known_zero_mask

    if mnem in ("movsx", "movsxd"):
        src = read_int_op(ops[1], ops[1].size)
        src_st = _c_sint_type(ops[1].size)
        dst_st = _c_sint_type(ops[0].size)
        dst_ut = _c_uint_type(ops[0].size)
        out.append(f"{indent}{write_gpr_op(ops[0], f'static_cast<{dst_ut}>(static_cast<{dst_st}>(static_cast<{src_st}>({src})))')}")
        return out, known_zero_mask

    if mnem == "cwde":
        rax = re.gpr_lval(0)
        out.append(f"{indent}recomp::local::wr32({rax}, static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(recomp::local::rd16({rax})))));")
        return out, known_zero_mask
    if mnem == "cdqe":
        rax = re.gpr_lval(0)
        out.append(f"{indent}{rax} = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(recomp::local::rd32({rax}))));")
        return out, known_zero_mask
    if mnem == "cdq":
        rax, rdx = re.gpr_lval(0), re.gpr_lval(2)
        out.append(f"{indent}{rdx} = static_cast<uint32_t>(static_cast<int32_t>(recomp::local::rd32({rax})) >> 31);")
        return out, known_zero_mask
    if mnem == "cqo":
        rax, rdx = re.gpr_lval(0), re.gpr_lval(2)
        out.append(f"{indent}{rdx} = static_cast<uint64_t>(static_cast<int64_t>({rax}) >> 63);")
        return out, known_zero_mask

    # ---- CMOVcc (32-bit ALWAYS zero-extends dst even when condition is FALSE!) ----
    if mnem.startswith("cmov") and mnem[4:] in CC_MAP:
        cc_fn, _ = CC_MAP[mnem[4:]]
        w = ops[0].size
        src = read_int_op(ops[1], w)
        _, didx, dw = op_reg_info(ops[0])
        if dw == "32":
            cur = re.rd_gpr(didx, "32")
            out.append(f"{indent}{re.wr_gpr(didx, '32', f'(recomp::local::{cc_fn}({rf}) ? {src} : {cur})')}")
        else:
            out.append(f"{indent}if (recomp::local::{cc_fn}({rf})) {{ {re.wr_gpr(didx, dw, src)} }}")
        return out, known_zero_mask

    # ---- SETcc ----
    if mnem.startswith("set") and mnem[3:] in CC_MAP:
        cc_fn, _ = CC_MAP[mnem[3:]]
        expr = f"uint8_t(recomp::local::{cc_fn}({rf}) ? 1u : 0u)"
        if ops[0].type == X86_OP_REG:
            out.append(f"{indent}{write_gpr_op(ops[0], expr)}")
        else:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::mem_w<uint8_t>({ea}, {expr});")
        return out, known_zero_mask

    # ---- Bit Test (bt / bts / btr / btc, with optional lock) ----
    if mnem in ("bt", "bts", "btr", "btc"):
        w = ops[0].size
        ut = _c_uint_type(w)
        st = _c_sint_type(w)
        op_kind = {"bt": 0, "bts": 1, "btr": 2, "btc": 3}[mnem]
        if ops[0].type == X86_OP_REG:
            _, didx, dw = op_reg_info(ops[0])
            bit_expr = f"{ops[1].imm & 0xFF}ULL" if ops[1].type == X86_OP_IMM else f"static_cast<uint64_t>({read_int_op(ops[1], w)})"
            if mnem == "bt":
                out.append(f"{indent}recomp::local::eval_bt_reg_rf<{ut}>({rf}, {re.rd_gpr(didx, dw)}, {bit_expr});")
            else:
                out.append(f"{indent}{re.wr_gpr(didx, dw, f'recomp::local::eval_{mnem}_reg_rf<{ut}>({rf}, {re.rd_gpr(didx, dw)}, {bit_expr})')}")
        else:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            if ops[1].type == X86_OP_IMM:
                bit_off_expr = f"int64_t({ops[1].imm & (w * 8 - 1)})"
            else:
                bit_off_expr = f"static_cast<int64_t>(static_cast<{st}>({read_int_op(ops[1], w)}))"
            helper = "eval_lock_bt_mem_rf" if is_lock else "eval_bt_mem_rf"
            out.append(f"{indent}recomp::local::{helper}<{ut}>({rf}, {ea}, {bit_off_expr}, {op_kind});")
        return out, known_zero_mask

    # ---- Integer binary ALU ----
    if mnem in ("add", "adc", "sub", "sbb", "and", "or", "xor"):
        w = ops[0].size
        ut = _c_uint_type(w)
        src = read_int_op(ops[1], w)
        if is_lock and ops[0].type == X86_OP_MEM and mnem in ("add", "or"):
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::local::eval_lock_{mnem}_mem_rf<{ut}>({rf}, {ea}, {src}, 0x{live:x}ULL);")
            return out, known_zero_mask
        fn_name = f"eval_{mnem}_rf<{ut}>"
        if ops[0].type == X86_OP_REG:
            _, didx, dw = op_reg_info(ops[0])
            dst_cur = re.rd_gpr(didx, dw)
            out.append(f"{indent}{re.wr_gpr(didx, dw, f'recomp::local::{fn_name}({rf}, {dst_cur}, {src}, 0x{live:x}ULL)')}")
        else:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(
                f"{indent}{{ const uint64_t _ea = {ea}; "
                f"const {ut} _cur = recomp::mem_r<{ut}>(_ea); "
                f"recomp::mem_w<{ut}>(_ea, recomp::local::{fn_name}({rf}, _cur, {src}, 0x{live:x}ULL)); }}"
            )
        return out, known_zero_mask

    if mnem in ("cmp", "test"):
        w = ops[0].size
        ut = _c_uint_type(w)
        lhs = read_int_op(ops[0], w)
        rhs = read_int_op(ops[1], w)
        out.append(f"{indent}recomp::local::eval_{mnem}_rf<{ut}>({rf}, {lhs}, {rhs}, 0x{live:x}ULL);")
        return out, known_zero_mask

    if mnem in ("inc", "dec", "neg", "not"):
        w = ops[0].size
        ut = _c_uint_type(w)
        if ops[0].type == X86_OP_REG:
            _, didx, dw = op_reg_info(ops[0])
            cur = re.rd_gpr(didx, dw)
            if mnem == "not":
                res = f"static_cast<{ut}>(~({cur}))"
            else:
                res = f"recomp::local::eval_{mnem}_rf<{ut}>({rf}, {cur}, 0x{live:x}ULL)"
            out.append(f"{indent}{re.wr_gpr(didx, dw, res)}")
        else:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            if is_lock and mnem in ("inc", "dec"):
                out.append(f"{indent}recomp::local::eval_lock_{mnem}_mem_rf<{ut}>({rf}, {ea}, 0x{live:x}ULL);")
            elif mnem == "not":
                out.append(f"{indent}{{ const uint64_t _ea = {ea}; recomp::mem_w<{ut}>(_ea, static_cast<{ut}>(~recomp::mem_r<{ut}>(_ea))); }}")
            else:
                out.append(
                    f"{indent}{{ const uint64_t _ea = {ea}; "
                    f"recomp::mem_w<{ut}>(_ea, recomp::local::eval_{mnem}_rf<{ut}>({rf}, recomp::mem_r<{ut}>(_ea), 0x{live:x}ULL)); }}"
                )
        return out, known_zero_mask

    if mnem in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr"):
        w = ops[0].size
        ut = _c_uint_type(w)
        helper = "eval_shl_rf" if mnem in ("shl", "sal") else f"eval_{mnem}_rf"
        if len(ops) == 1:
            cnt_expr = "1u"
        elif ops[1].type == X86_OP_IMM:
            cnt_expr = f"{ops[1].imm & 0xFF}u"
        else:
            cnt_expr = f"static_cast<uint32_t>({re.rd_gpr(1, '8l')})"
        if ops[0].type == X86_OP_REG:
            _, didx, dw = op_reg_info(ops[0])
            cur = re.rd_gpr(didx, dw)
            out.append(f"{indent}{re.wr_gpr(didx, dw, f'recomp::local::{helper}<{ut}>({rf}, {cur}, {cnt_expr}, 0x{live:x}ULL)')}")
        else:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(
                f"{indent}{{ const uint64_t _ea = {ea}; "
                f"recomp::mem_w<{ut}>(_ea, recomp::local::{helper}<{ut}>({rf}, recomp::mem_r<{ut}>(_ea), {cnt_expr}, 0x{live:x}ULL)); }}"
            )
        return out, known_zero_mask

    if mnem in ("bsf", "bsr"):
        w = ops[0].size
        ut = _c_uint_type(w)
        _, didx, dw = op_reg_info(ops[0])
        dst_cur = re.rd_gpr(didx, dw)
        src = read_int_op(ops[1], w)
        out.append(f"{indent}{re.wr_gpr(didx, dw, f'recomp::local::eval_{mnem}_rf<{ut}>({rf}, {dst_cur}, {src}, 0x{live:x}ULL)')}")
        return out, known_zero_mask

    if mnem == "mul":
        w = ops[0].size
        src = read_int_op(ops[0], w)
        rax, rdx = re.gpr_lval(0), re.gpr_lval(2)
        if w == 8:
            out.append(f"{indent}recomp::local::eval_mul64_rf({rf}, {rax}, {rdx}, {src}, 0x{live:x}ULL);")
        elif w == 4:
            out.append(f"{indent}recomp::local::eval_mul32_rf({rf}, {rax}, {rdx}, {src}, 0x{live:x}ULL);")
        elif w == 2:
            out.append(f"{indent}recomp::local::eval_mul16_rf({rf}, {rax}, {rdx}, {src}, 0x{live:x}ULL);")
        elif w == 1:
            out.append(f"{indent}recomp::local::eval_mul8_rf({rf}, {rax}, {src}, 0x{live:x}ULL);")
        else:
            raise ValueError(f"Unsupported mul width {w}")
        return out, known_zero_mask

    if mnem == "imul":
        if len(ops) == 1:
            w = ops[0].size
            src = read_int_op(ops[0], w)
            rax, rdx = re.gpr_lval(0), re.gpr_lval(2)
            if w == 8:
                out.append(f"{indent}recomp::local::eval_imul64_rf({rf}, {rax}, {rdx}, {src}, 0x{live:x}ULL);")
            elif w == 4:
                out.append(f"{indent}recomp::local::eval_imul32_rf({rf}, {rax}, {rdx}, {src}, 0x{live:x}ULL);")
            elif w == 2:
                out.append(f"{indent}recomp::local::eval_imul16_rf({rf}, {rax}, {rdx}, {src}, 0x{live:x}ULL);")
            elif w == 1:
                out.append(f"{indent}recomp::local::eval_imul8_rf({rf}, {rax}, {src}, 0x{live:x}ULL);")
            else:
                raise ValueError(f"Unsupported 1-op imul width {w}")
        elif len(ops) == 2:
            w = ops[0].size
            ut = _c_uint_type(w)
            _, didx, dw = op_reg_info(ops[0])
            lhs = re.rd_gpr(didx, dw)
            rhs = read_int_op(ops[1], w)
            out.append(f"{indent}{re.wr_gpr(didx, dw, f'recomp::local::eval_imul_trunc_rf<{ut}>({rf}, {lhs}, {rhs}, 0x{live:x}ULL)')}")
        else:
            w = ops[0].size
            ut = _c_uint_type(w)
            _, didx, dw = op_reg_info(ops[0])
            lhs = read_int_op(ops[1], w)
            rhs = read_int_op(ops[2], w)
            out.append(f"{indent}{re.wr_gpr(didx, dw, f'recomp::local::eval_imul_trunc_rf<{ut}>({rf}, {lhs}, {rhs}, 0x{live:x}ULL)')}")
        return out, known_zero_mask

    if mnem in ("div", "idiv"):
        w = ops[0].size
        src = read_int_op(ops[0], w)
        rax, rdx = re.gpr_lval(0), re.gpr_lval(2)
        if w == 8:
            out.append(f"{indent}recomp::local::eval_{mnem}64({rax}, {rdx}, {src});")
        elif w == 4:
            out.append(f"{indent}recomp::local::eval_{mnem}32({rax}, {rdx}, {src});")
        elif w == 2:
            out.append(f"{indent}recomp::local::eval_{mnem}16({rax}, {rdx}, {src});")
        elif w == 1:
            out.append(f"{indent}recomp::local::eval_{mnem}8({rax}, {src});")
        else:
            raise ValueError(f"Unsupported {mnem} width {w}")
        return out, known_zero_mask

    # ---- SIMD Data Movement ----
    if mnem in ("movaps", "movups", "movapd", "movupd", "movdqa", "movdqu", "movntdq"):
        if ops[0].type == X86_OP_REG:
            _, didx, _ = op_reg_info(ops[0])
            src_expr, src_rdata = read_xmm_op(ops[1])
            src_is_zero = False
            if ops[1].type == X86_OP_REG:
                _, sidx, _ = op_reg_info(ops[1])
                src_is_zero = bool(known_zero_mask & (1 << sidx))
            out.append(f"{indent}{re.wr_xmm(didx, src_expr)}")
            known_zero_mask = update_xmm_meta_write(didx, is_zero=src_is_zero, rdata_src_rva=src_rdata)
        else:
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            src_expr, _ = read_xmm_op(ops[1])
            out.append(f"{indent}recomp::mem_w_xmm({ea}, {src_expr});")
        return out, known_zero_mask

    if mnem in ("movlps", "movlpd"):
        if ops[0].type == X86_OP_REG:
            _, didx, _ = op_reg_info(ops[0])
            ea, _ = _emit_mem_ea(insn, ops[1], rva, re)
            out.append(
                f"{indent}{re.wr_xmm(didx, f'vreinterpretq_u8_u64(vsetq_lane_u64(recomp::mem_r<uint64_t>({ea}), vreinterpretq_u64_u8({re.rd_xmm(didx)}), 0))')}"
            )
            known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        else:
            _, sidx, _ = op_reg_info(ops[1])
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::mem_w<uint64_t>({ea}, recomp::simd::movq_to_u64({re.rd_xmm(sidx)}));")
        return out, known_zero_mask

    if mnem == "movhps":
        if ops[0].type == X86_OP_REG:
            _, didx, _ = op_reg_info(ops[0])
            ea, _ = _emit_mem_ea(insn, ops[1], rva, re)
            out.append(
                f"{indent}{re.wr_xmm(didx, f'vreinterpretq_u8_u64(vsetq_lane_u64(recomp::mem_r<uint64_t>({ea}), vreinterpretq_u64_u8({re.rd_xmm(didx)}), 1))')}"
            )
            known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        else:
            _, sidx, _ = op_reg_info(ops[1])
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::mem_w<uint64_t>({ea}, vgetq_lane_u64(vreinterpretq_u64_u8({re.rd_xmm(sidx)}), 1));")
        return out, known_zero_mask

    if mnem in ("movlhps", "movhlps"):
        _, didx, _ = op_reg_info(ops[0])
        _, sidx, _ = op_reg_info(ops[1])
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({re.rd_xmm(didx)}, {re.rd_xmm(sidx)})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem == "movdq2q":
        _, didx, _ = op_reg_info(ops[0])
        _, sidx, _ = op_reg_info(ops[1])
        out.append(f"{indent}ctx->mm[{didx}] = recomp::simd::movq_to_u64({re.rd_xmm(sidx)});")
        return out, known_zero_mask

    if mnem == "pshufw":
        _, didx, _ = op_reg_info(ops[0])
        imm = ops[2].imm & 0xFF
        out.append(f"{indent}ctx->mm[{didx}] = recomp::simd::mm_pshufw<0x{imm:02x}u>({read_mm_op(ops[1])});")
        return out, known_zero_mask

    if mnem == "movd":
        if is_mm_op(ops[0]):
            _, didx, _ = op_reg_info(ops[0])
            src32 = read_int_op(ops[1], 4)
            out.append(f"{indent}ctx->mm[{didx}] = static_cast<uint64_t>({src32});")
            return out, known_zero_mask
        if is_mm_op(ops[1]):
            _, sidx, _ = op_reg_info(ops[1])
            val32 = f"static_cast<uint32_t>(ctx->mm[{sidx}])"
            if ops[0].type == X86_OP_REG:
                out.append(f"{indent}{write_gpr_op(ops[0], val32)}")
            else:
                ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
                out.append(f"{indent}recomp::mem_w<uint32_t>({ea}, {val32});")
            return out, known_zero_mask
        if is_xmm_op(ops[0]):
            _, didx, _ = op_reg_info(ops[0])
            src32 = read_int_op(ops[1], 4)
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::movd_from_u32({src32})')}")
            known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        else:
            _, sidx, _ = op_reg_info(ops[1])
            val32 = f"recomp::simd::movd_to_u32({re.rd_xmm(sidx)})"
            if ops[0].type == X86_OP_REG:
                out.append(f"{indent}{write_gpr_op(ops[0], val32)}")
            else:
                ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
                out.append(f"{indent}recomp::mem_w<uint32_t>({ea}, {val32});")
        return out, known_zero_mask

    if mnem == "movss":
        if ops[0].type == X86_OP_REG:
            _, didx, _ = op_reg_info(ops[0])
            if ops[1].type == X86_OP_MEM:
                ea, _ = _emit_mem_ea(insn, ops[1], rva, re)
                out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::movd_from_u32(recomp::mem_r<uint32_t>({ea}))')}")
            else:
                _, sidx, _ = op_reg_info(ops[1])
                out.append(
                    f"{indent}{re.wr_xmm(didx, f'vreinterpretq_u8_u32(vsetq_lane_u32(recomp::simd::movd_to_u32({re.rd_xmm(sidx)}), vreinterpretq_u32_u8({re.rd_xmm(didx)}), 0))')}"
                )
            known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        else:
            _, sidx, _ = op_reg_info(ops[1])
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::mem_w<uint32_t>({ea}, recomp::simd::movd_to_u32({re.rd_xmm(sidx)}));")
        return out, known_zero_mask

    if mnem == "movsd" and len(ops) == 2:
        if ops[0].type == X86_OP_REG:
            _, didx, _ = op_reg_info(ops[0])
            if ops[1].type == X86_OP_MEM:
                ea, _ = _emit_mem_ea(insn, ops[1], rva, re)
                out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::movq_from_u64(recomp::mem_r<uint64_t>({ea}))')}")
            else:
                _, sidx, _ = op_reg_info(ops[1])
                out.append(
                    f"{indent}{re.wr_xmm(didx, f'vreinterpretq_u8_u64(vsetq_lane_u64(recomp::simd::movq_to_u64({re.rd_xmm(sidx)}), vreinterpretq_u64_u8({re.rd_xmm(didx)}), 0))')}"
                )
            known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        else:
            _, sidx, _ = op_reg_info(ops[1])
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::mem_w<uint64_t>({ea}, recomp::simd::movq_to_u64({re.rd_xmm(sidx)}));")
        return out, known_zero_mask

    if mnem == "movq":
        if is_mm_op(ops[0]):
            _, didx, _ = op_reg_info(ops[0])
            if is_mm_op(ops[1]):
                _, sidx, _ = op_reg_info(ops[1])
                src64 = f"ctx->mm[{sidx}]"
            else:
                src64 = read_int_op(ops[1], 8)
            out.append(f"{indent}ctx->mm[{didx}] = {src64};")
            return out, known_zero_mask
        if is_mm_op(ops[1]):
            _, sidx, _ = op_reg_info(ops[1])
            val64 = f"ctx->mm[{sidx}]"
            if ops[0].type == X86_OP_REG:
                out.append(f"{indent}{write_gpr_op(ops[0], val64)}")
            else:
                ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
                out.append(f"{indent}recomp::mem_w<uint64_t>({ea}, {val64});")
            return out, known_zero_mask
        if is_xmm_op(ops[0]):
            _, didx, _ = op_reg_info(ops[0])
            if is_xmm_op(ops[1]):
                _, sidx, _ = op_reg_info(ops[1])
                src64 = f"recomp::simd::movq_to_u64({re.rd_xmm(sidx)})"
            else:
                src64 = read_int_op(ops[1], 8)
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::movq_from_u64({src64})')}")
            known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        else:
            _, sidx, _ = op_reg_info(ops[1])
            val64 = f"recomp::simd::movq_to_u64({re.rd_xmm(sidx)})"
            if ops[0].type == X86_OP_REG:
                out.append(f"{indent}{write_gpr_op(ops[0], val64)}")
            else:
                ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
                out.append(f"{indent}recomp::mem_w<uint64_t>({ea}, {val64});")
        return out, known_zero_mask

    # ---- SIMD Peephole #1: pxor self-zero & punpcklbw/punpckhbw_zero (UXTL / UXTL2) ----
    if mnem in ("pxor", "xorps", "xorpd"):
        if is_mm_op(ops[0]):
            _, didx, _ = op_reg_info(ops[0])
            if is_mm_op(ops[1]) and op_reg_info(ops[1])[1] == didx:
                out.append(f"{indent}ctx->mm[{didx}] = 0ULL;")
            else:
                out.append(f"{indent}ctx->mm[{didx}] ^= {read_mm_op(ops[1])};")
            return out, known_zero_mask
        _, didx, _ = op_reg_info(ops[0])
        if ops[1].type == X86_OP_REG and op_reg_info(ops[1])[1] == didx:
            out.append(f"{indent}{re.wr_xmm(didx, 'vdupq_n_u8(0)')}")
            known_zero_mask = update_xmm_meta_write(didx, is_zero=True)
        else:
            src_expr, _ = read_xmm_op(ops[1])
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::pxor({re.rd_xmm(didx)}, {src_expr})')}")
            known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("punpcklbw", "punpckhbw"):
        if is_mm_op(ops[0]):
            _, didx, _ = op_reg_info(ops[0])
            src64 = read_mm_op(ops[1])
            out.append(
                f"{indent}ctx->mm[{didx}] = recomp::simd::movq_to_u64("
                f"recomp::simd::{mnem}(recomp::simd::movq_from_u64(ctx->mm[{didx}]), recomp::simd::movq_from_u64({src64})));"
            )
            return out, known_zero_mask
        _, didx, _ = op_reg_info(ops[0])
        if ops[1].type == X86_OP_REG and (known_zero_mask & (1 << op_reg_info(ops[1])[1])):
            stats["peephole_punpck_zero"] += 1
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}_zero({re.rd_xmm(didx)})')}")
        else:
            src_expr, _ = read_xmm_op(ops[1])
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    # ---- SIMD Peephole #2: .rdata 16B pshufb clean-mask / rev32 ----
    if mnem == "pshufb":
        _, didx, _ = op_reg_info(ops[0])
        src_expr, mask_rdata_rva = read_xmm_op(ops[1])
        mask_bytes = _read_rdata_16b(data, sections, mask_rdata_rva) if mask_rdata_rva is not None else None
        if mask_bytes == _REV32_MASK:
            stats["peephole_pshufb_rev32"] += 1
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::pshufb_rev32({re.rd_xmm(didx)})')}")
        elif mask_bytes is not None and all((b & 0x70) == 0 for b in mask_bytes):
            stats["peephole_pshufb_clean"] += 1
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::pshufb_clean_mask({re.rd_xmm(didx)}, {src_expr})')}")
        else:
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::pshufb({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    # ---- SIMD Peephole #3: Immediate vs Variable Shifts (XMM + MMX) ----
    if mnem in ("psrlw", "psraw", "psllw", "psrld", "psrad", "pslld", "psrlq", "psllq", "psrldq", "pslldq"):
        if is_mm_op(ops[0]):
            _, didx, _ = op_reg_info(ops[0])
            if ops[1].type == X86_OP_IMM:
                imm = ops[1].imm & 0xFF
                out.append(
                    f"{indent}ctx->mm[{didx}] = recomp::simd::movq_to_u64("
                    f"recomp::simd::{mnem}_imm<{imm}u>(recomp::simd::movq_from_u64(ctx->mm[{didx}])));"
                )
            else:
                src64 = read_mm_op(ops[1])
                out.append(
                    f"{indent}ctx->mm[{didx}] = recomp::simd::movq_to_u64("
                    f"recomp::simd::{mnem}_var(recomp::simd::movq_from_u64(ctx->mm[{didx}]), recomp::simd::movq_from_u64({src64})));"
                )
            return out, known_zero_mask
        _, didx, _ = op_reg_info(ops[0])
        if ops[1].type == X86_OP_IMM:
            stats["peephole_imm_shift"] += 1
            imm = ops[1].imm & 0xFF
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}_imm<{imm}u>({re.rd_xmm(didx)})')}")
        else:
            src_expr, _ = read_xmm_op(ops[1])
            out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}_var({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    # ---- SIMD Shuffles, Blends & Inserts with Immediate ----
    if mnem in ("pshuflw", "pshufhw", "pshufd"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr, _ = read_xmm_op(ops[1])
        imm = ops[2].imm & 0xFF
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}<0x{imm:02x}u>({src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("shufps", "shufpd", "pblendw"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr, _ = read_xmm_op(ops[1])
        imm = ops[2].imm & 0xFF
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}<0x{imm:02x}u>({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("pinsrw", "pinsrd"):
        _, didx, _ = op_reg_info(ops[0])
        src_w = ops[1].size if ops[1].size in (1, 2, 4, 8) else 4
        val_expr = f"static_cast<uint32_t>({read_int_op(ops[1], src_w)})"
        imm = ops[2].imm & 0xFF
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}<{imm}u>({re.rd_xmm(didx)}, {val_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    # ---- SIMD SSE4.1 Widening Extensions (exact 4B/8B mem loads!) ----
    if mnem == "pmovzxbd":
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 4)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::pmovzxbd({src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("pmovzxbw", "pmovsxbw", "pmovzxwd", "pmovsxwd", "pmovzxdq", "pmovsxdq"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 8)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    # ---- SIMD Extracts, Movemask & PTEST ----
    if mnem in ("pextrb", "pextrw", "pextrd", "pextrq"):
        _, sidx, _ = op_reg_info(ops[1])
        imm = ops[2].imm & 0xFF
        val = f"recomp::simd::{mnem}<{imm}u>({re.rd_xmm(sidx)})"
        if ops[0].type == X86_OP_REG:
            out.append(f"{indent}{write_gpr_op(ops[0], val)}")
        else:
            w = {"pextrb": 1, "pextrw": 2, "pextrd": 4, "pextrq": 8}[mnem]
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::mem_w<{_c_uint_type(w)}>({ea}, static_cast<{_c_uint_type(w)}>({val}));")
        return out, known_zero_mask

    if mnem == "pmovmskb":
        if is_mm_op(ops[1]):
            _, sidx, _ = op_reg_info(ops[1])
            out.append(f"{indent}{write_gpr_op(ops[0], f'recomp::simd::mm_pmovmskb(ctx->mm[{sidx}])')}")
            return out, known_zero_mask
        _, sidx, _ = op_reg_info(ops[1])
        out.append(f"{indent}{write_gpr_op(ops[0], f'recomp::simd::pmovmskb({re.rd_xmm(sidx)})')}")
        return out, known_zero_mask

    if mnem in ("movmskps", "movmskpd"):
        _, sidx, _ = op_reg_info(ops[1])
        out.append(f"{indent}{write_gpr_op(ops[0], f'recomp::simd::{mnem}({re.rd_xmm(sidx)})')}")
        return out, known_zero_mask

    if mnem == "ptest":
        lhs_expr, _ = read_xmm_op(ops[0])
        rhs_expr, _ = read_xmm_op(ops[1])
        out.append(f"{indent}recomp::simd::eval_ptest_rf({rf}, {lhs_expr}, {rhs_expr}, 0x{live:x}ULL);")
        return out, known_zero_mask

    # ---- Scalar Floating-Point (SSE / SSE2: ss / sd, exact 4B / 8B mem reads!) ----
    if mnem in ("addsd", "subsd", "mulsd", "divsd", "sqrtsd", "minsd", "maxsd"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 8)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("addss", "subss", "mulss", "divss", "sqrtss", "minss", "maxss"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 4)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("comisd", "ucomisd"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 8)
        out.append(f"{indent}recomp::simd::eval_comisd_rf({rf}, {re.rd_xmm(didx)}, {src_expr}, 0x{live:x}ULL);")
        return out, known_zero_mask

    if mnem in ("comiss", "ucomiss"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 4)
        out.append(f"{indent}recomp::simd::eval_comiss_rf({rf}, {re.rd_xmm(didx)}, {src_expr}, 0x{live:x}ULL);")
        return out, known_zero_mask

    if mnem == "cmpsd" and len(ops) == 3:
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 8)
        pred = ops[2].imm & 7
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::cmpsd_imm<{pred}u>({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    # ---- Packed FP Comparisons & Unary FP Ops ----
    _CMPPS_PRED = {
        "cmpeqps": 0, "cmpltps": 1, "cmpleps": 2, "cmpunordps": 3,
        "cmpneqps": 4, "cmpnltps": 5, "cmpnleps": 6, "cmpordps": 7,
    }
    _CMPPD_PRED = {
        "cmpeqpd": 0, "cmpltpd": 1, "cmplepd": 2, "cmpunordpd": 3,
        "cmpneqpd": 4, "cmpnltpd": 5, "cmpnlepd": 6, "cmpordpd": 7,
    }
    if mnem in _CMPPS_PRED or mnem == "cmpps":
        _, didx, _ = op_reg_info(ops[0])
        src_expr, _ = read_xmm_op(ops[1])
        pred = _CMPPS_PRED[mnem] if mnem in _CMPPS_PRED else (ops[2].imm & 7)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::cmpps_imm<{pred}u>({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in _CMPPD_PRED or mnem == "cmppd":
        _, didx, _ = op_reg_info(ops[0])
        src_expr, _ = read_xmm_op(ops[1])
        pred = _CMPPD_PRED[mnem] if mnem in _CMPPD_PRED else (ops[2].imm & 7)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::cmppd_imm<{pred}u>({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("sqrtps", "rcpps", "rsqrtps"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr, _ = read_xmm_op(ops[1])
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    # ---- FP <-> Int Conversions (exact 4B/8B/16B memory loads!) ----
    if mnem in ("cvtdq2pd", "cvtps2pd"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 8)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("cvtdq2ps", "cvtpd2ps", "cvtps2dq", "cvttps2dq", "cvtpd2dq", "cvttpd2dq"):
        _, didx, _ = op_reg_info(ops[0])
        src_expr, _ = read_xmm_op(ops[1])
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem == "cvtsd2ss":
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 8)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::cvtsd2ss({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem == "cvtss2sd":
        _, didx, _ = op_reg_info(ops[0])
        src_expr = read_scalar_xmm_op(ops[1], 4)
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::cvtss2sd({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("cvtsi2sd", "cvtsi2ss"):
        _, didx, _ = op_reg_info(ops[0])
        sw = ops[1].size if ops[1].size in (4, 8) else 4
        sval = f"static_cast<int64_t>(static_cast<{_c_sint_type(sw)}>({read_int_op(ops[1], sw)}))"
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{mnem}({re.rd_xmm(didx)}, {sval})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    if mnem in ("cvttsd2si", "cvtsd2si", "cvttss2si", "cvtss2si"):
        dw = ops[0].size
        ut = _c_uint_type(dw)
        st = _c_sint_type(dw)
        mem_b = 8 if "sd" in mnem else 4
        src_expr = read_scalar_xmm_op(ops[1], mem_b)
        out.append(f"{indent}{write_gpr_op(ops[0], f'static_cast<{ut}>(recomp::simd::{mnem}<{st}>({src_expr}))')}")
        return out, known_zero_mask

    # ---- General Binary SIMD ops (XMM + MMX + FP bitwise/unpack aliases) ----
    _SIMD_ALIAS = {
        "andps": "pand", "andpd": "pand",
        "andnps": "pandn", "andnpd": "pandn",
        "orps": "por", "orpd": "por",
        "unpcklps": "punpckldq", "unpckhps": "punpckhdq",
        "unpcklpd": "punpcklqdq", "unpckhpd": "punpckhqdq",
    }
    _BIN_SIMD = {
        "pand", "pandn", "por",
        "paddb", "paddw", "paddd", "paddq",
        "psubb", "psubw", "psubd", "psubq",
        "paddusw", "psubusw", "paddusb", "psubusb", "paddsw", "psubsw", "pavgb", "pavgw",
        "pminsw", "pmaxsw", "pminub", "pmaxub",
        "pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd",
        "punpcklwd", "punpckhwd", "punpckldq", "punpckhdq", "punpcklqdq", "punpckhqdq",
        "pmaddwd", "pmulhuw", "pmulhw", "pmullw", "pmulhrsw", "pmuludq",
        "phaddw", "phaddd", "psignd",
        "packuswb", "packssdw", "packsswb", "packusdw",
        "psadbw",
        "addps", "subps", "mulps", "divps", "minps", "maxps", "haddps",
        "addpd", "subpd", "mulpd", "divpd", "minpd", "maxpd",
    }
    simd_fn = _SIMD_ALIAS.get(mnem, mnem)
    if simd_fn in _BIN_SIMD:
        if is_mm_op(ops[0]):
            _, didx, _ = op_reg_info(ops[0])
            src64 = read_mm_op(ops[1])
            if simd_fn in ("packssdw", "packuswb", "punpckhwd"):
                out.append(f"{indent}ctx->mm[{didx}] = recomp::simd::mm_{simd_fn}(ctx->mm[{didx}], {src64});")
            else:
                out.append(
                    f"{indent}ctx->mm[{didx}] = recomp::simd::movq_to_u64("
                    f"recomp::simd::{simd_fn}(recomp::simd::movq_from_u64(ctx->mm[{didx}]), recomp::simd::movq_from_u64({src64})));"
                )
            return out, known_zero_mask
        _, didx, _ = op_reg_info(ops[0])
        src_expr, _ = read_xmm_op(ops[1])
        out.append(f"{indent}{re.wr_xmm(didx, f'recomp::simd::{simd_fn}({re.rd_xmm(didx)}, {src_expr})')}")
        known_zero_mask = update_xmm_meta_write(didx, is_zero=False)
        return out, known_zero_mask

    # ---- Legacy x87 FPU instructions (MSVC x64 CRT fmod/sincos/setjmp) ----
    if mnem in ("fld", "fst", "fstp", "fsincos", "fxam", "fprem", "fnstsw", "fstsw", "fldcw", "fnstcw", "fstcw", "fnclex", "fclex"):
        def _x87_st_idx(op) -> int:
            rname = insn.reg_name(op.reg).lower()
            if rname.startswith("st(") and rname.endswith(")"):
                return int(rname[3:-1])
            return 0

        if mnem == "fld":
            if ops[0].type == X86_OP_MEM:
                ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
                if ops[0].size == 4:
                    out.append(f"{indent}recomp::x87::push(static_cast<double>(recomp::mem_r<float>({ea})));")
                else:
                    out.append(f"{indent}recomp::x87::push(recomp::mem_r<double>({ea}));")
            else:
                out.append(f"{indent}recomp::x87::fld_st({_x87_st_idx(ops[0])}u);")
            return out, known_zero_mask
        if mnem in ("fst", "fstp"):
            pop_it = (mnem == "fstp")
            if ops[0].type == X86_OP_MEM:
                ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
                val_expr = "recomp::x87::pop()" if pop_it else "recomp::x87::peek(0u)"
                if ops[0].size == 4:
                    out.append(f"{indent}recomp::mem_w<float>({ea}, static_cast<float>({val_expr}));")
                else:
                    out.append(f"{indent}recomp::mem_w<double>({ea}, {val_expr});")
            else:
                idx = _x87_st_idx(ops[0])
                fn = "fstp_st" if pop_it else "fst_st"
                out.append(f"{indent}recomp::x87::{fn}({idx}u);")
            return out, known_zero_mask
        if mnem == "fsincos":
            out.append(f"{indent}recomp::x87::fsincos();")
            return out, known_zero_mask
        if mnem == "fxam":
            out.append(f"{indent}recomp::x87::fxam();")
            return out, known_zero_mask
        if mnem == "fprem":
            out.append(f"{indent}recomp::x87::fprem();")
            return out, known_zero_mask
        if mnem in ("fnclex", "fclex"):
            out.append(f"{indent}recomp::x87::fnclex();")
            return out, known_zero_mask
        if mnem in ("fnstsw", "fstsw"):
            if ops[0].type == X86_OP_MEM:
                ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
                out.append(f"{indent}recomp::mem_w<uint16_t>({ea}, recomp::x87::fnstsw());")
            else:
                out.append(f"{indent}{write_gpr_op(ops[0], 'recomp::x87::fnstsw()')}")
            return out, known_zero_mask
        if mnem == "fldcw":
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::x87::fldcw(recomp::mem_r<uint16_t>({ea}));")
            return out, known_zero_mask
        if mnem in ("fnstcw", "fstcw"):
            ea, _ = _emit_mem_ea(insn, ops[0], rva, re)
            out.append(f"{indent}recomp::mem_w<uint16_t>({ea}, recomp::x87::fnstcw());")
            return out, known_zero_mask

    # Unsupported opcode (recorded in stats; never silently skipped!)
    stats["unsupported_insns"] += 1
    stats["unsupported_mnems"].add(mnem)
    out.append(f"{indent}// UNSUPPORTED x64 insn 0x{rva:08x}: {mnem} {insn.op_str}")
    out.append(f"{indent}std::abort();")
    return out, known_zero_mask


def _emit_function_cpp(
    pe_name: str,
    func: Dict[str, Any],
    cfg: FunctionCFG,
    ana: Optional[RegPromoteAnalysis],
    opt_promote: bool,
    known_fn_rvas: Set[int],
    data: bytes,
    sections: List[Dict[str, Any]],
    emit_lines: bool,
    trace_mode: str,
    stats: Dict[str, int],
) -> str:
    begin_rva = func["begin_rva"]
    fn_name = f"f_{begin_rva:08x}"
    has_eh = func["has_ehandler"]
    re = _RegEmitter(promote=opt_promote, has_local_rf=(ana.touches_flags if ana is not None else False))
    out: List[str] = []

    meta_name = func.get("meta_name", "")
    meta_src = func.get("meta_source_file", "")
    meta_line = func.get("meta_source_line", 0)
    meta_lmap = func.get("meta_line_map", {})

    if meta_name:
        out.append(f"// Symbol: {meta_name}")
    if emit_lines:
        if meta_src and meta_line > 0:
            out.append(f'#line {meta_line} "{meta_src}"')
        else:
            out.append(f'#line {begin_rva} "{pe_name}.x64"')

    out.append(f"void {fn_name}(recomp::CPUContext* __restrict ctx) {{")
    out.append("    using namespace recomp;")

    if not cfg.blocks:
        out.append(f"    ctx->rip = g_this_mod_base + 0x{begin_rva:08x}ULL;")
        out.append("}")
        return "\n".join(out)

    if opt_promote and ana is not None:
        out.extend(emit_prologue_loads(ana, indent="    "))

    landing_rvas = (
        sorted(
            set(func["landing_pads"])
            | ({b for b in cfg.blocks if b != begin_rva and b in cfg.branch_targets} if not func["scope_records"] else set())
        )
        if has_eh
        else []
    )
    landing_rvas = [lp for lp in landing_rvas if lp in cfg.blocks]

    body_indent = "    "
    if has_eh:
        out.append("    const uint64_t my_entry_rsp = ctx->gpr[4];")
        out.append("    uint32_t resume_rva = 0;")
        out.append("    for (;;) {")
        out.append("        try {")
        out.append("            if (resume_rva != 0) [[unlikely]] {")
        out.append("                switch (resume_rva) {")
        for lp in landing_rvas:
            out.append(f"                case 0x{lp:08x}u:")
            out.append("                    resume_rva = 0;")
            out.append(f"                    goto L_{lp:08x};")
        out.append("                default:")
        out.append("                    std::abort();")
        out.append("                }")
        out.append("            }")
        body_indent = "            "

    needed_labels = set(cfg.branch_targets) | set(landing_rvas)
    last_line_tag: Optional[Tuple[str, int]] = (
        (meta_src, meta_line) if (emit_lines and meta_src and meta_line > 0)
        else ((f"{pe_name}.x64", begin_rva) if emit_lines else None)
    )

    for bb_rva, bb in cfg.blocks.items():
        if bb_rva in needed_labels:
            out.append(f"{body_indent[:-4] if len(body_indent) >= 4 else ''}L_{bb_rva:08x}:")

        if trace_mode == "bb":
            out.append(f"{body_indent}(void)recomp::trace::fnv1a_hash_context(*ctx);")

        kz = cfg.known_zero_in.get(bb_rva, 0)
        xmm_rdata: Dict[int, int] = {}
        for insn in bb["insns"]:
            irva = insn.address - cfg.image_base
            stats["lifted_insns"] += 1
            line_tag: Optional[Tuple[str, int]] = None
            if emit_lines:
                if irva in meta_lmap:
                    line_tag = (meta_lmap[irva][0], int(meta_lmap[irva][1]))
                else:
                    line_tag = (f"{pe_name}.x64", irva)
            if trace_mode == "insn":
                if line_tag is not None:
                    out.append(f'#line {line_tag[1]} "{line_tag[0]}"')
                out.append(f"{body_indent}(void)recomp::trace::fnv1a_hash_context(*ctx);")
            is_probe = False
            if opt_promote and ana is not None:
                _, _, _, _, _, is_probe, _ = ana.insn_rw[irva]
                if is_probe:
                    fmask = ana.sync_flush_map.get(irva, 0)
                    out.extend(emit_flush_mask(fmask, ana.touches_flags, indent=body_indent))
            ilines, kz = _emit_insn_cpp(
                insn=insn,
                rva=irva,
                cfg=cfg,
                ana=ana if opt_promote else None,
                re=re,
                known_fn_rvas=known_fn_rvas,
                data=data,
                sections=sections,
                known_zero_mask=kz,
                xmm_rdata_rva=xmm_rdata,
                stats=stats,
                indent=body_indent + ("    " if is_probe else ""),
            )
            if is_probe and ilines:
                is_mem_write = "true" if any("mem_w" in il for il in ilines) else "false"
                out.append(f"{body_indent}{{ recomp::eh::FaultProbeFrame _pf{{}};")
                out.append(f"{body_indent}    _pf.prev = recomp::eh::t_active_fault_probe;")
                out.append(f"{body_indent}    _pf.guest_rip = g_this_mod_base + 0x{irva:08x}ULL;")
                out.append(f"{body_indent}    _pf.is_write = {is_mem_write};")
                out.append(f"{body_indent}    recomp::eh::t_active_fault_probe = &_pf;")
                out.append("#if defined(__linux__) || defined(__ANDROID__)")
                out.append(f"{body_indent}    if (sigsetjmp(_pf.jmp_buf, 1) != 0) [[unlikely]] {{")
                out.append("#else")
                out.append(f"{body_indent}    if (setjmp(_pf.jmp_buf) != 0) [[unlikely]] {{")
                out.append("#endif")
                out.append(f"{body_indent}        recomp::eh::t_active_fault_probe = _pf.prev;")
                out.append(f"{body_indent}        recomp::eh::raise_access_violation_from_probe(g_this_mod_base + 0x{irva:08x}ULL, _pf.fault_addr, {is_mem_write});")
                if opt_promote and ana is not None:
                    out.extend(emit_reload_mask(ana.touched_mask, ana.touches_flags, indent=body_indent + "        "))
                out.append(f"{body_indent}    }}")
                if line_tag is not None:
                    for il in ilines:
                        out.append(f'#line {line_tag[1]} "{line_tag[0]}"')
                        out.append(il)
                    last_line_tag = line_tag
                else:
                    out.extend(ilines)
                out.append(f"{body_indent}    recomp::eh::t_active_fault_probe = _pf.prev;")
                out.append(f"{body_indent}}}")
            elif line_tag is not None and ilines:
                # Re-anchor #line before every emitted C++ line of this x64 instruction so multi-line
                # lowerings (call/push/ret) never drift by +N lines in DWARF .debug_line.
                for il in ilines:
                    out.append(f'#line {line_tag[1]} "{line_tag[0]}"')
                    out.append(il)
                last_line_tag = line_tag
            else:
                out.extend(ilines)

    if has_eh:
        out.append("            return;")
        out.append("        } catch (const recomp::eh::GuestUnwindTransfer& u) {")
        out.append("            if (u.target_entry_rsp != my_entry_rsp) throw;")
        if opt_promote and ana is not None:
            out.extend(emit_reload_mask(ana.touched_mask, ana.touches_flags, indent="            "))
        out.append("            resume_rva = u.target_rva;")
        out.append("        }")
        out.append("    }")

    out.append("}")
    return "\n".join(out)


def emit_recompiled_module(
    info: Dict[str, Any],
    out_dir: str,
    emit_lines: bool,
    trace_mode: str,
    cmake_manifest_path: str,
    opt_promote: bool = True,
    max_functions: int = 0,
    companion_meta: Optional[Dict[str, Any]] = None,
    chunk_max_funcs: int = 200,
) -> Dict[str, Any]:
    os.makedirs(out_dir, exist_ok=True)
    data = info["_data"]
    sections = info["sections"]
    image_base = info["image_base_int"]
    entry_rva = info["entry_rva_int"]
    pe_name = info["input"]

    md = None
    try:
        from capstone import CS_ARCH_X86, CS_MODE_64, Cs

        md = Cs(CS_ARCH_X86, CS_MODE_64)
        md.detail = True
    except ImportError:
        md = None

    funcs = _discover_all_functions(
        data,
        sections,
        image_base,
        entry_rva,
        info["_pdata_funcs"],
        md,
        companion_meta=companion_meta,
        data_dirs=info.get("_data_dirs"),
    )
    if max_functions > 0:
        funcs = funcs[:max_functions]

    # Deduplicate by begin_rva and partition deterministically for Ninja incremental builds:
    # - Wine controlled-LLVM PEs bucket by source compilation unit (meta_source_file) so patching
    #   a single .c file never causes cross-unit chunk drift.
    # - Standard x64 PEs bucket by fixed 64 KiB RVA windows subdivided to at most chunk_max_funcs (default 200).
    seen_begin: Set[int] = set()
    ordered_funcs: List[Dict[str, Any]] = []
    raw_groups: Dict[str, List[Dict[str, Any]]] = {}
    has_wine_src_groups = any(f.get("meta_source_file") for f in funcs)
    for f in funcs:
        rva = f["begin_rva"]
        if rva in seen_begin:
            continue
        seen_begin.add(rva)
        ordered_funcs.append(f)
        if has_wine_src_groups:
            src_key = f.get("meta_source_file") or "runtime_stubs"
            safe_key = re.sub(r"[^a-zA-Z0-9_]", "_", src_key).lower()
            raw_groups.setdefault(f"src_{safe_key}", []).append(f)
        else:
            raw_groups.setdefault(f"rva_{rva >> 16:04x}", []).append(f)

    max_per_chunk = max(1, int(chunk_max_funcs))
    chunk_groups: List[Tuple[str, List[Dict[str, Any]]]] = []
    for gkey in sorted(raw_groups.keys()):
        gfuncs = raw_groups[gkey]
        if len(gfuncs) <= max_per_chunk:
            chunk_groups.append((f"chunk_{gkey}.cpp", gfuncs))
        else:
            for sub_idx in range(0, len(gfuncs), max_per_chunk):
                part = sub_idx // max_per_chunk
                chunk_groups.append((f"chunk_{gkey}_p{part:02d}.cpp", gfuncs[sub_idx:sub_idx + max_per_chunk]))

    known_fn_rvas: Set[int] = set(seen_begin)

    # Emit shared forward declarations header for intra-module direct calls
    decl_lines = [
        "#pragma once",
        '#include "recomp_helpers.hpp"',
        "",
        "extern uintptr_t g_this_mod_base;",
        "",
        "namespace recomp::gen {",
    ]
    for rva in sorted(known_fn_rvas):
        decl_lines.append(f"void f_{rva:08x}(recomp::CPUContext* __restrict ctx);")
    decl_lines.append("} // namespace recomp::gen")
    decl_lines.append("")
    _write_if_changed(os.path.join(out_dir, "recomp_decls.hpp"), "\n".join(decl_lines))

    chunk_files: List[str] = []
    written_chunks = 0
    total_try_mem_ops = 0
    total_emitted_landing_pads = 0
    plain_count = 0
    ehandler_count = 0
    leaf_promoted_count = 0
    all_fn_rvas: List[int] = []
    stats: Dict[str, Any] = {
        "lifted_insns": 0,
        "unsupported_insns": 0,
        "unsupported_mnems": set(),
        "peephole_punpck_zero": 0,
        "peephole_pshufb_clean": 0,
        "peephole_pshufb_rev32": 0,
        "peephole_imm_shift": 0,
    }

    for chunk_name, b_funcs in chunk_groups:
        lines = [
            '#include "recomp_decls.hpp"',
            '#include "guest_unwind.hpp"',
            '#include "recomp_helpers.hpp"',
            '#include "recomp_neon_fixed.hpp"',
            '#include "recomp_trace.hpp"',
            "#include <cstdlib>",
            "",
            "namespace recomp::gen {",
            "",
        ]
        for f in b_funcs:
            insns: List[Any] = []
            code_off = _rva_to_off(sections, f["begin_rva"])
            if md is not None and code_off is not None and f["end_rva"] > f["begin_rva"]:
                code_slice = data[code_off:min(len(data), code_off + (f["end_rva"] - f["begin_rva"]))]
                insns = list(md.disasm(code_slice, image_base + f["begin_rva"]))

            cfg = FunctionCFG(f, insns, image_base, data=data, sections=sections)
            total_try_mem_ops += cfg.try_mem_ops
            ana = (
                RegPromoteAnalysis(
                    cfg=cfg,
                    image_base=image_base,
                    reg_map=REG_MAP,
                    try_ranges=f["try_ranges"],
                    trace_mode=trace_mode,
                    has_ehandler=f["has_ehandler"],
                )
                if opt_promote and cfg.blocks
                else None
            )
            if ana is not None and ana.is_leaf:
                leaf_promoted_count += 1

            if f["has_ehandler"]:
                ehandler_count += 1
                lps = set(f["landing_pads"]) | (
                    {b for b in cfg.blocks if b != f["begin_rva"] and b in cfg.branch_targets}
                    if not f["scope_records"]
                    else set()
                )
                total_emitted_landing_pads += len([lp for lp in lps if lp in cfg.blocks])
            else:
                plain_count += 1

            all_fn_rvas.append(f["begin_rva"])
            lines.append(
                _emit_function_cpp(
                    pe_name=pe_name,
                    func=f,
                    cfg=cfg,
                    ana=ana,
                    opt_promote=opt_promote,
                    known_fn_rvas=known_fn_rvas,
                    data=data,
                    sections=sections,
                    emit_lines=emit_lines,
                    trace_mode=trace_mode,
                    stats=stats,
                )
            )
            lines.append("")
        lines.append("} // namespace recomp::gen")
        lines.append("")

        chunk_text = "\n".join(lines)
        if "recomp::x87::" in chunk_text:
            chunk_text = chunk_text.replace(
                '#include "recomp_trace.hpp"\n',
                '#include "recomp_trace.hpp"\n#include "recomp_x87.hpp"\n',
                1,
            )

        chunk_path = os.path.join(out_dir, chunk_name)
        if _write_if_changed(chunk_path, chunk_text):
            written_chunks += 1
        chunk_files.append(chunk_path)

    # Prune stale chunk_*.cpp files from previous runs if chunk topology shrank
    active_chunk_names = {os.path.basename(p) for p in chunk_files}
    for existing_name in os.listdir(out_dir):
        if existing_name.startswith("chunk_") and existing_name.endswith(".cpp") and existing_name not in active_chunk_names:
            try:
                os.remove(os.path.join(out_dir, existing_name))
            except OSError:
                pass

    # Emit dispatch_table.cpp
    all_fn_rvas.sort()
    disp_lines = [
        '#include "recomp_decls.hpp"',
        '#include "module_manager.hpp"',
        "#include <algorithm>",
        "#include <cstdint>",
        "",
        "uintptr_t g_this_mod_base = 0;",
        "",
        "namespace {",
        "struct RvaEntry { uint32_t rva; recomp::RecompFn fn; };",
        "constexpr RvaEntry kDispatchTable[] = {",
    ]
    for rva in all_fn_rvas:
        disp_lines.append(f"    {{0x{rva:08x}u, &recomp::gen::f_{rva:08x}}},")
    disp_lines.extend([
        "};",
        "",
        "recomp::RecompFn lookup_rva_impl(uint32_t rva) noexcept {",
        "    const auto* beg = kDispatchTable;",
        "    const auto* end = kDispatchTable + (sizeof(kDispatchTable) / sizeof(kDispatchTable[0]));",
        "    const auto* it = std::lower_bound(beg, end, rva,",
        "        [](const RvaEntry& e, uint32_t target) { return e.rva < target; });",
        "    return (it != end && it->rva == rva) ? it->fn : nullptr;",
        "}",
        "",
        "const recomp::ldr::RecompModuleDesc kModuleDesc = {",
        "    1u,",
        "    &lookup_rva_impl,",
        "    &g_this_mod_base,",
        "};",
        "} // namespace",
        "",
        'extern "C" __attribute__((visibility("default"))) const recomp::ldr::RecompModuleDesc* recomp_get_module_desc() noexcept {',
        "    return &kModuleDesc;",
        "}",
        "",
    ])

    disp_path = os.path.join(out_dir, "dispatch_table.cpp")
    _write_if_changed(disp_path, "\n".join(disp_lines))

    if cmake_manifest_path:
        norm_chunks = [p.replace("\\", "/") for p in chunk_files]
        cm_lines = ["set(RECOMP_CHUNK_SRCS"] + [f'    "{p}"' for p in norm_chunks] + [")", ""]
        _write_if_changed(cmake_manifest_path, "\n".join(cm_lines))

    report = {
        "input": pe_name,
        "opt_promote": "on" if opt_promote else "off",
        "emitted_functions": len(all_fn_rvas),
        "plain_zero_try_functions": plain_count,
        "ehandler_anchored_functions": ehandler_count,
        "leaf_functions_promoted": leaf_promoted_count,
        "emitted_landing_pads": total_emitted_landing_pads,
        "probed_try_memory_ops": total_try_mem_ops,
        "lifted_insns": stats["lifted_insns"],
        "unsupported_insns": stats["unsupported_insns"],
        "unsupported_mnems": sorted(stats["unsupported_mnems"]),
        "peepholes": {
            "punpck_zero": stats["peephole_punpck_zero"],
            "pshufb_clean_mask": stats["peephole_pshufb_clean"],
            "pshufb_rev32": stats["peephole_pshufb_rev32"],
            "imm_shift": stats["peephole_imm_shift"],
        },
        "chunk_count": len(chunk_files),
        "chunks_written_this_run": written_chunks,
        "dispatch_table": os.path.basename(disp_path),
    }
    _write_if_changed(os.path.join(out_dir, "eh_anchors_report.json"), json.dumps(report, indent=2) + "\n")
    return report


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")

    ap = argparse.ArgumentParser(description="SAI2-Native x64 PE32+ offline lifter (P1 EH + P2B ARM64/NEON codegen)")
    ap.add_argument("--input", required=True, help="Input x64 PE32+ (.exe or .dll)")
    ap.add_argument("--out-dir", default="", help="Output directory for generated C++ chunks")
    ap.add_argument("--emit-trace-hooks", choices=["off", "bb", "insn"], default="off")
    ap.add_argument("--opt-promote", choices=["off", "on"], default="on")
    ap.add_argument("--emit-line-directives", action="store_true")
    ap.add_argument("--emit-cmake-manifest", default="")
    ap.add_argument("--metadata", default="", help="Optional companion JSON metadata from controlled LLVM Wine build")
    ap.add_argument("--chunk-max-funcs", type=int, default=200, help="Max functions per generated C++ chunk (Appendix J.2.1)")
    ap.add_argument("--max-functions", type=int, default=0, help="Optional cap on emitted functions for smoke tests")
    ap.add_argument("--inspect-only", action="store_true", help="Inspect PE32+ headers/imports/.pdata/.xdata and exit")
    args = ap.parse_args()

    info = inspect_pe32plus(args.input)
    companion_meta = None
    if args.metadata:
        info["companion_metadata_exists"] = os.path.exists(args.metadata)
        if os.path.exists(args.metadata):
            with open(args.metadata, "r", encoding="utf-8") as mfp:
                companion_meta = json.load(mfp)

    if args.inspect_only:
        pub = {k: v for k, v in info.items() if not k.startswith("_") and not k.endswith("_int")}
        print(json.dumps(pub, indent=2, ensure_ascii=False))
        return 0

    if not args.out_dir:
        ap.error("--out-dir is required unless --inspect-only is specified")

    report = emit_recompiled_module(
        info=info,
        out_dir=args.out_dir,
        emit_lines=args.emit_line_directives,
        trace_mode=args.emit_trace_hooks,
        cmake_manifest_path=args.emit_cmake_manifest,
        opt_promote=(args.opt_promote == "on"),
        max_functions=args.max_functions,
        companion_meta=companion_meta,
        chunk_max_funcs=args.chunk_max_funcs,
    )
    print(json.dumps(report, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
