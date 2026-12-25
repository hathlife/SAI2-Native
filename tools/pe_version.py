#!/usr/bin/env python3
"""Zero-dependency PE32/PE32+ RT_VERSION (VS_VERSION_INFO) extractor & app manifest resolver.

Works with Python 3.10+ stdlib on Windows and Linux (no `pefile` required).
Extracts StringFileInfo.ProductVersion (e.g. "2026.12.06" from sai2.exe) with
graceful fallback to VS_FIXEDFILEINFO / app manifest defaults when the PE binary
is absent in clean CI checkouts.
"""

import argparse
import datetime
import json
import os
import re
import struct
import sys
from typing import Any, Dict, List, Optional, Tuple


def _align4(pos: int) -> int:
    return (pos + 3) & ~3


def _read_utf16z(buf: bytes, pos: int, limit: int) -> Tuple[str, int]:
    end = pos
    while end + 1 < limit:
        if buf[end] == 0 and buf[end + 1] == 0:
            return buf[pos:end].decode("utf-16le", errors="replace"), end + 2
        end += 2
    return buf[pos:limit].decode("utf-16le", errors="replace"), limit


def _parse_version_node(buf: bytes, pos: int, limit: int) -> Tuple[Optional[Tuple], int]:
    if pos + 6 > limit:
        return None, limit
    wlen, wvallen, wtype = struct.unpack_from("<HHH", buf, pos)
    if wlen < 6:
        return None, limit
    end = min(pos + wlen, limit)
    key, cur = _read_utf16z(buf, pos + 6, end)
    cur = _align4(cur)
    val_bytes = b""
    if wvallen > 0:
        vlen = (wvallen * 2) if wtype == 1 else wvallen
        val_end = min(cur + vlen, end)
        val_bytes = buf[cur:val_end]
        cur = _align4(val_end)
    children = []
    while cur + 6 <= end:
        child, nxt = _parse_version_node(buf, cur, end)
        if child is None or nxt <= cur:
            break
        children.append(child)
        cur = _align4(nxt)
    return (key, wtype, val_bytes, children), end


def _rva_to_offset(sections: List[Tuple[int, int, int, int]], rva: int) -> Optional[int]:
    for vaddr, vsize, raw_ptr, raw_size in sections:
        span = max(vsize, raw_size)
        if vaddr <= rva < vaddr + span:
            return raw_ptr + (rva - vaddr)
    return None


