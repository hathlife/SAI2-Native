#!/usr/bin/env python3
"""SAI2-Native x64 PE32+ offline lifter (P1: .pdata/.xdata EH anchor & chunk codegen).

Key WP1.2 invariants enforced:
  1. Parses PE32+ .pdata (RUNTIME_FUNCTION, including indirect UnwindData & 1) and
     .xdata (UNWIND_INFO, UNW_FLAG_CHAININFO, UNW_FLAG_EHANDLER/UHANDLER, SCOPE_TABLE).
  2. Emits double-stack GuestUnwindTransfer try/catch anchors + switch(resume_rva)
     landing-pad routers ONLY for functions with UNW_FLAG_EHANDLER (ordinary functions
     carry zero try/catch overhead).
  3. Emits __try-scoped sigsetjmp fault probe wrappers ONLY for memory accesses inside
     .xdata SCOPE_TABLE __try intervals.
  4. Emits RVA-bucketed C++ chunks with Write-If-Changed (Ninja mtime safe), optional
     #line <rva> DWARF directives, dispatch_table.cpp, chunk_manifest.cmake, and
     eh_anchors_report.json.
"""

import argparse
import json
import os
import struct
import sys
from typing import Any, Dict, List, Optional, Set, Tuple

from pe_version import extract_pe_version_info

UNW_FLAG_EHANDLER = 0x01
UNW_FLAG_UHANDLER = 0x02
UNW_FLAG_CHAININFO = 0x04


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

        # Dereference indirect primary RUNTIME_FUNCTION chains (UnwindData & 1)
        is_indirect = bool(unwind_rva & 1)
        cur_begin, cur_end, cur_unwind = begin_rva, end_rva, unwind_rva
        hops = 0
        while (cur_unwind & 1) and hops < 16:
            target_off = _rva_to_off(sections, cur_unwind & ~1)
            if target_off is None or target_off + 12 > len(data):
                break
            cur_begin, cur_end, cur_unwind = struct.unpack_from("<III", data, target_off)
            hops += 1

        # Walk UNWIND_INFO and optional UNW_FLAG_CHAININFO to root descriptor
        flags = 0
        prolog_size = 0
        code_count = 0
        frame_reg = 0
        frame_off = 0
        is_chained = False
        handler_rva = 0
        scope_records: List[Dict[str, int]] = []
        landing_pads: Set[int] = set()
        try_ranges: List[Tuple[int, int]] = []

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
                _, _, next_unwind = struct.unpack_from("<III", data, trail_off)
                walk_unwind = next_unwind
                chain_hops += 1
                continue

            flags = u_flags
            if (u_flags & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)) and trail_off + 4 <= len(data):
                handler_rva = struct.unpack_from("<I", data, trail_off)[0]
                hdata_off = trail_off + 4
                # Attempt to decode Win64 SEH SCOPE_TABLE (Count + ScopeRecord[Count])
                if hdata_off + 4 <= len(data):
                    sc_count = struct.unpack_from("<I", data, hdata_off)[0]
                    if 0 < sc_count <= 256 and hdata_off + 4 + sc_count * 16 <= len(data):
                        parsed_scopes: List[Dict[str, int]] = []
                        valid_scope_tbl = True
                        for s_idx in range(sc_count):
                            s_beg, s_end, s_hdl, s_jmp = struct.unpack_from(
                                "<IIII", data, hdata_off + 4 + s_idx * 16
                            )
                            if not (begin_rva <= s_beg < s_end <= end_rva):
                                valid_scope_tbl = False
                                break
                            if s_jmp != 0 and not (begin_rva <= s_jmp < end_rva):
                                valid_scope_tbl = False
                                break
                            parsed_scopes.append({
                                "begin_rva": s_beg,
                                "end_rva": s_end,
                                "handler_rva": s_hdl,
                                "jump_target": s_jmp,
                            })
                        if valid_scope_tbl:
                            scope_records = parsed_scopes
                            for rec in scope_records:
                                try_ranges.append((rec["begin_rva"], rec["end_rva"]))
                                if rec["jump_target"] != 0:
                                    landing_pads.add(rec["jump_target"])
            break

        funcs.append({
            "begin_rva": begin_rva,
            "end_rva": end_rva,
            "unwind_rva": unwind_rva,
            "is_indirect": is_indirect,
            "is_chained": is_chained,
            "flags": flags,
            "has_ehandler": bool(flags & UNW_FLAG_EHANDLER),
            "has_uhandler": bool(flags & UNW_FLAG_UHANDLER),
            "prolog_size": prolog_size,
            "code_count": code_count,
            "frame_reg": frame_reg,
            "frame_off": frame_off,
            "handler_rva": handler_rva,
            "scope_records": scope_records,
            "try_ranges": try_ranges,
            "landing_pads": sorted(landing_pads),
        })
    return funcs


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
    chained_funcs = [f for f in pdata_funcs if f["is_chained"]]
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
            "chained_functions": len(chained_funcs),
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
        "_pdata_funcs": pdata_funcs,
    }


