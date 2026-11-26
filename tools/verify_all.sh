#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end verification for v1.4.2 (ninth-review remediation: fold/scroll heal,
# TOML 1.0, LSP end-to-end, structured build presets, dual-mode ACP).
#
# Runs Debug + Release + ASan CTest, the CLI contracts, the packaged-product E2E
# checks, the executable size gate and the pixel-gated screenshot matrix.
# Every step writes its evidence under _logs/ and a summary to
# _logs/verification-summary.txt.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
mkdir -p _logs docs/screenshots

# v1.4.2 (CLEAN-R11-01): never hard-code a personal Visual Studio path.
if [ -z "${CMAKE_BIN_DIR:-}" ]; then
    if command -v cmake >/dev/null 2>&1; then
        CMAKE_BIN_DIR="$(dirname "$(command -v cmake)")"
    else
        # v1.4.3 (CLEAN-R12-01 / SR-31): no personal install paths. Ask vswhere for
        # the CMake bundled with Visual Studio, then fall back to the standard
        # Program Files locations only.
        VSWHERE_PROBE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
        if [ -x "$VSWHERE_PROBE" ]; then
            cmake_bin="$("$VSWHERE_PROBE" -latest -products '*' -find 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe' 2>/dev/null | head -1)"
            if [ -n "$cmake_bin" ]; then CMAKE_BIN_DIR="$(dirname "$cmake_bin")"; fi
        fi
        if [ -z "${CMAKE_BIN_DIR:-}" ]; then
            for candidate in                 "/c/Program Files/Microsoft Visual Studio/18/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"                 "/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"                 "/c/Program Files/Microsoft Visual Studio/2022/Professional/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"; do
                [ -x "$candidate/cmake.exe" ] && CMAKE_BIN_DIR="$candidate" && break
            done
        fi
    fi
fi
if [ -z "${CMAKE_BIN_DIR:-}" ]; then echo "FAIL: cmake not found (set CMAKE_BIN_DIR=...)" >&2; exit 2; fi
export PATH="$CMAKE_BIN_DIR:$PATH"
PROJECT_VERSION="$(awk '/^    VERSION /{print $2; exit}' CMakeLists.txt)"
echo "== version   : ${PROJECT_VERSION:-unknown}"
export NPIDE_CMAKE_GENERATOR="${NPIDE_CMAKE_GENERATOR:-Visual Studio 18 2026}"
VSWHERE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"

# v1.3.0 (SR-17): the build compresses the Tree-sitter parse tables, which needs a
# real Python 3 (standard library only). Resolve one that also has Pillow for the
# screenshot matrix; Windows ships a Store "python3" stub that cannot import it.
if [ -z "${NPIDE_PYTHON:-}" ]; then
    for candidate in python3 python py; do
        if command -v "$candidate" >/dev/null 2>&1 &&
           "$candidate" -c "import PIL, zlib" >/dev/null 2>&1; then
            NPIDE_PYTHON="$(command -v "$candidate")"
            break
        fi
    done
fi
if [ -z "${NPIDE_PYTHON:-}" ]; then
    echo "FATAL: no Python 3 with Pillow available (set NPIDE_PYTHON=...)" >&2
    exit 2
fi
# Normalise to an absolute Windows path ending in .exe: `command -v` may return a
# suffix-less MSYS path, which CMake's EXISTS() cannot resolve.
NPIDE_PYTHON="$("$NPIDE_PYTHON" -c 'import sys; print(sys.executable)')"
export NPIDE_PYTHON
PYTHON="$NPIDE_PYTHON"
export PATH="$(dirname "$NPIDE_PYTHON"):$PATH"
echo "== python    : $PYTHON"

# ASan test binaries need the MSVC runtime DLLs next to them (handled by CMake
# POST_BUILD); the toolchain bin directory is still useful for the loader.
if [ -x "$VSWHERE" ]; then
    MSVC_BIN="$("$VSWHERE" -latest -products '*' -find 'VC\Tools\MSVC\*\bin\Hostx64\x64\cl.exe' 2>/dev/null | head -1)"
    if [ -n "$MSVC_BIN" ]; then export PATH="$(dirname "$MSVC_BIN"):$PATH"; fi
fi

