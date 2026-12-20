#!/usr/bin/env python3
"""Symbolize Android Tombstone & Dual-Stack Crash Reports (ARM64 PC -> x64 RVA / Wine C source).

WP4.5 (Appendix J.3.3) native Windows x64 / cross-platform symbolizer:
  - Decodes UTF-8 / CRLF Android Tombstone and SAI2-Native Dual-Stack Crash Report logs.
  - Invokes Windows NDK `llvm-symbolizer.exe` against archived unstripped `librecomp_*.so`.
  - Resolves `<module>.x64:<rva>` DWARF #line entries directly to exact x64 RVA + single x64 instruction
    disassembly (via Capstone + stdlib PE32+ parser; no mandatory `pefile` dependency).
  - Resolves Wine controlled-LLVM `<file>.c:<line>` DWARF #line entries + companion `.meta.json`
    to real Wine C function name, exact `.c:line`, and matching x64 RVA/instruction.
  - Optionally enriches symbols from `.pdb` files via `llvm-symbolizer` / `llvm-pdbutil` when present,
    and also disassembles `[GUEST] #NN module!0xRVA` frames captured by `crash_reporter.cpp`.
"""

import argparse
import glob
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from typing import Any, Dict, List, Optional, Tuple

try:
    from capstone import CS_ARCH_X86, CS_MODE_64, Cs
except ImportError:
    Cs = None

# Host ARM64 frame (Android Tombstone or SAI2-Native Dual-Stack Crash Report):
#   #00 pc 000000000048a12c /data/.../librecomp_sai2.so (f_0012a400+0x18c)
#   #00 pc 0000000000001234  ./librecomp_crash_carrier.so
HOST_FRAME_RE = re.compile(
    r"#(\d+)\s+pc\s+([0-9a-fA-F]+)\s+\S*?([/\\]?(librecomp_[a-zA-Z0-9_.-]+\.so|recomp_cli|p4_gfx_diag_tests))\b"
)

# Guest x64 frame from runtime Dual-Stack Crash Report:
#   [GUEST] #00 crash_carrier.exe!0x0000104c (va=0x... rsp=0x...)
GUEST_FRAME_RE = re.compile(r"\[GUEST\]\s+#(\d+)\s+([^\s!]+)!0x([0-9a-fA-F]+)")

# Recompiled function symbol name pattern: f_00001040 or recomp::gen::f_00001040(...)
RECOMP_FN_RE = re.compile(r"\bf_([0-9a-fA-F]{8})\b")


class LightPeImage:
    """Zero-dependency PE32+ reader for RVA -> file offset & single-instruction x64 disassembly."""

    def __init__(self, path: str):
        self.path = path
        with open(path, "rb") as fp:
            self.data = fp.read()
        if len(self.data) < 0x100 or self.data[:2] != b"MZ":
            raise ValueError(f"Not a PE image: {path}")
        pe_off = struct.unpack_from("<I", self.data, 0x3C)[0]
        if self.data[pe_off:pe_off + 4] != b"PE\x00\x00":
            raise ValueError(f"Invalid PE signature: {path}")
        num_sec = struct.unpack_from("<H", self.data, pe_off + 6)[0]
        opt_sz = struct.unpack_from("<H", self.data, pe_off + 20)[0]
        opt_off = pe_off + 24
        self.image_base = struct.unpack_from("<Q", self.data, opt_off + 24)[0]
        self.sections: List[Tuple[int, int, int, int]] = []
        sec_off = opt_off + opt_sz
        for i in range(num_sec):
            off = sec_off + i * 40
            vsz, va, rsz, rptr = struct.unpack_from("<IIII", self.data, off + 8)
            self.sections.append((va, max(vsz, rsz), rptr, rsz))

    def rva_to_offset(self, rva: int) -> Optional[int]:
        for va, span, rptr, rsz in self.sections:
            if va <= rva < va + span:
                delta = rva - va
                if delta < rsz:
                    return rptr + delta
        return None


def find_llvm_symbolizer(requested: str) -> str:
    if requested and os.path.exists(requested):
        return requested
    found = shutil.which(requested or "llvm-symbolizer")
    if found:
        return found
    for env_key in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT"):
        ndk = os.environ.get(env_key, "")
        if ndk:
            for cand in glob.glob(os.path.join(ndk, "toolchains", "llvm", "prebuilt", "*", "bin", "llvm-symbolizer*")):
                if os.path.isfile(cand):
                    return cand
    return requested or "llvm-symbolizer"


