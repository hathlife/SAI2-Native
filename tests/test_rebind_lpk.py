"""Unit tests for tools/rebind_lpk.py using synthetic PE pointer-slot tables."""

from __future__ import annotations

import hashlib
import struct
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "tools"))

import rebind_lpk as rebind  # noqa: E402


IMAGE_BASE = 0x140000000
RDATA_RVA = 0x1000


def make_pe(slots: dict[int, str]) -> bytes:
    """Make a parse-only PE32+ with .rdata QWORD slots pointing at UTF-16 strings."""
    raw = bytearray(0x1000)
    strings: dict[str, int] = {}
    next_string = 0x400
    for slot_off, text in slots.items():
        assert slot_off + 8 <= next_string
        string_rva = strings.get(text)
        if string_rva is None:
            string_rva = RDATA_RVA + next_string
            encoded = text.encode("utf-16-le") + b"\0\0"
            raw[next_string : next_string + len(encoded)] = encoded
            strings[text] = string_rva
            next_string += (len(encoded) + 1) & ~1
        struct.pack_into("<Q", raw, slot_off, IMAGE_BASE + string_rva)

    pe = 0x80
    out = bytearray(0x200)
    out[:2] = b"MZ"
    struct.pack_into("<I", out, 0x3C, pe)
    out[pe : pe + 4] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", out, pe + 4, 0x8664, 1, 0, 0, 0, 240, 0x22)
    opt = bytearray(240)
    struct.pack_into("<H", opt, 0, 0x20B)
    struct.pack_into("<Q", opt, 24, IMAGE_BASE)
    struct.pack_into("<I", opt, 56, 0x2000)  # SizeOfImage
    opt_off = pe + 24
    out[opt_off : opt_off + 240] = opt
    out[opt_off + 240 : opt_off + 248] = b".rdata\0\0"
    struct.pack_into("<IIIIIIHHI", out, opt_off + 248,
                     len(raw), RDATA_RVA, len(raw), 0x200, 0, 0, 0, 0, 0x40000040)
    assert len(out) == 0x200
    out += raw
    return bytes(out)


class RebindingTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.old_path = self.root / "old.exe"
        self.new_path = self.root / "new.exe"
        self.old_path.write_bytes(make_pe({
            0x40: "Same", 0x48: "Same", 0x50: "Unique",
            0x58: "Context", 0x60: "Context", 0x68: "Gone",
        }))
        self.old_pe = rebind.PEImage(self.old_path)
        self.old_entries = (
            (0x1040, "共同一"), (0x1048, "共同一"), (0x1050, "唯一"),
            (0x1058, "上下文甲"), (0x1060, "上下文乙"), (0x1068, "已删除"),
        )

    def new_pe(self, slots: dict[int, str]) -> rebind.PEImage:
        self.new_path.write_bytes(make_pe(slots))
        return rebind.PEImage(self.new_path)

    def old_lpk(self) -> rebind.Lpk:
        return rebind.Lpk(1, b"zh-cn\0\0\0", self.old_pe.sha256, self.old_entries)

    def test_invariant_translation_expands_and_context_translations_keep_order(self) -> None:
        new = self.new_pe({
            0x80: "Same", 0x88: "Same", 0x90: "Same", 0x98: "Unique",
            0xA0: "Context", 0xA8: "Context", 0xB0: "OnlyInNew",
        })
        result = rebind.rebind(self.old_lpk(), self.old_pe, new)
        output = dict(rebind.parse_lpk(result.data).entries)
        self.assertEqual(output, {
            0x1080: "共同一", 0x1088: "共同一", 0x1090: "共同一",
            0x1098: "唯一", 0x10A0: "上下文甲", 0x10A8: "上下文乙",
        })
        self.assertEqual(rebind.parse_lpk(result.data).target_sha256, new.sha256)
        self.assertEqual(result.report["old_entries"], 6)
        self.assertEqual(result.report["new_entries"], 6)
        self.assertEqual(result.report["additional_new_slots_translated"], 1)
        self.assertEqual([x["source"] for x in result.report["expanded_sources"]], ["Same"])
        self.assertEqual([(x["rva"], x["source"]) for x in result.report["unmapped_old"]],
                         [("0x1068", "Gone")])

    def test_context_change_refuses_to_guess(self) -> None:
        new = self.new_pe({
            0x80: "Same", 0x88: "Same", 0x90: "Unique", 0xA0: "Context", 0xB0: "OnlyInNew",
        })
        with self.assertRaises(rebind.ContextMappingError):
            rebind.rebind(self.old_lpk(), self.old_pe, new)

    def test_fewer_invariant_new_slots_is_reported_not_invented(self) -> None:
        new = self.new_pe({
            0x80: "Same", 0x90: "Unique", 0xA0: "Context", 0xA8: "Context",
        })
        result = rebind.rebind(self.old_lpk(), self.old_pe, new)
        output = dict(rebind.parse_lpk(result.data).entries)
        self.assertEqual(output[0x1080], "共同一")
        self.assertNotIn(0x1088, output)
        reasons = [x["reason"] for x in result.report["unmapped_old"]]
        self.assertIn("fewer new pointer slots for this source string", reasons)
        self.assertIn("source string absent from new PE", reasons)

    def test_rejects_lpk_for_another_old_pe(self) -> None:
        bad = rebind.Lpk(1, b"zh-cn\0\0\0", hashlib.sha256(b"not old").digest(), self.old_entries)
        with self.assertRaisesRegex(rebind.RebindError, "does not match --old-pe"):
            rebind.rebind(bad, self.old_pe, self.new_pe({0x80: "Same"}))

    def test_roundtrip_binary_and_rejects_duplicate_slots(self) -> None:
        lpk = self.old_lpk()
        data = rebind.build_lpk(lpk, lpk.target_sha256, lpk.entries)
        parsed = rebind.parse_lpk(data)
        self.assertEqual(parsed.entries, lpk.entries)
        self.assertEqual(parsed.locale, "zh-cn")
        with self.assertRaisesRegex(rebind.RebindError, "duplicate output slot"):
            rebind.build_lpk(lpk, lpk.target_sha256, [(0x1080, "a"), (0x1080, "b")])


if __name__ == "__main__":
    unittest.main()