def extract_pe_version_info(pe_path: str) -> Dict[str, Any]:
    with open(pe_path, "rb") as fp:
        data = fp.read()

    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ValueError(f"Not a valid MZ/PE file: {pe_path}")

    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 > len(data) or data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise ValueError(f"Missing PE signature in: {pe_path}")

    machine, num_sec, timestamp, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic == 0x20B:
        is_pe64 = True
        dd_off = opt_off + 112
        num_dd = struct.unpack_from("<I", data, opt_off + 108)[0]
    elif magic == 0x10B:
        is_pe64 = False
        dd_off = opt_off + 96
        num_dd = struct.unpack_from("<I", data, opt_off + 92)[0]
    else:
        raise ValueError(f"Unsupported PE optional header magic 0x{magic:x} in {pe_path}")

    rsrc_rva, rsrc_size = (0, 0)
    if num_dd > 2 and dd_off + 24 <= len(data):
        rsrc_rva, rsrc_size = struct.unpack_from("<II", data, dd_off + 16)

    sec_off = opt_off + opt_size
    sections: List[Tuple[int, int, int, int]] = []
    for idx in range(num_sec):
        s = sec_off + idx * 40
        if s + 40 > len(data):
            break
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, s + 8)
        sections.append((vaddr, vsize, raw_ptr, raw_size))

    ts_utc = datetime.datetime.fromtimestamp(timestamp, datetime.timezone.utc).isoformat()
    result: Dict[str, Any] = {
        "file": os.path.basename(pe_path),
        "machine": f"0x{machine:04x}",
        "pe64": is_pe64,
        "timestamp": timestamp,
        "timestamp_utc": ts_utc,
        "has_rt_version": False,
        "fixed_file_version": "",
        "fixed_product_version": "",
        "string_tables": {},
        "product_version": "",
        "file_version": "",
        "product_name": "",
        "file_description": "",
        "company_name": "",
    }

    if rsrc_rva == 0 or rsrc_size == 0:
        return result

    rsrc_base = _rva_to_offset(sections, rsrc_rva)
    if rsrc_base is None:
        return result

    def read_dir_entries(dir_off: int) -> List[Tuple[int, int]]:
        if dir_off + 16 > len(data):
            return []
        _, _, _, _, n_named, n_id = struct.unpack_from("<IIHHHH", data, dir_off)
        out = []
        p = dir_off + 16
        for _ in range(n_named + n_id):
            if p + 8 > len(data):
                break
            out.append(struct.unpack_from("<II", data, p))
            p += 8
        return out

    version_blob: Optional[bytes] = None
    for t_id, t_sub in read_dir_entries(rsrc_base):
        if t_id == 16 and (t_sub & 0x80000000):  # RT_VERSION == 16
            for _n_id, n_sub in read_dir_entries(rsrc_base + (t_sub & 0x7FFFFFFF)):
                if n_sub & 0x80000000:
                    for _l_id, l_data in read_dir_entries(rsrc_base + (n_sub & 0x7FFFFFFF)):
                        if not (l_data & 0x80000000):
                            de_off = rsrc_base + l_data
                            if de_off + 16 <= len(data):
                                d_rva, d_size, _, _ = struct.unpack_from("<IIII", data, de_off)
                                d_off = _rva_to_offset(sections, d_rva)
                                if d_off is not None and d_off + d_size <= len(data):
                                    version_blob = data[d_off:d_off + d_size]
                                    break
                if version_blob is not None:
                    break
        if version_blob is not None:
            break

    if not version_blob:
        return result

    result["has_rt_version"] = True
    root, _ = _parse_version_node(version_blob, 0, len(version_blob))
    if not root:
        return result

    _rkey, _rtype, rval, rchildren = root
    if len(rval) >= 52 and struct.unpack_from("<I", rval, 0)[0] == 0xFEEF04BD:
        _, _, fv_ms, fv_ls, pv_ms, pv_ls = struct.unpack_from("<IIIIII", rval, 0)
        result["fixed_file_version"] = (
            f"{fv_ms >> 16}.{fv_ms & 0xFFFF}.{fv_ls >> 16}.{fv_ls & 0xFFFF}"
        )
        result["fixed_product_version"] = (
            f"{pv_ms >> 16}.{pv_ms & 0xFFFF}.{pv_ls >> 16}.{pv_ls & 0xFFFF}"
        )

    string_tables: Dict[str, Dict[str, str]] = {}
    for ckey, _ctype, _cval, cchildren in rchildren:
        if ckey == "StringFileInfo":
            for lang_key, _ltype, _lval, entries in cchildren:
                tbl: Dict[str, str] = {}
                for ek, _et, ev, _ in entries:
                    tbl[ek] = ev.decode("utf-16le", errors="replace").rstrip("\x00").strip()
                string_tables[lang_key] = tbl
    result["string_tables"] = string_tables

    # Prefer English (0409*) or Japanese (0411*), otherwise first non-empty table.
    preferred_keys = sorted(
        string_tables.keys(),
        key=lambda k: (0 if k.lower().startswith("0409") else 1 if k.lower().startswith("0411") else 2, k),
    )

    def pick_string(field: str) -> str:
        for k in preferred_keys:
            val = string_tables[k].get(field, "").strip()
            if val:
                return val
        return ""

    result["product_version"] = pick_string("ProductVersion") or result["fixed_product_version"]
    result["file_version"] = pick_string("FileVersion") or result["fixed_file_version"]
    result["product_name"] = pick_string("ProductName")
    result["file_description"] = pick_string("FileDescription")
    result["company_name"] = pick_string("CompanyName")
    return result


def derive_version_code(version_name: str, fallback: int = 1) -> int:
    """Convert a PE ProductVersion into a monotonic positive Android 32-bit versionCode."""
    text = (version_name or "").strip()
    # Date-based versions like "2026.12.06" or "2026-12-06" -> 20261206
    m_date = re.search(r"(\d{4})[.\-/](\d{1,2})[.\-/](\d{1,2})", text)
    if m_date:
        yyyy, mm, dd = int(m_date.group(1)), int(m_date.group(2)), int(m_date.group(3))
        if 1990 <= yyyy <= 2147 and 1 <= mm <= 12 and 1 <= dd <= 31:
            return yyyy * 10000 + mm * 100 + dd

    # Semver-like "M.m.p" -> M*10000 + m*100 + p
    m_sem = re.search(r"(\d+)[.,\s]+(\d+)(?:[.,\s]+(\d+))?", text)
    if m_sem:
        major = int(m_sem.group(1))
        minor = int(m_sem.group(2))
        patch = int(m_sem.group(3) or 0)
        code = major * 10000 + minor * 100 + patch
        if 0 < code < 2147483647:
            return code
    return max(1, int(fallback))


