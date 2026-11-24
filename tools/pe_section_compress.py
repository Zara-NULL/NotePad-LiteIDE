#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Measure the compressibility of a PE file's sections (v1.3.0 size study).

Used to evaluate the zero-loss size-reduction plan before implementing the
build-time parse-table compression pipeline. Reports per-section raw size and
zlib-level-9 size so the achievable EXE floor can be computed honestly.
"""
from __future__ import annotations

import struct
import sys
import zlib


def sections(path: str):
    with open(path, "rb") as handle:
        data = handle.read()
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[pe_off : pe_off + 4] == b"PE\0\0", "not a PE file"
    num_sections = struct.unpack_from("<H", data, pe_off + 6)[0]
    opt_size = struct.unpack_from("<H", data, pe_off + 20)[0]
    sec_table = pe_off + 24 + opt_size
    out = []
    for index in range(num_sections):
        off = sec_table + index * 40
        name = data[off : off + 8].rstrip(b"\0").decode("ascii", "replace")
        virtual_size, virtual_addr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, off + 8)
        raw = data[raw_ptr : raw_ptr + raw_size]
        out.append((name, virtual_size, raw_size, raw))
    return len(data), out


def main(argv):
    if len(argv) != 2:
        print("usage: pe_section_compress.py <exe>")
        return 2
    total, secs = sections(argv[1])
    print(f"file: {argv[1]}")
    print(f"total: {total} bytes ({total / 1024.0:.1f} KB)")
    print(f"{'section':10s} {'raw KB':>10s} {'zlib9 KB':>10s} {'ratio':>7s} {'%file':>6s}")
    sum_raw = sum_z = 0
    for name, _vsize, raw_size, raw in secs:
        packed = zlib.compress(raw, 9)
        ratio = (raw_size / len(packed)) if packed else 0.0
        sum_raw += raw_size
        sum_z += len(packed)
        print(
            f"{name:10s} {raw_size / 1024.0:10.1f} {len(packed) / 1024.0:10.1f} "
            f"{ratio:6.2f}x {100.0 * raw_size / total:5.1f}%"
        )
    print(f"{'SUM':10s} {sum_raw / 1024.0:10.1f} {sum_z / 1024.0:10.1f}")
    print(f"compressed-all estimate: {(sum_z + 1024) / 1024.0:.1f} KB")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
