#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end verification for v1.2.0 (seventh-review remediation: real multi-language highlighting).
# Builds Debug + Release + ASan, runs every test target, then exercises the
# config lifecycle / CLI / single-instance self-checks, captures the visual
# evidence set (including the reported OpenSettings scenario) and finally
# validates the packaged standalone product in an isolated temp directory.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
mkdir -p _logs docs/screenshots

CMAKE_DIR="/d/VS2026/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"
export PATH="$CMAKE_DIR:$PATH"
export NPIDE_CMAKE_GENERATOR="${NPIDE_CMAKE_GENERATOR:-Visual Studio 18 2026}"
PYTHON="${NPIDE_PYTHON:-/c/Users/31162/.dsh/dsh-runtimes/dsh-primary-runtime/dependencies/python/python.exe}"
VSWHERE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"

# ASan test binaries need the MSVC runtime DLLs next to them (handled by CMake
# POST_BUILD); the toolchain bin directory is still useful for the loader.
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

DEBUG_EXE="build/debug/Debug/NotePadLiteIDE.exe"
RELEASE_EXE="build/release/Release/NotePadLiteIDE.exe"
[ -f "$RELEASE_EXE" ] || RELEASE_EXE="$DEBUG_EXE"
[ -f "$DEBUG_EXE" ] || DEBUG_EXE="$RELEASE_EXE"

log ""
log "=== CLI contract (DOC-R4-01 / BR-23) ==="
if [ -f "$RELEASE_EXE" ]; then
    log "--print-version: $("$RELEASE_EXE" --print-version 2>&1 | head -2 | tr '\n' ' ')"
    log "--print-help contains '1.2.0': $("$RELEASE_EXE" --print-help 2>&1 | grep -c '1\.2\.0')"
fi

log ""
log "=== Config lifecycle self-check (RAC-19 / RAC-20 / RAC-21) ==="
if [ -f "$RELEASE_EXE" ]; then
    "$RELEASE_EXE" --self-test-config-lifecycle 2>&1 | tee -a "$SUMMARY" | head -5
    log "config-self-test exit=$?"
else
    log "release exe missing"
fi

log ""
log "=== Single-instance self-check (regression) ==="
if [ -f "$RELEASE_EXE" ]; then
    "$RELEASE_EXE" --self-test-single-instance 2>&1 | tee -a "$SUMMARY" | head -4
fi

log ""
log "=== Startup / memory (Release, --benchmark 3 samples) ==="
if [ -f "$RELEASE_EXE" ]; then
    for i in 1 2 3; do
        rm -rf "$(dirname "$RELEASE_EXE")/userdata"
        line="$("$RELEASE_EXE" --benchmark 2>/dev/null | grep NPIDE_BENCHMARK || true)"
        log "sample$i: $line"
    done
fi

log ""
log "=== GUI smoke matrix (v1.1.0 debug switches, hidden windows) ==="
if [ -f "$DEBUG_EXE" ]; then
    gui() { # args...
        powershell -NoProfile -Command "taskkill /F /IM NotePadLiteIDE.exe 2>\$null; \$env:NPIDE_RENDERER='hwnd'; \$p=Start-Process -FilePath '$DEBUG_EXE' -ArgumentList '$*' -PassThru -WindowStyle Hidden; \$p.WaitForExit(20000) | Out-Null; Write-Host ('smoke[' + '$*' + ']=' + \$p.ExitCode)" 2>/dev/null | tee -a "$SUMMARY" | tail -1
    }
    gui "--smoke 4000"
    gui "--open-settings --smoke 4000"
    gui "--open-panel output --smoke 4000"
    gui "--open-panel problems --smoke 4000"
    gui "--open-panel search --smoke 4000"
    gui "--open-toolchain --smoke 4000"
    gui "--open-find --smoke 4000"
    gui "--menu-capture 0 --smoke 4000"
    gui "--open-settings --smoke 4000"
    gui "--self-test-single-instance"
    gui "--self-test-config-lifecycle"
else
    log "debug exe missing"
fi

log ""
log "=== Visual evidence v1.1.0 (DPI-aware PrintWindow matrix) ==="
if [ -f "$PYTHON" ] && [ -f "$DEBUG_EXE" ]; then
    NPIDE_UI_EXE="$DEBUG_EXE" NPIDE_PYTHON="$PYTHON" bash tools/capture_v120_matrix.sh 2>&1 | tee -a "$SUMMARY" | tail -26
else
    log "python or debug exe missing; screenshot matrix skipped"
fi

log ""
log "=== Packaged-product E2E: reported OpenSettings crash scenario (RAC-19) ==="
STANDALONE_EXE="dist/NotePad-LiteIDE-1.2.0-standalone/NotePadLiteIDE.exe"
if [ -f "$STANDALONE_EXE" ]; then
    E2E_DIR="_logs/e2e-standalone"
    rm -rf "$E2E_DIR"
    mkdir -p "$E2E_DIR"
    cp "$STANDALONE_EXE" "$E2E_DIR/"
    rm -rf "$E2E_DIR/userdata"
    "$E2E_DIR/NotePadLiteIDE.exe" --portable --self-test-config-lifecycle > "$E2E_DIR/self-test.json" 2>&1
    log "self-test exit=$? output=$(head -1 "$E2E_DIR/self-test.json")"
    log "userdata/config.json exists: $([ -f "$E2E_DIR/userdata/config.json" ] && echo yes || echo no)"
    log "config contains editor.fontSize: $(grep -c 'fontSize' "$E2E_DIR/userdata/config.json" 2>/dev/null)"
    rm -rf "$E2E_DIR/userdata"
    "$E2E_DIR/NotePadLiteIDE.exe" --portable --open-settings --smoke 4000 > /dev/null 2>&1
    log "open-settings first-run exit=$?"
    log "config.json materialized by OpenSettings: $([ -f "$E2E_DIR/userdata/config.json" ] && echo yes || echo no)"
else
    log "packaged standalone payload not found (run tools/package.ps1 first)"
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
