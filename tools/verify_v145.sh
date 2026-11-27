#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# v1.4.5 (十四次审查 / RAC-106..RAC-111) full verification driver.
#
# Runs, in order, and writes every raw log under docs/evidence/v145_*:
#   1. Debug / Release / ASan-RelWithDebInfo three-config build + ctest
#   2. per-target Catch2 test/assertion counts
#   3. npide_bench (Release + ASan)
#   4. tools/package.ps1 -> dist/ v1.4.5 standalone + portable, size/PE/cleanliness gates
#   5. executable size delta vs the v1.4.4 baseline + import-table audit
#   6. packaged live-agent E2E (tools/live_agent_e2e.sh)
#   7. app --benchmark cold-start / memory samples
#
# Usage: bash tools/verify_v145.sh            (full run)
#        bash tools/verify_v145.sh --no-package (skip step 4-6)
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
mkdir -p docs/evidence build/_logs

# ---- toolchain discovery (never hard-code a personal VS path) --------------
VSWHERE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
if [ -z "${CMAKE_BIN_DIR:-}" ] && [ -x "$VSWHERE" ]; then
    _cmake="$("$VSWHERE" -latest -products '*' \
        -find 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe' 2>/dev/null | head -1)"
    [ -n "$_cmake" ] && CMAKE_BIN_DIR="$(dirname "$_cmake")"
fi
if [ -z "${CMAKE_BIN_DIR:-}" ]; then
    for c in "/c/Program Files/Microsoft Visual Studio/18/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin" \
             "/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"; do
        [ -x "$c/cmake.exe" ] && CMAKE_BIN_DIR="$c" && break
    done
fi
[ -n "${CMAKE_BIN_DIR:-}" ] || { echo "FATAL: cmake not found" >&2; exit 2; }
export PATH="$CMAKE_BIN_DIR:$PATH"

if [ -z "${NPIDE_PYTHON:-}" ]; then
    for candidate in python3 python py; do
        if command -v "$candidate" >/dev/null 2>&1 &&
           "$candidate" -c "import zlib" >/dev/null 2>&1; then
            NPIDE_PYTHON="$("$candidate" -c 'import sys; print(sys.executable)')"
            break
        fi
    done
fi
[ -n "${NPIDE_PYTHON:-}" ] || { echo "FATAL: python3 not found" >&2; exit 2; }
export NPIDE_PYTHON
export NPIDE_CMAKE_GENERATOR="${NPIDE_CMAKE_GENERATOR:-Visual Studio 18 2026}"
PROJECT_VERSION="$(awk '/^    VERSION /{print $2; exit}' CMakeLists.txt)"

DUMPBIN=""
if [ -x "$VSWHERE" ]; then
    DUMPBIN="$("$VSWHERE" -latest -products '*' \
        -find 'VC/Tools/MSVC/*/bin/Hostx64/x64/dumpbin.exe' 2>/dev/null | head -1)"
fi

FAILED=0
step() { echo ""; echo "=== $* ===" | tee -a docs/evidence/v145_verification-summary.txt; }
note() { echo "$*" | tee -a docs/evidence/v145_verification-summary.txt; }
banner() {
    : > docs/evidence/v145_verification-summary.txt
    echo "NotePad-LiteIDE v$PROJECT_VERSION - v1.4.5 (十四次审查) verification" \
        | tee -a docs/evidence/v145_verification-summary.txt
    echo "host: $(uname -o) / $(date '+%Y-%m-%d %H:%M:%S')" \
        | tee -a docs/evidence/v145_verification-summary.txt
    echo "cmake: $CMAKE_BIN_DIR" | tee -a docs/evidence/v145_verification-summary.txt
    echo "python: $NPIDE_PYTHON" | tee -a docs/evidence/v145_verification-summary.txt
}

RUN_PACKAGE=1
for arg in "$@"; do [ "$arg" = "--no-package" ] && RUN_PACKAGE=0; done

banner