def query_dwarf_inline_stack(symbolizer_bin: str, unstripped_so: str, arm64_off_hex: str) -> List[Tuple[str, Optional[str], Optional[int], str]]:
    """Query full DWARF inlined stack via llvm-symbolizer -> list of (fn_name, x64_mod, x64_rva, raw_loc)."""
    cmd = [symbolizer_bin, "--output-style=GNU", "--inlines", "-e", unstripped_so, f"0x{arm64_off_hex}"]
    out = subprocess.check_output(cmd, text=True, encoding="utf-8", errors="replace", stderr=subprocess.DEVNULL)
    lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
    frames: List[Tuple[str, Optional[str], Optional[int], str]] = []
    for i in range(0, len(lines), 2):
        fn_name = lines[i]
        loc = lines[i + 1] if (i + 1) < len(lines) else "??:0"
        if ".x64:" in loc:
            left, line_str = loc.rsplit(":", 1)
            if line_str.isdigit():
                mod_name = os.path.basename(left.replace("\\", "/"))[:-4]
                frames.append((fn_name, mod_name, int(line_str), loc))
                continue
        frames.append((fn_name, None, None, loc))
    if not frames:
        frames.append(("??", None, None, "??:0"))
    return frames


def disasm_x64_rva(pe: Optional[LightPeImage], md: Any, rva: int) -> str:
    if pe is None:
        return "<pe not found>"
    if md is None:
        return "<install capstone for disasm>"
    off = pe.rva_to_offset(rva)
    if off is None or off >= len(pe.data):
        return "<rva out of section>"
    raw = pe.data[off:off + 15]
    insns = list(md.disasm(raw, pe.image_base + rva, count=1))
    if insns:
        return f"{insns[0].mnemonic} {insns[0].op_str}".strip()
    return "<disasm unavailable>"


def load_companion_metas(dirs: List[str]) -> Dict[str, Dict[str, Any]]:
    """Load all *.meta.json companion metadata files keyed by lowercase dll/stem."""
    metas: Dict[str, Dict[str, Any]] = {}
    for d in dirs:
        if not d or not os.path.isdir(d):
            continue
        for path in glob.glob(os.path.join(d, "*.meta.json")):
            try:
                with open(path, "r", encoding="utf-8") as fp:
                    m = json.load(fp)
                dll = str(m.get("dll", "")).lower()
                if dll:
                    metas[dll] = m
                    metas[os.path.splitext(dll)[0]] = m
            except Exception:
                pass
    return metas


def resolve_wine_meta(
    metas: Dict[str, Dict[str, Any]],
    so_name: str,
    fn_name: str,
    src_loc: str,
) -> Optional[Dict[str, Any]]:
    """Enrich Wine DWARF location with real C function name & x64 RVA from companion .meta.json."""
    stem = so_name.lower()
    if stem.startswith("librecomp_"):
        stem = stem[len("librecomp_"):]
    if stem.endswith(".so"):
        stem = stem[:-3]
    cand_keys = [stem]
    if stem.startswith("wine_"):
        cand_keys.append(stem[len("wine_"):])

    meta = None
    for k in cand_keys:
        if k in metas:
            meta = metas[k]
            break
    if meta is None:
        return None

    m_fn = RECOMP_FN_RE.search(fn_name)
    target_begin = int(m_fn.group(1), 16) if m_fn else None

    src_file = ""
    src_line = 0
    if ":" in src_loc:
        lf, ln_s = src_loc.rsplit(":", 1)
        src_file = os.path.basename(lf.replace("\\", "/"))
        if ln_s.isdigit():
            src_line = int(ln_s)

    best_fn = None
    for f in meta.get("functions", []):
        if target_begin is not None and f.get("begin_rva") == target_begin:
            best_fn = f
            break
    if best_fn is None and src_file and src_line > 0:
        for f in meta.get("functions", []):
            for rva_hex, pair in f.get("line_map", {}).items():
                if pair[0] == src_file and int(pair[1]) == src_line:
                    best_fn = f
                    break
            if best_fn:
                break
    if best_fn is None:
        return None

    matched_rva = None
    if src_file and src_line > 0:
        for rva_hex, pair in best_fn.get("line_map", {}).items():
            if pair[0] == src_file and int(pair[1]) == src_line:
                matched_rva = int(rva_hex, 16)
                break
    if matched_rva is None:
        matched_rva = best_fn.get("begin_rva")

    return {
        "dll": meta.get("dll", ""),
        "wine_tag": meta.get("wine_tag", ""),
        "wine_commit": meta.get("wine_commit", ""),
        "c_function": best_fn.get("name", ""),
        "source_file": src_file or best_fn.get("source_file", ""),
        "source_line": src_line or best_fn.get("source_line", 0),
        "x64_rva": matched_rva,
    }