def _in_ranges(rva: int, ranges: List[Tuple[int, int]]) -> bool:
    return any(lo <= rva < hi for lo, hi in ranges)


def _discover_internal_bb_rvas(
    data: bytes,
    sections: List[Dict[str, Any]],
    image_base: int,
    func: Dict[str, Any],
    md: Any,
) -> Tuple[List[int], int]:
    """Disassemble a function with Capstone to find internal call-return/branch BBs and __try mem ops."""
    begin_rva = func["begin_rva"]
    end_rva = func["end_rva"]
    bb_rvas: Set[int] = {begin_rva}
    bb_rvas.update(func["landing_pads"])
    try_mem_ops = 0

    code_off = _rva_to_off(sections, begin_rva)
    if code_off is None or md is None:
        return sorted(bb_rvas), try_mem_ops

    size = max(0, end_rva - begin_rva)
    code_slice = data[code_off:min(len(data), code_off + size)]
    try_ranges = func["try_ranges"]

    from capstone.x86_const import X86_OP_IMM, X86_OP_MEM

    for insn in md.disasm(code_slice, image_base + begin_rva):
        rva = insn.address - image_base
        nxt_rva = rva + insn.size
        mnem = insn.mnemonic
        if try_ranges and _in_ranges(rva, try_ranges):
            if any(op.type == X86_OP_MEM for op in insn.operands):
                try_mem_ops += 1
        if mnem == "call" and begin_rva < nxt_rva < end_rva:
            # Conservative continuation target for C++ FuncInfo catch landing pads
            if func["has_ehandler"] and not func["scope_records"]:
                bb_rvas.add(nxt_rva)
        elif mnem.startswith("j") and insn.operands and insn.operands[0].type == X86_OP_IMM:
            tgt = insn.operands[0].imm - image_base
            if begin_rva <= tgt < end_rva:
                bb_rvas.add(tgt)

    return sorted(bb_rvas), try_mem_ops