def normalize_short_commit(commit_sha: Optional[str]) -> str:
    """Normalize a 7..40 hex git commit hash to its 7-char lowercase prefix."""
    text = (commit_sha or "").strip()
    if re.fullmatch(r"[0-9a-fA-F]{7,40}", text):
        return text[:7].lower()
    return ""


def append_commit_suffix(version_name: str, commit_sha: Optional[str]) -> str:
    """Append -<7-char commit hash> to versionName once (idempotent)."""
    base = (version_name or "").strip()
    short_sha = normalize_short_commit(commit_sha)
    if not base or not short_sha:
        return base
    if re.search(r"-[0-9a-fA-F]{7,40}$", base):
        return base
    return f"{base}-{short_sha}"


def resolve_app_metadata(
    manifest_path: Optional[str],
    pe_path: Optional[str],
    commit_sha: Optional[str] = None,
) -> Dict[str, Any]:
    manifest: Dict[str, Any] = {}
    if manifest_path:
        with open(manifest_path, "r", encoding="utf-8") as fp:
            manifest = json.load(fp)

    android_cfg = manifest.get("android", {})
    app_id = android_cfg.get("applicationId", "")
    app_label = android_cfg.get("appLabel", manifest.get("displayName", manifest.get("appId", "")))
    ver_fallback = str(android_cfg.get("versionNameFallback", android_cfg.get("versionName", "dev")))
    code_fallback = int(android_cfg.get("versionCodeFallback", android_cfg.get("versionCode", 1)))
    ver_source_cfg = str(android_cfg.get("versionNameSource", "manifest"))

    resolved_ver = ver_fallback
    resolved_code = code_fallback
    resolved_source = "manifest_fallback"
    pe_info: Optional[Dict[str, Any]] = None

    if pe_path and os.path.isfile(pe_path):
        pe_info = extract_pe_version_info(pe_path)
        cand = ""
        if ver_source_cfg == "pe_file_version":
            cand = pe_info.get("file_version", "") or pe_info.get("product_version", "")
        else:
            cand = pe_info.get("product_version", "") or pe_info.get("file_version", "")
        if cand:
            resolved_ver = cand
            resolved_code = derive_version_code(cand, code_fallback)
            resolved_source = "pe_product_version"

    short_sha = normalize_short_commit(commit_sha)
    version_with_commit = append_commit_suffix(resolved_ver, short_sha)

    return {
        "appId": manifest.get("appId", ""),
        "targetType": manifest.get("targetType", ""),
        "applicationId": app_id,
        "appLabel": app_label,
        "versionName": version_with_commit,
        "baseVersionName": resolved_ver,
        "commitSha": short_sha,
        "versionCode": resolved_code,
        "versionSource": resolved_source,
        "peFile": os.path.basename(pe_path) if pe_path else "",
        "peVersionInfo": pe_info,
    }


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")

    ap = argparse.ArgumentParser(description="Extract PE RT_VERSION ProductVersion and resolve app manifest metadata")
    ap.add_argument("--pe", default="", help="Path to target PE32/PE32+ executable or DLL")
    ap.add_argument("--manifest", default="", help="Path to apps/<app>/manifest.json")
    ap.add_argument("--commit-sha", default="", help="Optional git commit SHA (7..40 hex) appended as -<7hex> suffix")
    ap.add_argument(
        "--field",
        default="",
        help="Optional single output field (e.g. versionName, versionCode, applicationId, appLabel)",
    )
    args = ap.parse_args()

    if not args.pe and not args.manifest:
        ap.error("Specify at least one of --pe or --manifest")

    if args.manifest:
        out = resolve_app_metadata(args.manifest, args.pe or None, args.commit_sha or None)
    else:
        pe_info = extract_pe_version_info(args.pe)
        ver = pe_info.get("product_version") or pe_info.get("file_version") or "dev"
        short_sha = normalize_short_commit(args.commit_sha or None)
        out = {
            "versionName": append_commit_suffix(ver, short_sha),
            "baseVersionName": ver,
            "commitSha": short_sha,
            "versionCode": derive_version_code(ver, 1),
            "versionSource": "pe_product_version" if pe_info.get("product_version") else "pe_fallback",
            "peVersionInfo": pe_info,
        }

    if args.field:
        val = out.get(args.field, "")
        print(val)
    else:
        print(json.dumps(out, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