def query_pdb_symbol(symbolizer_bin: str, pdb_path: str, image_base: int, rva: int) -> Optional[str]:
    if not pdb_path or not os.path.exists(pdb_path):
        return None
    try:
        out = subprocess.check_output(
            [symbolizer_bin, "--output-style=GNU", "-e", pdb_path, f"0x{image_base + rva:x}"],
            text=True,
            encoding="utf-8",
            errors="replace",
            stderr=subprocess.DEVNULL,
        )
        lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
        if lines and lines[0] != "??":
            return f"{lines[0]} ({lines[1]})" if len(lines) >= 2 else lines[0]
    except Exception:
        pass
    return None


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")

    ap = argparse.ArgumentParser(description="Symbolize Android ARM64 Tombstone & Dual-Stack Crash Reports")
    ap.add_argument("--log", required=True, help="Android Tombstone or Dual-Stack Crash Report text file")
    ap.add_argument("--sym-dir", required=True, help="Directory holding unstripped librecomp_*.so archives")
    ap.add_argument("--pe-dir", required=True, help="Directory holding original x64 PE (.exe/.dll) binaries")
    ap.add_argument("--meta-dir", default="", help="Optional directory holding Wine controlled-LLVM *.meta.json files")
    ap.add_argument("--pdb-dir", default="", help="Optional directory holding matching .pdb files")
    ap.add_argument("--llvm-symbolizer", default="llvm-symbolizer", help="Path to llvm-symbolizer(.exe)")
    ap.add_argument("--json-out", default="", help="Optional path to write structured JSON symbolization result")
    args = ap.parse_args()

    symbolizer_bin = find_llvm_symbolizer(args.llvm_symbolizer)
    md = Cs(CS_ARCH_X86, CS_MODE_64) if Cs is not None else None
    pe_cache: Dict[str, Optional[LightPeImage]] = {}
    metas = load_companion_metas([args.meta_dir, args.pe_dir, args.sym_dir])

    def get_pe(mod_name: str) -> Optional[LightPeImage]:
        key = mod_name.lower()
        if key in pe_cache:
            return pe_cache[key]
        for cand in (os.path.join(args.pe_dir, mod_name), os.path.join(args.pe_dir, key)):
            if os.path.exists(cand):
                try:
                    pe_cache[key] = LightPeImage(cand)
                    return pe_cache[key]
                except Exception:
                    pass
        pe_cache[key] = None
        return None

    results: List[Dict[str, Any]] = []
    with open(args.log, "r", encoding="utf-8", errors="replace", newline=None) as fp:
        for raw_line in fp:
            line = raw_line.strip()
            if not line:
                continue

            gm = GUEST_FRAME_RE.search(line)
            if gm:
                frame_no = int(gm.group(1))
                g_mod = gm.group(2)
                g_rva = int(gm.group(3), 16)
                pe = get_pe(g_mod)
                asm = disasm_x64_rva(pe, md, g_rva)
                pdb_sym = None
                if args.pdb_dir and pe is not None:
                    pdb_cand = os.path.join(args.pdb_dir, os.path.splitext(g_mod)[0] + ".pdb")
                    pdb_sym = query_pdb_symbol(symbolizer_bin, pdb_cand, pe.image_base, g_rva)
                pdb_tag = f" [PDB: {pdb_sym}]" if pdb_sym else ""
                print(f"[GUEST] #{frame_no:02d} {g_mod}!0x{g_rva:08x} ({asm:<34}){pdb_tag}")
                results.append(
                    {
                        "kind": "guest_frame",
                        "frame": frame_no,
                        "module": g_mod,
                        "x64_rva": f"0x{g_rva:08x}",
                        "x64_insn": asm,
                        "pdb_symbol": pdb_sym,
                    }
                )
                continue

            hm = HOST_FRAME_RE.search(line)
            if not hm:
                continue
            frame_no = int(hm.group(1))
            arm64_off = hm.group(2)
            so_name = os.path.basename(hm.group(3).replace("\\", "/"))
            so_path = os.path.join(args.sym_dir, so_name)
            if not os.path.exists(so_path):
                print(f"[MISS ] #{frame_no:02d} {so_name}+0x{arm64_off} (unstripped binary not found)")
                results.append({"kind": "miss", "frame": frame_no, "so": so_name, "arm64_offset": f"0x{arm64_off}"})
                continue

            inline_stack = query_dwarf_inline_stack(symbolizer_bin, so_path, arm64_off)
            x64_frames = [fr for fr in inline_stack if fr[2] is not None and fr[1]]
            if x64_frames:
                for sub_idx, (fn_name, x64_mod, x64_rva, _raw_loc) in enumerate(x64_frames):
                    pe = get_pe(x64_mod)
                    asm = disasm_x64_rva(pe, md, x64_rva)
                    pdb_sym = None
                    if args.pdb_dir and pe is not None:
                        pdb_cand = os.path.join(args.pdb_dir, os.path.splitext(x64_mod)[0] + ".pdb")
                        pdb_sym = query_pdb_symbol(symbolizer_bin, pdb_cand, pe.image_base, x64_rva)
                    pdb_tag = f" [PDB: {pdb_sym}]" if pdb_sym else ""
                    inl_tag = f" [inlined#{sub_idx}]" if len(x64_frames) > 1 else ""
                    print(
                        f"[X64  ] #{frame_no:02d} {x64_mod}!0x{x64_rva:08x} ({asm:<34}) <- "
                        f"{so_name}+0x{arm64_off} ({fn_name}){inl_tag}{pdb_tag}"
                    )
                    results.append(
                        {
                            "kind": "x64_dwarf",
                            "frame": frame_no,
                            "inline_depth": sub_idx,
                            "module": x64_mod,
                            "x64_rva": f"0x{x64_rva:08x}",
                            "x64_insn": asm,
                            "so": so_name,
                            "arm64_offset": f"0x{arm64_off}",
                            "host_fn": fn_name,
                            "pdb_symbol": pdb_sym,
                        }
                    )
                continue

            # For Wine controlled-LLVM modules, scan past inlined recomp_helpers.hpp/neon frames
            # to find the first Wine C source frame in the DWARF inline stack.
            wine_matched = False
            for fn_name, _xm, _xr, raw_loc in inline_stack:
                if raw_loc.endswith(".hpp") or "recomp_helpers.hpp" in raw_loc or "recomp_neon_fixed.hpp" in raw_loc:
                    continue
                wine_info = resolve_wine_meta(metas, so_name, fn_name, raw_loc)
                if wine_info:
                    w_dll = wine_info["dll"]
                    w_rva = wine_info["x64_rva"]
                    pe = get_pe(w_dll) if w_dll else None
                    asm = disasm_x64_rva(pe, md, w_rva) if (w_rva is not None) else ""
                    loc_str = f"{wine_info['source_file']}:{wine_info['source_line']}"
                    c_fn = wine_info["c_function"] or fn_name
                    rva_str = f"0x{w_rva:08x}" if w_rva is not None else "n/a"
                    print(
                        f"[WINE ] #{frame_no:02d} {w_dll}!{c_fn} @ {loc_str} [rva={rva_str} {asm}] <- "
                        f"{so_name}+0x{arm64_off}"
                    )
                    results.append(
                        {
                            "kind": "wine_source",
                            "frame": frame_no,
                            "dll": w_dll,
                            "c_function": c_fn,
                            "source_file": wine_info["source_file"],
                            "source_line": wine_info["source_line"],
                            "x64_rva": rva_str,
                            "x64_insn": asm,
                            "so": so_name,
                            "arm64_offset": f"0x{arm64_off}",
                        }
                    )
                    wine_matched = True
                    break
            if wine_matched:
                continue

            fn_name, _xm, _xr, raw_loc = inline_stack[0]
            loc_tag = f" @ {raw_loc}" if raw_loc and raw_loc != "??:0" else ""
            print(f"[SRC  ] #{frame_no:02d} {so_name}+0x{arm64_off} -> {fn_name}{loc_tag}")
            results.append(
                {
                    "kind": "host_source",
                    "frame": frame_no,
                    "so": so_name,
                    "arm64_offset": f"0x{arm64_off}",
                    "host_fn": fn_name,
                    "source_loc": raw_loc,
                }
            )

    if args.json_out:
        os.makedirs(os.path.dirname(os.path.abspath(args.json_out)), exist_ok=True)
        with open(args.json_out, "w", encoding="utf-8", newline="\n") as out_fp:
            json.dump({"symbolizer": os.path.basename(symbolizer_bin), "frames": results}, out_fp, indent=2)
            out_fp.write("\n")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