SUMMARY="_logs/verification-summary.txt"
: > "$SUMMARY"
log() { echo "$@" | tee -a "$SUMMARY"; }
FAILED=0

run_config() { # name preset config builddir
    local name="$1" preset="$2" config="$3" dir="$4"
    log ""
    log "=== $name : configure + $config build ==="
    cmake --preset "$preset" -G "$NPIDE_CMAKE_GENERATOR" \
        -DNPIDE_PYTHON="$NPIDE_PYTHON" -DNPIDE_GRAMMAR_COMPRESS=ON \
        >> "_logs/verify_${name}_configure.log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ]; then log "CONFIGURE FAIL ($name)"; FAILED=1; return 1; fi
    cmake --build "$dir" --config "$config" --parallel > "_logs/verify_${name}_build.log" 2>&1
    rc=$?
    if [ $rc -ne 0 ]; then
        log "BUILD FAIL ($name) -> _logs/verify_${name}_build.log"
        grep -E "error [A-Z]+[0-9]+" "_logs/verify_${name}_build.log" | head -10 | tee -a "$SUMMARY"
        FAILED=1
        return 1
    fi
    log "BUILD OK ($name)"
    ctest --test-dir "$dir" -C "$config" --output-on-failure > "_logs/verify_${name}_ctest.log" 2>&1
    rc=$?
    log "CTEST $([ $rc -eq 0 ] && echo PASS || echo FAIL) ($name)"
    grep -E "tests passed|tests failed" "_logs/verify_${name}_ctest.log" | tail -2 | tee -a "$SUMMARY"
    if [ $rc -ne 0 ]; then
        FAILED=1
        grep -E "Failed|FAILED" "_logs/verify_${name}_ctest.log" | head -10 | tee -a "$SUMMARY"
    fi
    return $rc
}

log "=== v${PROJECT_VERSION} verification ($(date -u +%Y-%m-%dT%H:%M:%SZ)) ==="
run_config debug windows-x64-debug Debug build/debug
run_config release release-tests Release build/release
run_config asan windows-x64-asan RelWithDebInfo build/asan

DEBUG_EXE="build/debug/Debug/NotePadLiteIDE.exe"
RELEASE_EXE="build/release/Release/NotePadLiteIDE.exe"
GATE_RELEASE="$RELEASE_EXE"
if [ ! -f "$GATE_RELEASE" ]; then
    log "FAIL: release executable missing ($GATE_RELEASE)"
    FAILED=1
    GATE_RELEASE=""
fi
[ -f "$RELEASE_EXE" ] || RELEASE_EXE="$DEBUG_EXE"
[ -f "$DEBUG_EXE" ] || DEBUG_EXE="$RELEASE_EXE"

