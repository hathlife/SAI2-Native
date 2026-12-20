#!/usr/bin/env python3
"""Generate a 10 MB-scale multi-chunk x64 PE C source for WP4.4 incremental build benchmarking."""

import argparse
import os


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-c", required=True)
    ap.add_argument("--num-funcs", type=int, default=450)
    ap.add_argument("--rdata-mb", type=int, default=10)
    args = ap.parse_args()

    os.makedirs(os.path.dirname(os.path.abspath(args.out_c)), exist_ok=True)
    lines = [
        "#include <stdint.h>",
        "",
        f"/* {args.rdata_mb} MiB read-only payload to match 10 MB-class desktop PE footprint */",
        f"__declspec(dllexport) const uint8_t g_big_rdata_blob[{args.rdata_mb} * 1024 * 1024] = {{1, 2, 3, 4}};",
        "",
    ]
    for i in range(args.num_funcs):
        c1 = (i * 0x9E3779B1 + 0x1234567) & 0xFFFFFFFF
        c2 = (i * 0x85EBCA6B + 0x7654321) & 0xFFFFFFFF
        lines.extend([
            "__declspec(dllexport) __attribute__((noinline))",
            f"uint64_t big_fn_{i:04d}(uint64_t a, uint64_t b) {{",
            f"    uint64_t v = (a ^ 0x{c1:08x}ULL) + (b * 3ULL + 0x{c2:08x}ULL);",
            f"    v = (v << 5) ^ (v >> 3) ^ (uint64_t)g_big_rdata_blob[{i % 4}];",
            f"    return v + {i}ULL;",
            "}",
            "",
        ])

    lines.extend([
        "int __stdcall DllMain(void* h, uint32_t reason, void* reserved) {",
        "    (void)h; (void)reason; (void)reserved;",
        "    return 1;",
        "}",
        "",
    ])
    with open(args.out_c, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(lines))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
