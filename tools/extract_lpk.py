#!/usr/bin/env python3
"""Offline .lpk pure-data localization package builder (Appendix I.1.6).

Generates `sai2_zh_cn.lpk` / `sai2_zh_tw.lpk` containing:
  - 56-byte header: magic "SLPK", version=1, locale_tag[8], target_exe_sha256[32],
    entry_count, pool_bytes
  - entry_count * {uint32 rva, uint32 str_byte_offset}
  - UTF-16LE NUL-terminated string pool

Supports two input modes:
  1. --from-json <dict.json>   (mapping of hex RVA strings -> localized UTF-8 text; reproducible CI/tests)
  2. --from-userenv-dll <path> (build-time testing extractor reading the localization DLL's four
                                { uint64 target_pointer_slot_rva, uint64 translated_utf16_ptr }
                                tables and selecting the real zh-CN / zh-TW strings)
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


def extract_entries_from_userenv_dll(userenv_path: str, locale_tag: str,
                                     target_exe: str = "") -> List[Tuple[int, str]]:
    """Extract a real locale table from the installed SAI2 Hanzify userenv.dll.

    The localization DLL does not store UTF-16 strings inline in a direct
    target-RVA triples table. Its .rdata contains four duplicated pointer
    tables of 16-byte records::

        uint64 target_pointer_slot_rva
        uint64 translated_utf16_string_va      (image base 0x180000000)

    Each slot RVA identifies a QWORD string pointer inside the target EXE's
    .rdata. Every table has 1,908 entries: simplified Chinese (blocks 0 and 3),
    traditional Chinese (blocks 1 and 2). The LPK carries the selected locale's
    translated string, keyed by the target pointer-slot RVA.
    """
    with open(userenv_path, "rb") as fp:
        data = fp.read()
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise ValueError(f"Not a valid PE binary: {userenv_path}")

    def pe_layout(blob: bytes):
        pe_off = struct.unpack_from("<I", blob, 0x3C)[0]
        if blob[pe_off:pe_off + 4] != b"PE\0\0":
            raise ValueError("missing PE signature")
        machine, num_sec, _, _, _, opt_sz, _ = struct.unpack_from("<HHIIIHH", blob, pe_off + 4)
        if machine != 0x8664:
            raise ValueError(f"expected x64 PE, got machine 0x{machine:x}")
        opt_off = pe_off + 24
        magic = struct.unpack_from("<H", blob, opt_off)[0]
        if magic != 0x20B:
            raise ValueError(f"expected PE32+, got magic 0x{magic:x}")
        image_base = struct.unpack_from("<Q", blob, opt_off + 24)[0]
        size_of_image = struct.unpack_from("<I", blob, opt_off + 56)[0]
        sec_off = opt_off + opt_sz
        sections = []
        for i in range(num_sec):
            off = sec_off + i * 40
            name = blob[off:off + 8].rstrip(b"\0").decode("ascii", "replace")
            vsz, va, rsz, rptr = struct.unpack_from("<IIII", blob, off + 8)
            sections.append((name, va, vsz, rptr, rsz))
        return image_base, size_of_image, sections

    def va_to_off(blob: bytes, sections, va: int, image_base: int):
        rva = va - image_base
        for _name, s_va, _vsz, s_rptr, s_rsz in sections:
            if s_va <= rva < s_va + s_rsz and rva - s_va < s_rsz:
                return s_rptr + (rva - s_va)
        return None

    def read_utf16le_z(blob: bytes, off: int, max_bytes: int = 4096):
        if off is None or off < 0 or off + 2 > len(blob):
            return None
        end = off
        limit = min(len(blob) - 1, off + max_bytes)
        while end < limit and (blob[end] != 0 or blob[end + 1] != 0):
            end += 2
        if end >= limit or blob[end] != 0 or blob[end + 1] != 0 or end == off:
            return None
        try:
            return blob[off:end].decode("utf-16-le")
        except UnicodeDecodeError:
            return None

    _u_image, _u_size, u_sections = pe_layout(data)
    if not target_exe:
        raise ValueError("target executable is required to validate userenv pointer slots")
    with open(target_exe, "rb") as fp:
        target = fp.read()
    t_image, t_size, t_sections = pe_layout(target)

    records = []
    # The tables live in initialized non-executable sections. The 16-byte
    # records are 8-byte aligned; require a real target .rdata string pointer
    # and a plausible translated UTF-16 string to reject coincidental QWORDs.
    for sec_name, _s_va, _vsz, s_rptr, s_rsz in u_sections:
        if sec_name in (".text", ".pdata", ".reloc", ".rsrc"):
            continue
        for pos in range(s_rptr, s_rptr + s_rsz - 15, 8):
            rva, str_va = struct.unpack_from("<QQ", data, pos)
            if not (0x1000 <= rva < t_size):
                continue
            if not (0x180052000 <= str_va < 0x180000000 + 0x200000):
                continue
            # Slot RVAs are directly target RVAs, independent of image base.
            slot_off = va_to_off(target, t_sections, t_image + rva, t_image)
            if slot_off is None or slot_off + 8 > len(target):
                continue
            original_ptr = struct.unpack_from("<Q", target, slot_off)[0]
            original = read_utf16le_z(target, va_to_off(target, t_sections, original_ptr, t_image))
            if original is None:
                continue
            translated = read_utf16le_z(data, va_to_off(data, u_sections, str_va, _u_image))
            if translated is None:
                continue
            records.append((rva, translated))

    # Split on the first repeated target RVA: each table starts with the same
    # ordered slot list. Validate the observed duplicated layout rather than
    # silently emitting a mixed CN/TW dictionary.
    groups: List[List[Tuple[int, str]]] = []
    current: List[Tuple[int, str]] = []
    seen = set()
    for rva, text in records:
        if rva in seen:
            groups.append(current)
            current = []
            seen = set()
        current.append((rva, text))
        seen.add(rva)
    if current:
        groups.append(current)
    if len(groups) != 4 or not all(len(g) == 1908 for g in groups):
        raise ValueError(f"unexpected userenv table layout: {[len(g) for g in groups]} records")
    if groups[0] != groups[3] or groups[1] != groups[2]:
        raise ValueError("userenv duplicate locale tables do not match")
    return list(groups[0] if locale_tag.lower() == "zh-cn" else groups[1])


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
        entries = extract_entries_from_userenv_dll(args.from_userenv_dll, args.locale, args.target_exe)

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