# ---- 1. three-config build + ctest ----------------------------------------
for config in release debug asan; do
    step "build + ctest: $config"
    if bash tools/build.sh "$config" > "docs/evidence/v145_ctest_${config}.log" 2>&1; then
        tail -4 "docs/evidence/v145_ctest_${config}.log" | tee -a docs/evidence/v145_verification-summary.txt
    else
        note "RESULT: $config FAILED (see docs/evidence/v145_ctest_${config}.log)"
        grep -E "tests failed|FAILED|error" "docs/evidence/v145_ctest_${config}.log" | tail -10 \
            | tee -a docs/evidence/v145_verification-summary.txt
        FAILED=1
    fi
done

# ---- 2. per-target test / assertion counts --------------------------------
step "per-target Catch2 counts (Release)"
: > docs/evidence/v145-test-counts.txt
for exe in build/release/tests/Release/npide_test_*.exe build/release/tests/Release/npide_fuzz_smoke.exe; do
    [ -f "$exe" ] || continue
    name="$(basename "$exe" .exe)"
    line="$("$exe" 2>&1 | grep -E "All tests passed|test cases:" | tail -1)"
    echo "$name: ${line:-NO OUTPUT}" | tee -a docs/evidence/v145-test-counts.txt
done
synth="$(python - "$PWD/docs/evidence/v145-test-counts.txt" <<'PY'
import re, sys
cases = asserts = 0
for line in open(sys.argv[1], encoding='utf-8', errors='replace'):
    m = re.search(r'(\d+) assertions in (\d+) test cases', line)
    if m:
        asserts += int(m.group(1)); cases += int(m.group(2))
print(f"{cases} test cases / {asserts} assertions")
PY
)"
note "Release totals: $synth"

# ---- 3. toolchain + vcvars benchmarks -------------------------------------
step "npide_bench (Release)"
./build/release/tests/Release/npide_bench.exe "[toolchain-bench]" \
    > docs/evidence/v145-bench-release.log 2>&1
note "release bench exit=$? $(grep -E 'saved_ms|All tests passed' docs/evidence/v145-bench-release.log | tr '\n' ' ')"
step "npide_bench (ASan)"
./build/asan/tests/RelWithDebInfo/npide_bench.exe "[toolchain-bench]" \
    > docs/evidence/v145-bench-asan.log 2>&1
note "asan bench exit=$? $(grep -E 'saved_ms|All tests passed' docs/evidence/v145-bench-asan.log | tr '\n' ' ')"

# ---- 4. package -> dist/ (builds standalone + portable, gates, zips) ------
if [ "$RUN_PACKAGE" = 1 ]; then
    step "package v$PROJECT_VERSION (standalone + portable, size/PE/cleanliness gates)"
    if powershell.exe -NoProfile -ExecutionPolicy Bypass \
        -File tools/package.ps1 > docs/evidence/v145_package.log 2>&1; then
        note "package exit=0"
        grep -E "RESULT|gate|sha256|KB" dist/PACKAGING-SUMMARY.txt 2>/dev/null | head -20 \
            | tee -a docs/evidence/v145_verification-summary.txt
    else
        note "RESULT: package FAILED (see docs/evidence/v145_package.log)"
        tail -20 docs/evidence/v145_package.log | tee -a docs/evidence/v145_verification-summary.txt
        FAILED=1
    fi

    # ---- 5. size delta vs v1.4.4 baseline + import audit ------------------
    step "size delta vs v1.4.4 baseline + import table (RAC-106 / RAC-107)"
    python - "$PWD" <<'PY' | tee -a docs/evidence/v145_verification-summary.txt
import os, sys
root = sys.argv[1]
baseline = {"standalone": 6571520, "portable": 6587904}
limit = 6500 * 1024
ok = True
for pkg in ("standalone", "portable"):
    path = os.path.join(root, "dist", f"NotePad-LiteIDE-1.4.5-{pkg}", "NotePadLiteIDE.exe")
    if not os.path.exists(path):
        print(f"{pkg}: MISSING {path}"); ok = False; continue
    size = os.path.getsize(path)
    delta = size - baseline[pkg]
    margin = limit - size
    verdict = "PASS" if delta < 0 and margin >= 80 * 1024 else "FAIL"
    if verdict == "FAIL":
        ok = False
    print(f"{pkg}: {size:,} B ({size/1024:.1f} KB) delta_vs_v144={delta:+,} B "
          f"margin_to_6500KB={margin/1024:.1f} KB -> {verdict}")