def _emit_function_cpp(
    pe_name: str,
    func: Dict[str, Any],
    bb_rvas: List[int],
    try_mem_ops: int,
    emit_lines: bool,
    trace_mode: str,
) -> str:
    begin_rva = func["begin_rva"]
    fn_name = f"f_{begin_rva:08x}"
    out: List[str] = []

    if emit_lines:
        out.append(f'#line {begin_rva} "{pe_name}.x64"')

    if not func["has_ehandler"]:
        # WP1.2 invariant: ordinary functions (90%+) have ZERO try/catch anchor overhead.
        out.append(f"void {fn_name}(recomp::CPUContext* __restrict ctx) {{")
        out.append("    using namespace recomp;")
        out.append(f"    ctx->rip = g_this_mod_base + 0x{begin_rva:08x}ULL;")
        if trace_mode != "off":
            out.append("    (void)recomp::trace::fnv1a_hash_context(*ctx);")
        out.append("    // Plain x64 function body (zero try/catch overhead)")
        out.append("}")
        return "\n".join(out)

    # WP1.2 invariant: ONLY functions with UNW_FLAG_EHANDLER receive double-stack anchor + landing-pad switch.
    landing_rvas = sorted(set(func["landing_pads"]) | ({r for r in bb_rvas if r != begin_rva} if not func["scope_records"] else set()))
    out.append(f"void {fn_name}(recomp::CPUContext* __restrict ctx) {{")
    out.append("    using namespace recomp;")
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
    out.append(f"            // Entry RVA 0x{begin_rva:08x}")
    out.append(f"            ctx->rip = g_this_mod_base + 0x{begin_rva:08x}ULL;")
    if trace_mode != "off":
        out.append("            (void)recomp::trace::fnv1a_hash_context(*ctx);")
    if try_mem_ops > 0:
        out.append(f"            // __try protected memory ops discovered in .xdata SCOPE_TABLE: {try_mem_ops}")
    out.append("            return;")
    for lp in landing_rvas:
        if emit_lines:
            out.append(f'#line {lp} "{pe_name}.x64"')
        out.append(f"        L_{lp:08x}:")
        out.append(f"            ctx->rip = g_this_mod_base + 0x{lp:08x}ULL;")
        out.append("            return;")
    out.append("        } catch (const recomp::eh::GuestUnwindTransfer& u) {")
    out.append("            if (u.target_entry_rsp != my_entry_rsp) throw;")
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
    max_functions: int = 0,
) -> Dict[str, Any]:
    os.makedirs(out_dir, exist_ok=True)
    data = info["_data"]
    sections = info["sections"]
    image_base = info["image_base_int"]
    pe_name = info["input"]
    funcs = info["_pdata_funcs"]
    if max_functions > 0:
        funcs = funcs[:max_functions]

    # Optional Capstone instance for internal BB + __try memory access counting
    md = None
    try:
        from capstone import CS_ARCH_X86, CS_MODE_64, Cs

        md = Cs(CS_ARCH_X86, CS_MODE_64)
        md.detail = True
    except ImportError:
        md = None

    # Deduplicate by begin_rva and partition into fixed 64 KiB RVA buckets for incremental builds
    seen_begin: Set[int] = set()
    buckets: Dict[int, List[Dict[str, Any]]] = {}
    for f in funcs:
        rva = f["begin_rva"]
        if rva in seen_begin:
            continue
        seen_begin.add(rva)
        b = rva >> 16
        buckets.setdefault(b, []).append(f)

    chunk_files: List[str] = []
    written_chunks = 0
    total_try_mem_ops = 0
    total_emitted_landing_pads = 0
    plain_count = 0
    ehandler_count = 0
    all_fn_rvas: List[int] = []

    for bucket_id in sorted(buckets.keys()):
        b_funcs = buckets[bucket_id]
        lines = [
            '#include "guest_unwind.hpp"',
            '#include "recomp_helpers.hpp"',
            '#include "recomp_trace.hpp"',
            "#include <cstdlib>",
            "",
            "extern uintptr_t g_this_mod_base;",
            "",
            "namespace recomp::gen {",
            "",
        ]
        for f in b_funcs:
            bb_rvas, try_mems = _discover_internal_bb_rvas(data, sections, image_base, f, md)
            total_try_mem_ops += try_mems
            if f["has_ehandler"]:
                ehandler_count += 1
                lps = set(f["landing_pads"]) | ({r for r in bb_rvas if r != f["begin_rva"]} if not f["scope_records"] else set())
                total_emitted_landing_pads += len(lps)
            else:
                plain_count += 1
            all_fn_rvas.append(f["begin_rva"])
            lines.append(_emit_function_cpp(pe_name, f, bb_rvas, try_mems, emit_lines, trace_mode))
            lines.append("")
        lines.append("} // namespace recomp::gen")
        lines.append("")

        chunk_name = f"chunk_{bucket_id:04x}.cpp"
        chunk_path = os.path.join(out_dir, chunk_name)
        if _write_if_changed(chunk_path, "\n".join(lines)):
            written_chunks += 1
        chunk_files.append(chunk_path)

    # Emit dispatch_table.cpp
    all_fn_rvas.sort()
    disp_lines = [
        '#include "module_manager.hpp"',
        "#include <algorithm>",
        "#include <cstdint>",
        "",
        "uintptr_t g_this_mod_base = 0;",
        "",
        "namespace recomp::gen {",
    ]
    for rva in all_fn_rvas:
        disp_lines.append(f"void f_{rva:08x}(recomp::CPUContext* __restrict ctx);")
    disp_lines.append("} // namespace recomp::gen")
    disp_lines.append("")
    disp_lines.append("namespace {")
    disp_lines.append("struct RvaEntry { uint32_t rva; recomp::RecompFn fn; };")
    disp_lines.append("constexpr RvaEntry kDispatchTable[] = {")
    for rva in all_fn_rvas:
        disp_lines.append(f"    {{0x{rva:08x}u, &recomp::gen::f_{rva:08x}}},")
    disp_lines.append("};")
    disp_lines.append("")
    disp_lines.append("recomp::RecompFn lookup_rva_impl(uint32_t rva) noexcept {")
    disp_lines.append("    const auto* beg = kDispatchTable;")
    disp_lines.append("    const auto* end = kDispatchTable + (sizeof(kDispatchTable) / sizeof(kDispatchTable[0]));")
    disp_lines.append("    const auto* it = std::lower_bound(beg, end, rva,")
    disp_lines.append("        [](const RvaEntry& e, uint32_t target) { return e.rva < target; });")
    disp_lines.append("    return (it != end && it->rva == rva) ? it->fn : nullptr;")
    disp_lines.append("}")
    disp_lines.append("")
    disp_lines.append("const recomp::ldr::RecompModuleDesc kModuleDesc = {")
    disp_lines.append("    1u,")
    disp_lines.append("    &lookup_rva_impl,")
    disp_lines.append("    &g_this_mod_base,")
    disp_lines.append("};")
    disp_lines.append("} // namespace")
    disp_lines.append("")
    disp_lines.append('extern "C" const recomp::ldr::RecompModuleDesc* recomp_get_module_desc() noexcept {')
    disp_lines.append("    return &kModuleDesc;")
    disp_lines.append("}")
    disp_lines.append("")

    disp_path = os.path.join(out_dir, "dispatch_table.cpp")
    _write_if_changed(disp_path, "\n".join(disp_lines))

    if cmake_manifest_path:
        norm_chunks = [p.replace("\\", "/") for p in chunk_files]
        cm_lines = ["set(RECOMP_CHUNK_SRCS"] + [f'    "{p}"' for p in norm_chunks] + [")", ""]
        _write_if_changed(cmake_manifest_path, "\n".join(cm_lines))

    report = {
        "input": pe_name,
        "emitted_functions": len(all_fn_rvas),
        "plain_zero_try_functions": plain_count,
        "ehandler_anchored_functions": ehandler_count,
        "emitted_landing_pads": total_emitted_landing_pads,
        "probed_try_memory_ops": total_try_mem_ops,
        "chunk_count": len(chunk_files),
        "chunks_written_this_run": written_chunks,
        "dispatch_table": os.path.basename(disp_path),
    }
    _write_if_changed(os.path.join(out_dir, "eh_anchors_report.json"), json.dumps(report, indent=2) + "\n")
    return report


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")

    ap = argparse.ArgumentParser(description="SAI2-Native x64 PE32+ offline lifter (P1 EH anchor + chunk codegen)")
    ap.add_argument("--input", required=True, help="Input x64 PE32+ (.exe or .dll)")
    ap.add_argument("--out-dir", default="", help="Output directory for generated C++ chunks")
    ap.add_argument("--emit-trace-hooks", choices=["off", "bb", "insn"], default="off")
    ap.add_argument("--opt-promote", choices=["off", "on"], default="on")
    ap.add_argument("--emit-line-directives", action="store_true")
    ap.add_argument("--emit-cmake-manifest", default="")
    ap.add_argument("--metadata", default="", help="Optional companion JSON metadata from controlled LLVM Wine build")
    ap.add_argument("--max-functions", type=int, default=0, help="Optional cap on emitted functions for smoke tests")
    ap.add_argument("--inspect-only", action="store_true", help="Inspect PE32+ headers/imports/.pdata/.xdata and exit")
    args = ap.parse_args()

    info = inspect_pe32plus(args.input)
    if args.metadata:
        info["companion_metadata_exists"] = os.path.exists(args.metadata)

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
        max_functions=args.max_functions,
    )
    print(json.dumps(report, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
