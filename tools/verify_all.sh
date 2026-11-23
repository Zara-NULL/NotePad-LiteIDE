#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end verification for the v1.0.1 remediation (R4.4 / RAC-01..RAC-14).
# Builds Debug + Release + ASan, runs every test target, collects startup/memory
# numbers for both renderers, DPI-scaled visual screenshots, the IME composition
# self-check and the single-instance lifecycle self-check.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
mkdir -p _logs docs/screenshots

CMAKE_DIR="/d/VS2026/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"
export PATH="$CMAKE_DIR:$PATH"
export NPIDE_CMAKE_GENERATOR="${NPIDE_CMAKE_GENERATOR:-Visual Studio 18 2026}"
PYTHON="${NPIDE_PYTHON:-/c/Users/31162/.dsh/dsh-runtimes/dsh-primary-runtime/dependencies/python/python.exe}"
VSWHERE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"

# ASan test binaries need the MSVC runtime DLLs (clang_rt.asan_dynamic-x86_64.dll).
if [ -x "$VSWHERE" ]; then
    MSVC_BIN="$("$VSWHERE" -latest -products '*' -find 'VC\Tools\MSVC\*\bin\Hostx64\x64\cl.exe' 2>/dev/null | head -1)"
    if [ -n "$MSVC_BIN" ]; then export PATH="$(dirname "$MSVC_BIN"):$PATH"; fi
fi

SUMMARY="_logs/verification-summary.txt"
: > "$SUMMARY"
log() { echo "$@" | tee -a "$SUMMARY"; }

run_config() { # name preset config builddir
    local name="$1" preset="$2" config="$3" dir="$4"
    log ""
    log "=== $name : configure + $config build ==="
    cmake --preset "$preset" -G "$NPIDE_CMAKE_GENERATOR" >> "_logs/verify_${name}_configure.log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ]; then log "CONFIGURE FAIL ($name)"; return 1; fi
    cmake --build "$dir" --config "$config" --parallel > "_logs/verify_${name}_build.log" 2>&1
    rc=$?
    if [ $rc -ne 0 ]; then
        log "BUILD FAIL ($name) -> _logs/verify_${name}_build.log"
        grep -E "error [A-Z]+[0-9]+" "_logs/verify_${name}_build.log" | head -10 | tee -a "$SUMMARY"
        return 1
    fi
    log "BUILD OK ($name)"
    ctest --test-dir "$dir" -C "$config" --output-on-failure > "_logs/verify_${name}_ctest.log" 2>&1
    rc=$?
    log "CTEST $([ $rc -eq 0 ] && echo PASS || echo FAIL) ($name)"
    grep -E "tests passed|tests failed|Test #" "_logs/verify_${name}_ctest.log" | tail -12 | tee -a "$SUMMARY"
    return $rc
}

FAILED=0
run_config debug windows-x64-debug Debug build/debug || FAILED=1
run_config release release-tests Release build/release || FAILED=1
run_config asan windows-x64-asan RelWithDebInfo build/asan || FAILED=1

RELEASE_EXE="build/release/Release/NotePadLiteIDE.exe"
DEBUG_EXE="build/debug/Debug/NotePadLiteIDE.exe"

log ""
log "=== Startup / memory (Release, --benchmark self-report + external sampler) ==="
if [ -f "$RELEASE_EXE" ]; then
    for i in 1 2 3; do
        rm -rf "$(dirname "$RELEASE_EXE")/userdata"
        line="$("$RELEASE_EXE" --benchmark 2>/dev/null | grep NPIDE_BENCHMARK || true)"
        log "default(sample$i): $line"
    done
    for i in 1 2 3; do
        rm -rf "$(dirname "$RELEASE_EXE")/userdata"
        line="$(NPIDE_RENDERER=hwnd "$RELEASE_EXE" --benchmark 2>/dev/null | grep NPIDE_BENCHMARK || true)"
        log "hwnd(sample$i):    $line"
    done
    log ""
    log "--- external sampler (Release, hwnd, 2 samples) ---"
    "$PYTHON" tools/measure_memory.py --exe "$RELEASE_EXE" --samples 2 --idle-ms 6000 --json 2>&1 \
        --env NPIDE_RENDERER=hwnd | tee -a "$SUMMARY"
else
    log "release exe missing"
fi

log ""
log "=== Visual evidence (HWND renderer, DPI-aware PrintWindow) ==="
if [ -f "$PYTHON" ] && [ -f "$RELEASE_EXE" ]; then
    capture() { # out extra-args...
        local out="$1"; shift
        "$PYTHON" tools/capture_window.py --exe "$RELEASE_EXE" --out "$out" --smoke-ms 5000 "$@" 2>&1 | tee -a "$SUMMARY"
    }
    capture docs/screenshots/v101-single-file.png \
        --file "D:\\DSh workspace\\NotePad-LiteIDE\\samples\\hello.cpp"
    capture docs/screenshots/v101-batch.png \
        --file "D:\\DSh workspace\\NotePad-LiteIDE\\samples\\demo.bat"
    capture docs/screenshots/v101-workspace.png \
        --extra "D:\\DSh workspace\\NotePad-LiteIDE\\samples"
    capture docs/screenshots/v101-dpi150.png \
        --file "D:\\DSh workspace\\NotePad-LiteIDE\\samples\\demo.lua" --env NPIDE_DEBUG_DPI=150
    capture docs/screenshots/v101-dpi200.png \
        --file "D:\\DSh workspace\\NotePad-LiteIDE\\samples\\config.jsonc" --env NPIDE_DEBUG_DPI=200
else
    log "python or release exe missing - screenshots skipped"
fi

log ""
log "=== IME composition self-check (RAC-13 / AC-08) ==="
if [ -f "$RELEASE_EXE" ]; then
    "$RELEASE_EXE" --ime-self-test 2>&1 | tee -a "$SUMMARY" | head -3
else
    log "release exe missing"
fi

log ""
log "=== Single-instance lifecycle self-check (RAC-01) ==="
if [ -f "$RELEASE_EXE" ]; then
    "$RELEASE_EXE" --self-test-single-instance 2>&1 | tee -a "$SUMMARY" | head -3
else
    log "release exe missing"
fi

log ""
if [ $FAILED -eq 0 ]; then
    log "VERIFICATION: PASS (all configurations green)"
else
    log "VERIFICATION: FAIL (see logs above)"
fi
echo ""
echo "summary written to $SUMMARY"
exit $FAILED
