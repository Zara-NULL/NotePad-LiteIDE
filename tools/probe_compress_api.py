#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Probe the Windows Compression API (Cabinet.dll) ratio on PE .rdata data.

The v1.3.0 zero-loss size plan needs an ~8x+ lossless compression ratio for the
embedded Tree-sitter parse tables. Windows ships a documented Compression API
(CreateCompressor/Compress/Decompress, COMPRESS_ALGORITHM_MSZIP / XPRESS /
XPRESS_HUFF) in Cabinet.dll, which keeps the product free of vendored
compression code and of any non-system DLL. This script measures the real ratio
before committing to that route.
"""
from __future__ import annotations

import ctypes
import struct
import sys

COMPRESS_ALGORITHM_MSZIP = 2
COMPRESS_ALGORITHM_XPRESS = 3
COMPRESS_ALGORITHM_XPRESS_HUFF = 4

cab = ctypes.WinDLL("Cabinet.dll")
cab.CreateCompressor.argtypes = [ctypes.c_ulong, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
cab.CreateCompressor.restype = ctypes.c_int
cab.Compress.argtypes = [
    ctypes.c_void_p,
    ctypes.c_void_p,
    ctypes.c_size_t,
    ctypes.c_void_p,
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t),
]
cab.Compress.restype = ctypes.c_int
cab.Decompress.argtypes = [
    ctypes.c_void_p,
    ctypes.c_void_p,
    ctypes.c_size_t,
    ctypes.c_void_p,
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t),
]
cab.Decompress.restype = ctypes.c_int
cab.CloseCompressor.argtypes = [ctypes.c_void_p]
cab.CloseCompressor.restype = ctypes.c_int


def rdata(path: str) -> bytes:
    with open(path, "rb") as handle:
        data = handle.read()
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[pe_off : pe_off + 4] == b"PE\0\0"
    count = struct.unpack_from("<H", data, pe_off + 6)[0]
    opt_size = struct.unpack_from("<H", data, pe_off + 20)[0]
    table = pe_off + 24 + opt_size
    chunks = []
    for index in range(count):
        off = table + index * 40
        name = data[off : off + 8].rstrip(b"\0")
        raw_size, raw_ptr = struct.unpack_from("<II", data, off + 16)
        if name == b".rdata":
            chunks.append(data[raw_ptr : raw_ptr + raw_size])
    return b"".join(chunks)


def compress(algorithm: int, payload: bytes) -> bytes:
    handle = ctypes.c_void_p()
    if not cab.CreateCompressor(algorithm, None, ctypes.byref(handle)):
        raise ctypes.WinError()
    try:
        src = ctypes.create_string_buffer(payload, len(payload))
        capacity = len(payload) + 4096
        dst = ctypes.create_string_buffer(capacity)
        written = ctypes.c_size_t(0)
        if not cab.Compress(handle, src, len(payload), dst, capacity, ctypes.byref(written)):
            raise ctypes.WinError()
        return dst.raw[: written.value]
    finally:
        cab.CloseCompressor(handle)


def decompress(algorithm: int, payload: bytes, expected: int) -> bytes:
    handle = ctypes.c_void_p()
    if not cab.CreateCompressor(algorithm, None, ctypes.byref(handle)):
        raise ctypes.WinError()
    try:
        src = ctypes.create_string_buffer(payload, len(payload))
        dst = ctypes.create_string_buffer(expected)
        written = ctypes.c_size_t(0)
        if not cab.Decompress(handle, src, len(payload), dst, expected, ctypes.byref(written)):
            raise ctypes.WinError()
        return dst.raw[: written.value]
    finally:
        cab.CloseCompressor(handle)


def main(argv):
    if len(argv) != 2:
        print("usage: probe_compress_api.py <exe>")
        return 2
    payload = rdata(argv[1])
    print(f"source: {argv[1]}")
    print(f".rdata payload: {len(payload)} bytes ({len(payload) / 1024.0:.1f} KB)")
    for name, algorithm in (
        ("MSZIP", COMPRESS_ALGORITHM_MSZIP),
        ("XPRESS", COMPRESS_ALGORITHM_XPRESS),
        ("XPRESS_HUFF", COMPRESS_ALGORITHM_XPRESS_HUFF),
    ):
        try:
            packed = compress(algorithm, payload)
            back = decompress(algorithm, packed, len(payload))
            checksum = back == payload
            print(
                f"{name:12s} -> {len(packed) / 1024.0:9.1f} KB  ratio {len(payload) / len(packed):5.2f}x  "
                f"round-trip exact: {checksum}"
            )
        except OSError as error:
            print(f"{name:12s} -> unavailable: {error}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
