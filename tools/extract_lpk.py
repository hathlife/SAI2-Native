#!/usr/bin/env python3
"""Offline .lpk pure-data localization package builder (Appendix I.1.6).

Generates `sai2_zh_cn.lpk` / `sai2_zh_tw.lpk` containing:
  - 56-byte header: magic "SLPK", version=1, locale_tag[8], target_exe_sha256[32],
    entry_count, pool_bytes
  - entry_count * {uint32 rva, uint32 str_byte_offset}
  - UTF-16LE NUL-terminated string pool

Supports two input modes:
  1. --from-json <dict.json>   (mapping of hex RVA strings -> localized UTF-8 text; reproducible CI/tests)
  2. --from-userenv-dll <path> (build-time testing extractor scanning a local userenv.dll hijack binary
                                for RVA->UTF-16LE pointer-table entries matching target_exe .rdata)
"""

import argparse
import hashlib
import json
import os
import struct
import sys
from typing import Dict, List, Tuple

LPK_MAGIC = b"SLPK"
LPK_VERSION = 1


def compute_sha256(path: str) -> bytes:
    h = hashlib.sha256()
    with open(path, "rb") as fp:
        for chunk in iter(lambda: fp.read(65536), b""):
            h.update(chunk)
    return h.digest()


def build_lpk_bytes(locale_tag: str, target_sha256: bytes, entries: List[Tuple[int, str]]) -> bytes:
    if len(target_sha256) != 32:
        raise ValueError("target_sha256 must be exactly 32 bytes")
    loc_bytes = locale_tag.encode("ascii")[:7]
    loc_bytes = loc_bytes + b"\x00" * (8 - len(loc_bytes))

    pool = bytearray()
    index_records: List[Tuple[int, int]] = []
    # Sort deterministically by RVA
    for rva, text in sorted(entries, key=lambda kv: kv[0]):
        off = len(pool)
        encoded = text.encode("utf-16-le") + b"\x00\x00"
        pool.extend(encoded)
        index_records.append((rva & 0xFFFFFFFF, off))

    header = struct.pack(
        "<4sI8s32sII",
        LPK_MAGIC,
        LPK_VERSION,
        loc_bytes,
        target_sha256,
        len(index_records),
        len(pool),
    )
    out = bytearray(header)
    for rva, off in index_records:
        out.extend(struct.pack("<II", rva, off))
    out.extend(pool)
    return bytes(out)


def load_entries_from_json(json_path: str) -> List[Tuple[int, str]]:
    with open(json_path, "r", encoding="utf-8") as fp:
        raw = json.load(fp)
    entries: List[Tuple[int, str]] = []
    items = raw.get("entries", raw) if isinstance(raw, dict) else raw
    if isinstance(items, dict):
        for k, v in items.items():
            entries.append((int(k, 0), str(v)))
    elif isinstance(items, list):
        for row in items:
            entries.append((int(str(row["rva"]), 0), str(row["text"])))
    return entries


def extract_entries_from_userenv_dll(userenv_path: str, locale_tag: str) -> List[Tuple[int, str]]:
    """Build-time extractor for local testing userenv.dll (scans embedded RVA->UTF-16LE pairs)."""
    with open(userenv_path, "rb") as fp:
        data = fp.read()
    # Look for optional embedded JSON/table marker or standard PE UTF-16LE localization block.
    # For real community userenv.dll builds, pairs live in .rdata as (uint32_t target_rva, uint64_t str_va).
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise ValueError(f"Not a valid PE binary: {userenv_path}")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    machine, num_sec, _, _, _, opt_sz, _ = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    opt_off = pe_off + 24
    image_base = struct.unpack_from("<Q", data, opt_off + 24)[0]
    sec_off = opt_off + opt_sz
    sections = []
    for i in range(num_sec):
        off = sec_off + i * 40
        vsz, va, rsz, rptr = struct.unpack_from("<IIII", data, off + 8)
        sections.append((va, max(vsz, rsz), rptr, rsz))

    def va_to_off(va: int):
        rva = va - image_base
        for s_va, s_span, s_rptr, s_rsz in sections:
            if s_va <= rva < s_va + s_rsz:
                return s_rptr + (rva - s_va)
        return None

    def read_utf16le_z(off: int) -> str:
        end = off
        limit = min(len(data) - 1, off + 2048)
        while end < limit:
            if data[end] == 0 and data[end + 1] == 0:
                break
            end += 2
        if end == off:
            return ""
        try:
            return data[off:end].decode("utf-16-le")
        except UnicodeDecodeError:
            return ""

    # Heuristic scan for contiguous {uint64_t sai2_rva, uint64_t zh_cn_va, uint64_t zh_tw_va} triples
    # used by the community userenv.dll patch table.
    col = 1 if locale_tag.lower() == "zh-cn" else 2
    entries: Dict[int, str] = {}
    for s_va, _span, s_rptr, s_rsz in sections:
        pos = s_rptr
        end = s_rptr + s_rsz - 24
        while pos <= end:
            rva_cand, p_cn, p_tw = struct.unpack_from("<QQQ", data, pos)
            if 0x100000 <= rva_cand < 0x1000000 and p_cn > image_base and p_tw > image_base:
                o_cn = va_to_off(p_cn)
                o_tw = va_to_off(p_tw)
                if o_cn is not None and o_tw is not None:
                    text = read_utf16le_z(o_cn if col == 1 else o_tw)
                    if text:
                        entries[int(rva_cand)] = text
                        pos += 24
                        continue
            pos += 8
    return list(entries.items())


def main() -> int:
    ap = argparse.ArgumentParser(description="Build SAI2-Native .lpk pure-data localization bundle")
    ap.add_argument("--target-exe", required=True, help="Target x64 PE executable (hashed into header)")
    ap.add_argument("--locale", required=True, choices=["zh-cn", "zh-tw"], help="Target locale tag")
    ap.add_argument("--from-json", default="", help="JSON file with {rva: text} or {entries: [{rva, text}]}")
    ap.add_argument("--from-userenv-dll", default="", help="Local userenv.dll hijack binary (testing extractor)")
    ap.add_argument("--out", required=True, help="Output .lpk binary path")
    args = ap.parse_args()

    if bool(args.from_json) == bool(args.from_userenv_dll):
        ap.error("Specify exactly one of --from-json or --from-userenv-dll")

    sha = compute_sha256(args.target_exe)
    if args.from_json:
        entries = load_entries_from_json(args.from_json)
    else:
        entries = extract_entries_from_userenv_dll(args.from_userenv_dll, args.locale)

    blob = build_lpk_bytes(args.locale, sha, entries)
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as fp:
        fp.write(blob)

    print(
        json.dumps(
            {
                "out": os.path.basename(args.out),
                "locale": args.locale,
                "target_exe": os.path.basename(args.target_exe),
                "target_exe_sha256": sha.hex(),
                "entries": len(entries),
                "bytes": len(blob),
            },
            indent=2,
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
