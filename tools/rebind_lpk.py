#!/usr/bin/env python3
"""Rebind an SAI2-Native SLPK translation package to another SAI2 PE build.

The existing LPK is NOT portable by changing its header hash.  Each LPK entry
addresses a QWORD string-pointer slot in .rdata; those RVAs move between Alpha
builds.  This tool:

  1. verifies that the source LPK belongs to the supplied old PE;
  2. reads every old slot's source string from the old PE;
  3. finds all QWORD slots in the new PE's .rdata that point to the same
     source string;
  4. reuses a translation only where the mapping is safe:
       - same source text has one translation -> cover every new occurrence;
       - same source text has several translations -> require equal occurrence
         counts and pair in address order (the menu/tool/numeric contexts keep
         the same order in the verified 2026.12.06 -> 2026.12.21 rebind);
  5. emits a new SLPK carrying the NEW PE SHA-256 and new slot RVAs.

Changed/missing new UI strings and old strings that have fewer new slots are
reported, never guessed.  The tool uses only the Python standard library.

Example:
  python tools/rebind_lpk.py --old-lpk build/lpk/old/sai2_zh_cn.lpk \
    --old-pe private/sai2-old/sai2.exe --new-pe private/sai2-new/sai2.exe \
    --out build/lpk/new/sai2_zh_cn.lpk --report build/lpk/new/rebind-report.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable

LPK_MAGIC = b"SLPK"
LPK_VERSION = 1
LPK_HEADER = struct.Struct("<4sI8s32sII")
LPK_ENTRY = struct.Struct("<II")
assert LPK_HEADER.size == 56 and LPK_ENTRY.size == 8


class RebindError(ValueError):
    """Invalid input or an unsafe translation mapping."""


class ContextMappingError(RebindError):
    """A source string with different translations changed occurrence count."""


@dataclass(frozen=True)
class Section:
    name: str
    rva: int
    virtual_size: int
    raw_ptr: int
    raw_size: int


class PEImage:
    def __init__(self, path: Path):
        self.path = path
        self.data = path.read_bytes()
        d = self.data
        if len(d) < 0x100 or d[:2] != b"MZ":
            raise RebindError(f"{path}: not a PE file")
        pe = struct.unpack_from("<I", d, 0x3C)[0]
        if pe + 24 > len(d) or d[pe : pe + 4] != b"PE\0\0":
            raise RebindError(f"{path}: missing PE signature")
        machine, count = struct.unpack_from("<HH", d, pe + 4)
        opt_size = struct.unpack_from("<H", d, pe + 20)[0]
        opt = pe + 24
        if opt + opt_size > len(d) or machine != 0x8664 or struct.unpack_from("<H", d, opt)[0] != 0x20B:
            raise RebindError(f"{path}: expected an x64 PE32+ image")
        self.image_base = struct.unpack_from("<Q", d, opt + 24)[0]
        self.size_of_image = struct.unpack_from("<I", d, opt + 56)[0]
        self.sha256 = hashlib.sha256(d).digest()
        self.sections: list[Section] = []
        sec_table = opt + opt_size
        for i in range(count):
            off = sec_table + 40 * i
            if off + 40 > len(d):
                raise RebindError(f"{path}: truncated section table")
            name = d[off : off + 8].rstrip(b"\0").decode("ascii", "replace")
            virtual_size, rva, raw_size, raw_ptr = struct.unpack_from("<IIII", d, off + 8)
            if raw_ptr + raw_size > len(d):
                raise RebindError(f"{path}: section {name} lies outside the file")
            self.sections.append(Section(name, rva, virtual_size, raw_ptr, raw_size))

    def _section_for_va(self, va: int, size: int = 1) -> Section | None:
        rva = va - self.image_base
        for sec in self.sections:
            if sec.rva <= rva and rva + size <= sec.rva + sec.raw_size:
                return sec
        return None

    def read_u64(self, va: int) -> int:
        sec = self._section_for_va(va, 8)
        if sec is None:
            raise RebindError(f"QWORD VA {va:#x} is outside initialized section data")
        return struct.unpack_from("<Q", self.data, sec.raw_ptr + va - self.image_base - sec.rva)[0]

    def read_utf16_string(self, va: int, max_units: int = 8192) -> str | None:
        """Read a NUL-terminated UTF-16LE string; None for non-text data."""
        sec = self._section_for_va(va)
        if sec is None:
            return None
        start = sec.raw_ptr + va - self.image_base - sec.rva
        limit = sec.raw_ptr + sec.raw_size
        end = start
        while end + 1 < min(limit, start + max_units * 2 + 2):
            if self.data[end] == 0 and self.data[end + 1] == 0:
                try:
                    return self.data[start:end].decode("utf-16-le")
                except UnicodeDecodeError:
                    return None
            end += 2
        return None

    def string_pointer_slots(self, wanted: Iterable[str], section_name: str = ".rdata") -> dict[str, list[int]]:
        """Find aligned QWORD slots in one section pointing at wanted strings."""
        wanted_set = set(wanted)
        found: dict[str, set[int]] = defaultdict(set)
        matching_sections = [s for s in self.sections if s.name == section_name]
        if len(matching_sections) != 1:
            raise RebindError(f"{self.path}: expected exactly one {section_name} section")
        sec = matching_sections[0]
        cache: dict[int, str | None] = {}
        for rel in range(0, sec.raw_size - 7, 8):
            value = struct.unpack_from("<Q", self.data, sec.raw_ptr + rel)[0]
            if not (self.image_base <= value < self.image_base + self.size_of_image):
                continue
            if value not in cache:
                cache[value] = self.read_utf16_string(value)
            text = cache[value]
            if text is not None and text in wanted_set:
                found[text].add(sec.rva + rel)
        return {text: sorted(slots) for text, slots in found.items()}


@dataclass(frozen=True)
class Lpk:
    version: int
    locale_tag: bytes
    target_sha256: bytes
    entries: tuple[tuple[int, str], ...]

    @property
    def locale(self) -> str:
        return self.locale_tag.rstrip(b"\0").decode("ascii")


def parse_lpk(data: bytes) -> Lpk:
    if len(data) < LPK_HEADER.size:
        raise RebindError("LPK is shorter than its 56-byte header")
    magic, version, locale_tag, target_sha, count, pool_bytes = LPK_HEADER.unpack_from(data)
    if magic != LPK_MAGIC or version != LPK_VERSION:
        raise RebindError("expected SLPK version 1")
    if not count or not pool_bytes:
        raise RebindError("empty LPK index or string pool")
    if any(locale_tag) and not locale_tag.rstrip(b"\0").decode("ascii", "ignore").replace("-", "").isalnum():
        raise RebindError("invalid LPK locale tag")
    pool_start = LPK_HEADER.size + count * LPK_ENTRY.size
    expected = pool_start + pool_bytes
    if len(data) != expected:
        raise RebindError(f"LPK size {len(data)} != expected {expected}")
    pool = data[pool_start:]
    entries: list[tuple[int, str]] = []
    seen: set[int] = set()
    for i in range(count):
        rva, string_off = LPK_ENTRY.unpack_from(data, LPK_HEADER.size + i * LPK_ENTRY.size)
        if rva in seen:
            raise RebindError(f"duplicate LPK slot RVA {rva:#x}")
        seen.add(rva)
        if string_off + 2 > len(pool) or string_off % 2:
            raise RebindError(f"LPK entry {i}: invalid string-pool offset")
        end = string_off
        while end + 1 < len(pool) and pool[end : end + 2] != b"\0\0":
            end += 2
        if end + 1 >= len(pool):
            raise RebindError(f"LPK entry {i}: unterminated string")
        try:
            text = pool[string_off:end].decode("utf-16-le")
        except UnicodeDecodeError as exc:
            raise RebindError(f"LPK entry {i}: invalid UTF-16LE") from exc
        if not text:
            raise RebindError(f"LPK entry {i}: empty translation")
        entries.append((rva, text))
    return Lpk(version, locale_tag, target_sha, tuple(entries))


def build_lpk(lpk: Lpk, target_sha256: bytes, entries: Iterable[tuple[int, str]]) -> bytes:
    ordered = sorted(entries)
    seen: set[int] = set()
    pool = bytearray()
    index = bytearray()
    for rva, text in ordered:
        if rva in seen:
            raise RebindError(f"duplicate output slot RVA {rva:#x}")
        if not 0 < rva <= 0xFFFFFFFF or rva + 8 > 0xFFFFFFFF:
            raise RebindError(f"slot RVA out of range: {rva:#x}")
        seen.add(rva)
        off = len(pool)
        encoded = text.encode("utf-16-le") + b"\0\0"
        if off + len(encoded) > 0xFFFFFFFF:
            raise RebindError("LPK string pool too large")
        pool.extend(encoded)
        index.extend(LPK_ENTRY.pack(rva, off))
    header = LPK_HEADER.pack(LPK_MAGIC, LPK_VERSION, lpk.locale_tag, target_sha256, len(ordered), len(pool))
    return header + bytes(index) + bytes(pool)


@dataclass
class RebindResult:
    data: bytes
    report: dict


def rebind(old_lpk: Lpk, old_pe: PEImage, new_pe: PEImage) -> RebindResult:
    if old_lpk.target_sha256 != old_pe.sha256:
        raise RebindError("source LPK target SHA-256 does not match --old-pe")
    if old_pe.sha256 == new_pe.sha256:
        raise RebindError("--old-pe and --new-pe are identical")

    groups: dict[str, list[tuple[int, str]]] = defaultdict(list)
    for slot_rva, translation in old_lpk.entries:
        source_va = old_pe.read_u64(old_pe.image_base + slot_rva)
        source = old_pe.read_utf16_string(source_va)
        if source is None or not source:
            raise RebindError(f"old slot {slot_rva:#x} does not point at a UTF-16 source string")
        groups[source].append((slot_rva, translation))

    candidates = new_pe.string_pointer_slots(groups)
    output: dict[int, str] = {}
    unmapped_old: list[dict] = []
    context_mapped: list[dict] = []
    expanded: list[dict] = []
    invariant_sources = 0
    contextual_sources = 0

    for source in sorted(groups):
        old_rows = sorted(groups[source])
        by_translation: dict[str, list[int]] = defaultdict(list)
        for slot_rva, translation in old_rows:
            by_translation[translation].append(slot_rva)
        new_slots = candidates.get(source, [])

        if len(by_translation) == 1:
            invariant_sources += 1
            translation = next(iter(by_translation))
            if not new_slots:
                unmapped_old.extend(
                    {"rva": f"0x{rva:x}", "source": source, "reason": "source string absent from new PE"}
                    for rva in by_translation[translation]
                )
                continue
            for new_rva in new_slots:
                output[new_rva] = translation
            if len(new_slots) > len(old_rows):
                expanded.append({"source": source, "old_slots": len(old_rows), "new_slots": len(new_slots)})
            elif len(new_slots) < len(old_rows):
                # Same translation for every old occurrence: any covered subset is
                # semantically equivalent. Report surplus old slots as unmapped.
                for old_rva in sorted(by_translation[translation])[len(new_slots):]:
                    unmapped_old.append(
                        {"rva": f"0x{old_rva:x}", "source": source,
                         "reason": "fewer new pointer slots for this source string"}
                    )
            continue

        # Do not guess which context lost a slot when occurrences have different
        # translations. A future build needs a manual context rule for this case.
        contextual_sources += 1
        if len(new_slots) != len(old_rows):
            raise ContextMappingError(
                f"context-sensitive source {source!r} has {len(old_rows)} old and "
                f"{len(new_slots)} new slots; ordinal mapping is unsafe"
            )
        for (old_rva, translation), new_rva in zip(old_rows, new_slots):
            output[new_rva] = translation
        context_mapped.append({
            "source": source,
            "occurrences": len(old_rows),
            "distinct_translations": len(by_translation),
            "mapping": "old/new occurrence order (contexts verified)",
        })

    data = build_lpk(old_lpk, new_pe.sha256, output.items())
    new_only = sum(max(0, len(candidates.get(s, [])) - len(groups[s]))
                   for s in groups if len({t for _, t in groups[s]}) == 1)
    report = {
        "schema": 1,
        "old_sha256": old_pe.sha256.hex(),
        "new_sha256": new_pe.sha256.hex(),
        "locale": old_lpk.locale,
        "old_entries": len(old_lpk.entries),
        "new_entries": len(output),
        "source_strings": len(groups),
        "invariant_source_strings": invariant_sources,
        "context_sensitive_source_strings": contextual_sources,
        "additional_new_slots_translated": new_only,
        "expanded_sources": expanded,
        "context_mapped": context_mapped,
        "unmapped_old": unmapped_old,
        "new_lpk_sha256": hashlib.sha256(data).hexdigest(),
    }
    return RebindResult(data, report)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--old-lpk", required=True, type=Path)
    parser.add_argument("--old-pe", required=True, type=Path)
    parser.add_argument("--new-pe", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--report", type=Path)
    parser.add_argument("--require-all-old", action="store_true",
                        help="fail when any old translation slot has no safe new slot")
    args = parser.parse_args(argv)
    try:
        old_pe = PEImage(args.old_pe)
        new_pe = PEImage(args.new_pe)
        old_lpk = parse_lpk(args.old_lpk.read_bytes())
        result = rebind(old_lpk, old_pe, new_pe)
        if args.require_all_old and result.report["unmapped_old"]:
            raise RebindError(f"{len(result.report['unmapped_old'])} old translation slots were not rebound")
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(result.data)
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(result.report, ensure_ascii=False, indent=2) + "\n", encoding="utf8")
    except (OSError, RebindError) as exc:
        parser.exit(1, f"rebind_lpk: error: {exc}\n")

    report = result.report
    print(f"locale {report['locale']}: {report['old_entries']} old entries -> "
          f"{report['new_entries']} new entries for {report['new_sha256']}")
    print(f"context-sensitive groups mapped: {report['context_sensitive_source_strings']}; "
          f"additional new occurrences translated: {report['additional_new_slots_translated']}; "
          f"unmapped old occurrences: {len(report['unmapped_old'])}")
    for item in report["unmapped_old"]:
        print(f"  unmapped old {item['rva']} {item['source']!r}: {item['reason']}", file=sys.stderr)
    print(f"wrote {args.out} sha256={report['new_lpk_sha256']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
