#!/usr/bin/env python3
"""Dual-end BB/INSN trace comparator and single-instruction regression fixture exporter."""

import argparse
import json
import os
import struct
import sys
from typing import List, Tuple

TRACE_MAGIC = b"RCTRACE1"
TRACE_RECORD_FMT = "<QIIQ"
TRACE_RECORD_SIZE = struct.calcsize(TRACE_RECORD_FMT)


def load_trace(path: str) -> List[Tuple[int, int, int, int]]:
    with open(path, "rb") as fp:
        raw = fp.read()
    if len(raw) < len(TRACE_MAGIC) or raw[:len(TRACE_MAGIC)] != TRACE_MAGIC:
        raise ValueError(f"Invalid trace header in {path} (expected {TRACE_MAGIC!r})")
    body = raw[len(TRACE_MAGIC):]
    if len(body) % TRACE_RECORD_SIZE != 0:
        raise ValueError(f"Truncated trace payload in {path}: {len(body)} bytes")
    out = []
    for off in range(0, len(body), TRACE_RECORD_SIZE):
        out.append(struct.unpack_from(TRACE_RECORD_FMT, body, off))
    return out


def compare_traces(oracle_recs, target_recs):
    shared = min(len(oracle_recs), len(target_recs))
    for idx in range(shared):
        if oracle_recs[idx] != target_recs[idx]:
            return {
                "match": False,
                "reason": "state_divergence",
                "step_index": idx,
                "oracle": {
                    "rip": f"0x{oracle_recs[idx][0]:016x}",
                    "kind": oracle_recs[idx][1],
                    "flags_low": f"0x{oracle_recs[idx][2]:08x}",
                    "state_hash": f"0x{oracle_recs[idx][3]:016x}",
                },
                "target": {
                    "rip": f"0x{target_recs[idx][0]:016x}",
                    "kind": target_recs[idx][1],
                    "flags_low": f"0x{target_recs[idx][2]:08x}",
                    "state_hash": f"0x{target_recs[idx][3]:016x}",
                },
            }
    if len(oracle_recs) != len(target_recs):
        return {
            "match": False,
            "reason": "length_mismatch",
            "step_index": shared,
            "oracle_count": len(oracle_recs),
            "target_count": len(target_recs),
        }
    return {"match": True, "compared_steps": shared}


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare Unicorn x64 oracle trace against ARM64 recompiled trace")
    ap.add_argument("--oracle", required=True, help="Golden x86_64 trace file (.rctrace)")
    ap.add_argument("--target", required=True, help="Recompiled ARM64 trace file (.rctrace)")
    ap.add_argument(
        "--export-regression",
        default="",
        help="Optional output JSON regression fixture path under tests/regressions/",
    )
    args = ap.parse_args()

    oracle_recs = load_trace(args.oracle)
    target_recs = load_trace(args.target)
    report = compare_traces(oracle_recs, target_recs)
    print(json.dumps(report, indent=2))

    if not report["match"] and args.export_regression:
        os.makedirs(os.path.dirname(os.path.abspath(args.export_regression)), exist_ok=True)
        fixture = {
            "schemaVersion": 1,
            "oracleTrace": os.path.basename(args.oracle),
            "targetTrace": os.path.basename(args.target),
            "divergence": report,
        }
        with open(args.export_regression, "w", encoding="utf-8") as fp:
            json.dump(fixture, fp, indent=2)
            fp.write("\n")
        print(f"[diff_compare] Exported regression fixture -> {args.export_regression}")

    return 0 if report["match"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