print("SIZE_GATE:", "PASS" if ok else "FAIL")
PY

    if [ -n "$DUMPBIN" ]; then
        for pkg in standalone portable; do
            exe="dist/NotePad-LiteIDE-1.4.5-${pkg}/NotePadLiteIDE.exe"
            [ -f "$exe" ] || continue
            imports="$("$DUMPBIN" -imports "$exe" 2>/dev/null | grep -E '^ +[A-Za-z0-9_-]+\.dll' | sed 's/^ *//')"
            echo "$imports" > "docs/evidence/v145-imports-${pkg}.txt"
            banned="$(echo "$imports" | grep -ciE '^(d3d11|dcomp|dxgi)\.dll$')"
            network="$(echo "$imports" | grep -ciE '^(ws2_32|wsock32|wininet|winhttp|urlmon|mswsock|dnsapi|iphlpapi|wldap32)\.dll$')"
            count="$(echo "$imports" | grep -cE '\.dll$')"
            note "$pkg imports=$count banned_d3d11_dcomp_dxgi=$banned network_dll=$network"
            [ "$banned" -eq 0 ] && [ "$network" -eq 0 ] || FAILED=1
        done
    else
        note "dumpbin not found; import audit SKIPPED"
    fi

    # ---- 6. packaged live-agent E2E --------------------------------------
    step "packaged live-agent E2E (RAC-110 / RAC-108)"
    if bash tools/live_agent_e2e.sh > docs/evidence/v145-live-agent-e2e.log 2>&1; then
        grep -E "\[PASS\]|ALL PASS|FAIL" docs/evidence/v145-live-agent-e2e.log | tail -25 \
            | tee -a docs/evidence/v145_verification-summary.txt
    else
        note "RESULT: live_agent_e2e FAILED"
        grep -E "FAIL|FAILURE" docs/evidence/v145-live-agent-e2e.log | tail -15 \
            | tee -a docs/evidence/v145_verification-summary.txt
        FAILED=1
    fi
fi

# ---- 7. app cold-start / memory samples ----------------------------------
step "app --benchmark cold start / memory (RAC-106)"
APP="build/release-standalone/Release/NotePadLiteIDE.exe"
[ -f "$APP" ] || APP="dist/NotePad-LiteIDE-1.4.5-standalone/NotePadLiteIDE.exe"
: > docs/evidence/v145-app-benchmark.log
for i in 1 2 3 4 5 6 7 8; do
    "$APP" --benchmark 2>/dev/null | grep -E "NPIDE_BENCHMARK" >> docs/evidence/v145-app-benchmark.log
    sleep 1
done
python - docs/evidence/v145-app-benchmark.log <<'PY' 2>/dev/null | tee -a docs/evidence/v145_verification-summary.txt
import re, sys
starts, ws, priv = [], [], []
for line in open(sys.argv[1], encoding='utf-8', errors='replace'):
    for key, bucket in (("startup_first_frame_ms", starts), ("ws_mb_idle", ws),
                        ("private_mb_idle", priv)):
        m = re.search(key + r"=([0-9.]+)", line)
        if m: bucket.append(float(m.group(1)))
def stat(v):
    if not v: return "n/a"
    v = sorted(v)
    return f"min={v[0]:.2f} median={v[len(v)//2]:.2f} max={v[-1]:.2f} under150={sum(1 for x in v if x<150)}/{len(v)}"
print("cold_start:", stat(starts)); print("ws_idle_mb:", stat(ws)); print("private_idle_mb:", stat(priv))
PY

# ---- summary --------------------------------------------------------------
step "SUMMARY"
if [ "$FAILED" -eq 0 ]; then
    note "OVERALL: PASS"
    exit 0
fi
note "OVERALL: FAIL"
exit 1