log ""
log "=== CLI contract (DOC-R4-01 / BR-69) ==="
if [ -f "$RELEASE_EXE" ]; then
    log "--print-version: $("$RELEASE_EXE" --print-version 2>&1 | head -1)"
    log "--print-help contains '${PROJECT_VERSION}': $("$RELEASE_EXE" --print-help 2>&1 | grep -c "${PROJECT_VERSION//./\.}")"
    log "--print-help contains '--open-shortcuts': $("$RELEASE_EXE" --print-help 2>&1 | grep -c 'open-shortcuts')"
fi

log ""
log "=== Executable size gate (SIZE-R8-01 / RAC-51) ==="
SIZE_LIMIT_BYTES=$((6500 * 1024))
if [ -n "$GATE_RELEASE" ]; then
    bytes=$(wc -c < "$GATE_RELEASE" | tr -d ' ')
    kb=$((bytes / 1024))
    if [ "$bytes" -le "$SIZE_LIMIT_BYTES" ]; then
        log "PASS release ${GATE_RELEASE}: ${kb} KB (<= 6500 KB)"
    else
        log "FAIL release ${GATE_RELEASE}: ${kb} KB (> 6500 KB gate)"; FAILED=1
    fi
fi
if [ -f "$DEBUG_EXE" ]; then
    bytes=$(wc -c < "$DEBUG_EXE" | tr -d ' ')
    log "INFO debug ${DEBUG_EXE}: $((bytes / 1024)) KB (debug images are not size-gated)"
fi

log ""
log "=== Config lifecycle self-check (RAC-19 / RAC-20 / RAC-21) ==="
if [ -f "$RELEASE_EXE" ]; then
    "$RELEASE_EXE" --self-test-config-lifecycle 2>&1 | tee -a "$SUMMARY" | head -3
    log "config-self-test exit=$?"
fi

log ""
log "=== Single-instance self-check (regression) ==="
if [ -f "$RELEASE_EXE" ]; then
    "$RELEASE_EXE" --self-test-single-instance 2>&1 | tee -a "$SUMMARY" | head -3
fi

log ""
log "=== Startup / memory (Release, --benchmark 3 samples) ==="
if [ -f "$RELEASE_EXE" ]; then
    for i in 1 2 3; do
        rm -rf "$(dirname "$RELEASE_EXE")/userdata"
        line="$("$RELEASE_EXE" --benchmark 2>/dev/null | grep NPIDE_BENCHMARK || true)"
        log "sample$i: $line"
    done
    rm -rf "$(dirname "$RELEASE_EXE")/userdata"
fi

log ""
log "=== GUI smoke matrix (debug switches, hidden windows) ==="
if [ -f "$DEBUG_EXE" ]; then
    gui() { # args...
        # Bounded direct run: a hidden Start-Process could never complete the
        # --smoke frame timer (no paints while hidden) and hung the whole run.
        taskkill /F /IM NotePadLiteIDE.exe >/dev/null 2>&1 || true
        # NOTE: $* (unquoted split) is intentional - callers pass one string such
        # as "--open-settings --smoke 4000" that must reach the app as separate
        # tokens, otherwise --smoke is never parsed and the window never exits.
        NPIDE_RENDERER=hwnd timeout 30 "$DEBUG_EXE" $* >/dev/null 2>&1
        local rc=$?
        log "smoke[$*]=$rc"
        if [ $rc -ne 0 ]; then FAILED=1; fi
    }
    gui "--smoke 4000"
    gui "--open-settings --smoke 4000"
    gui "--open-panel output --smoke 4000"
    gui "--open-panel problems --smoke 4000"
    gui "--open-panel search --smoke 4000"
    gui "--open-toolchain --smoke 4000"
    gui "--open-find --smoke 4000"
    gui "--menu-capture 0 --smoke 4000"
    gui "--self-test-single-instance"
    gui "--self-test-config-lifecycle"
else
    log "debug exe missing"
fi

log ""
log "=== Visual evidence v${PROJECT_VERSION} (DPI-aware PrintWindow matrix, pixel gates) ==="
if [ -f "$DEBUG_EXE" ]; then
    NPIDE_UI_EXE="$DEBUG_EXE" NPIDE_PYTHON="$PYTHON" bash tools/capture_v144_matrix.sh 2>&1 |
        tee -a "$SUMMARY" | grep -E "CAPTURED|FAIL|MATRIX ASSERTIONS|fold:|font dropdown:" | tail -40
    capture_rc=${PIPESTATUS[0]}
    log "capture matrix exit=$capture_rc"
    if [ "$capture_rc" -ne 0 ]; then FAILED=1; fi
else
    log "debug exe missing; screenshot matrix skipped"
fi

log ""
log "=== npide_bench retry (the vcvars comparison is host-load sensitive) ==="
BENCH_EXE="build/release/tests/Release/npide_bench.exe"
BENCH_OK=0
if [ -f "$BENCH_EXE" ]; then
    for attempt in 1 2 3; do
        if "$BENCH_EXE" > "_logs/verify_release_bench_retry${attempt}.log" 2>&1; then
            BENCH_OK=1
            log "bench retry $attempt: PASS"
            break
        fi
        failed_line=$(grep -m1 savedMs "_logs/verify_release_bench_retry${attempt}.log" | head -1)
        log "bench retry $attempt: FAIL (${failed_line})"
    done
    if [ "$BENCH_OK" -eq 0 ]; then
        log "bench retries exhausted: FAIL (see docs/ACCEPTANCE.md section 5.3)"
        FAILED=1
    fi
else
    log "npide_bench binary not found (bench retry skipped)"
fi

log ""
log "=== Packaged product E2E (RAC-51 / RAC-60 / RAC-19) ==="
STANDALONE_EXE="dist/NotePad-LiteIDE-${PROJECT_VERSION}-standalone/NotePadLiteIDE.exe"
if [ -f "$STANDALONE_EXE" ]; then
    E2E_DIR="_logs/e2e-standalone"
    rm -rf "$E2E_DIR"
    mkdir -p "$E2E_DIR"
    cp "$STANDALONE_EXE" "$E2E_DIR/"
    bytes=$(wc -c < "$E2E_DIR/NotePadLiteIDE.exe" | tr -d ' ')
    log "packaged exe: $((bytes / 1024)) KB"
    if [ "$bytes" -gt "$SIZE_LIMIT_BYTES" ]; then log "FAIL packaged exe size"; FAILED=1; fi
    rm -rf "$E2E_DIR/userdata"
    "$E2E_DIR/NotePadLiteIDE.exe" --portable --print-version 2>&1 | head -1 | tee -a "$SUMMARY"
    "$E2E_DIR/NotePadLiteIDE.exe" --portable --self-test-config-lifecycle > "$E2E_DIR/self-test.json" 2>&1
    log "self-test exit=$? output=$(head -1 "$E2E_DIR/self-test.json")"
    log "userdata/config.json exists: $([ -f "$E2E_DIR/userdata/config.json" ] && echo yes || echo no)"
    rm -rf "$E2E_DIR/userdata"
    "$E2E_DIR/NotePadLiteIDE.exe" --portable --open-settings --smoke 4000 > /dev/null 2>&1
    log "open-settings first-run exit=$?"
    log "config.json materialized by OpenSettings: $([ -f "$E2E_DIR/userdata/config.json" ] && echo yes || echo no)"
    rm -rf "$E2E_DIR/userdata"
    # The packaged product must really colour C# (the six/eight-review regression).
    # Capture it with the same isolated matrix configuration (font / theme / tree)
    # so the pixel gate is comparable with the development-build matrix.
    mkdir -p "$E2E_DIR/userdata"
    E2E_ROOT="$ROOT"
    if command -v cygpath >/dev/null 2>&1; then E2E_ROOT="$(cygpath -w "$ROOT")"; fi
    "$PYTHON" tools/gen_capture_config.py "$E2E_DIR/userdata/config.json" \
        "Soft Slate Dark" "$E2E_ROOT" >/dev/null
    "$PYTHON" tools/capture_window.py --exe "$E2E_DIR/NotePadLiteIDE.exe" \
        --out "_logs/e2e-standalone/packaged-demo-cs.png" --extra=--portable \
        --file "$ROOT/samples/demo.cs" --smoke-ms 6000 --delay-ms 2000 2>&1 | tail -2 | tee -a "$SUMMARY"
    if "$PYTHON" tools/check_highlight_colors.py "_logs/e2e-standalone/packaged-demo-cs.png"; then
        log "packaged demo.cs pixel gate: PASS"
        cp "_logs/e2e-standalone/packaged-demo-cs.png" docs/screenshots/v144-packaged-demo-cs.png
    # v1.4.4 (RAC-100..105): packaged live-agent E2E (untrusted/new-file/override/
    # column/dirty/over-limit/minimized/attach/clean-exit/network).
    if [ -f tools/live_agent_e2e.sh ]; then
        log "[e2e] live-agent gate (tools/live_agent_e2e.sh)"
        NPIDE_PYTHON="$PYTHON" bash tools/live_agent_e2e.sh 2>&1 | tee -a _logs/verification-summary.txt | tail -3
    fi
    else
        log "packaged demo.cs pixel gate: FAIL"; FAILED=1
    fi
    rm -rf "$E2E_DIR/userdata"
else
    log "packaged standalone payload not found (run tools/package.ps1 first)"
fi

log ""
log "=== dist cleanliness (DOC-R8-01) ==="
find dist -maxdepth 3 -type d -name userdata -exec rm -rf {} + 2>/dev/null || true
if [ -d dist ]; then
    junk=$(find dist -name userdata -o -name '*.log' 2>/dev/null | head -10)
    if [ -z "$junk" ]; then
        log "dist has no userdata/ or log residue: PASS"
    else
        log "dist residue found:"; echo "$junk" | tee -a "$SUMMARY"; FAILED=1
    fi
    [ -f "dist/SIZE-AND-CLEANLINESS-REPORT.txt" ] && log "size/cleanliness report present"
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
