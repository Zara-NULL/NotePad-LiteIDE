#!/usr/bin/env python3
"""Cold-start + memory sampler for RAC-11 evidence.

Measures peak working set, working set and private usage after an idle period,
optionally applying a one-shot EmptyWorkingSet trim. Pure ctypes + Pillow-free.

Usage:
  python tools/measure_memory.py --exe build/release-portable/Release/NotePadLiteIDE.exe --samples 3
  python tools/measure_memory.py --exe ... --samples 3 --trim --out docs/MEMORY.md
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import json
import statistics
import subprocess
import time

PROCESS_QUERY_INFORMATION = 0x0400
PROCESS_VM_READ = 0x0010
PROCESS_SET_QUOTA = 0x0100


class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
    _fields_ = [
        ("cb", wt.DWORD),
        ("PageFaultCount", wt.DWORD),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
        ("PrivateUsage", ctypes.c_size_t),
    ]


def read_memory(pid):
    kernel32 = ctypes.windll.kernel32
    psapi = ctypes.windll.psapi
    handle = kernel32.OpenProcess(
        PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_SET_QUOTA, False, pid
    )
    if not handle:
        return None
    try:
        counters = PROCESS_MEMORY_COUNTERS_EX()
        counters.cb = ctypes.sizeof(PROCESS_MEMORY_COUNTERS_EX)
        if not psapi.GetProcessMemoryInfo(
            handle, ctypes.byref(counters), counters.cb
        ):
            return None
        return {
            "ws_mb": counters.WorkingSetSize / (1024 * 1024),
            "peak_ws_mb": counters.PeakWorkingSetSize / (1024 * 1024),
            "private_mb": counters.PrivateUsage / (1024 * 1024),
            "handle": handle,
        }
    finally:
        if "handle" in dir():
            pass


def trim_working_set(handle):
    psapi = ctypes.windll.psapi
    return bool(psapi.EmptyWorkingSet(handle))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", required=True)
    parser.add_argument("--file", default="")
    parser.add_argument("--samples", type=int, default=3)
    parser.add_argument("--smoke-ms", type=int, default=9000)
    parser.add_argument("--idle-ms", type=int, default=2500)
    parser.add_argument("--trim", action="store_true", help="apply EmptyWorkingSet once and re-measure")
    parser.add_argument("--env", action="append", default=[])
    parser.add_argument("--out", default="")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()

    import os
    rows = []
    for index in range(args.samples):
        command = [args.exe, "--smoke", str(args.smoke_ms)]
        if args.file:
            command.append(args.file)
        environment = os.environ.copy()
        for entry in args.env:
            key, _, value = entry.partition("=")
            environment[key] = value
        # Fresh per-run data directory so session restore does not change results.
        exe_dir = os.path.dirname(os.path.abspath(args.exe))
        userdata = os.path.join(exe_dir, "userdata")
        if os.path.isdir(userdata):
            import shutil
            shutil.rmtree(userdata, ignore_errors=True)

        started = time.time()
        proc = subprocess.Popen(command, env=environment)
        try:
            time.sleep(args.idle_ms / 1000.0)
            sample = read_memory(proc.pid)
            if sample is None:
                raise RuntimeError("GetProcessMemoryInfo failed")
            row = {
                "sample": index + 1,
                "ws_mb": round(sample["ws_mb"], 1),
                "private_mb": round(sample["private_mb"], 1),
                "peak_ws_mb": round(sample["peak_ws_mb"], 1),
            }
            if args.trim:
                trimmed = trim_working_set(sample["handle"])
                time.sleep(0.4)
                after = read_memory(proc.pid)
                row["trimmed"] = trimmed
                row["ws_after_trim_mb"] = round(after["ws_mb"], 1) if after else None
                row["private_after_trim_mb"] = (
                    round(after["private_mb"], 1) if after else None
                )
            rows.append(row)
            print(json.dumps(row), flush=True)
        finally:
            try:
                proc.wait(timeout=1)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        if index + 1 < args.samples:
            time.sleep(0.4)

    def median(key):
        values = [r[key] for r in rows if r.get(key) is not None]
        return round(statistics.median(values), 1) if values else None

    summary = {
        "exe": args.exe,
        "trim": args.trim,
        "samples": rows,
        "median_ws_mb": median("ws_mb"),
        "median_private_mb": median("private_mb"),
        "median_peak_ws_mb": median("peak_ws_mb"),
        "median_ws_after_trim_mb": median("ws_after_trim_mb"),
    }
    if args.out:
        import os as _os
        _os.makedirs(_os.path.dirname(_os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8") as handle:
            handle.write(json.dumps(summary, ensure_ascii=False, indent=2))
    print("SUMMARY " + json.dumps(summary, ensure_ascii=False))


if __name__ == "__main__":
    main()
