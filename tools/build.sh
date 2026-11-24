# SPDX-License-Identifier: MIT
# Unified build / test entry point that auto-detects the installed Visual Studio
# generator and CMake instead of hard-coding a VS version (NFR-10 / BR-07).
#
#   tools/build.sh debug              -> Debug configure+build+ctest
#   tools/build.sh release            -> Release (portable layout) build+ctest
#   tools/build.sh standalone         -> strict single-exe Release build
#   tools/build.sh portable           -> portable green-package Release build
#   tools/build.sh asan               -> AddressSanitizer fuzz/unit build
#   add --no-test to skip ctest.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# ---------------------------------------------------------------- toolchain
VSWHERE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"

detect_generator() {
    if [ -n "${NPIDE_CMAKE_GENERATOR:-}" ]; then
        echo "$NPIDE_CMAKE_GENERATOR"
        return
    fi
    local major=""
    if [ -x "$VSWHERE" ]; then
        major="$("$VSWHERE" -latest -products '*' -property installationVersion 2>/dev/null | cut -d. -f1 || true)"
    fi
    case "$major" in
        18) echo "Visual Studio 18 2026" ;;
        17) echo "Visual Studio 17 2022" ;;
        16) echo "Visual Studio 16 2019" ;;
        *)
            # Fall back to the newest generator this CMake build knows about.
            local cmake_bin="${CMAKE_BIN:-cmake}"
            if "$cmake_bin" --help >/dev/null 2>&1; then
                local found
                found="$("$cmake_bin" --help 2>/dev/null | grep -oE 'Visual Studio ([0-9]+) [0-9]{4}' | head -1 || true)"
                if [ -n "$found" ]; then echo "$found"; return; fi
            fi
            echo "Ninja" ;;
    esac
}

find_cmake() {
    if [ -n "${CMAKE_BIN:-}" ] && [ -x "${CMAKE_BIN}" ]; then
        echo "${CMAKE_BIN}"; return
    fi
    if command -v cmake >/dev/null 2>&1; then command -v cmake; return; fi
    if [ -x "$VSWHERE" ]; then
        local from_vs
        from_vs="$("$VSWHERE" -latest -products '*' \
            -find 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' 2>/dev/null | head -1 || true)"
        if [ -n "$from_vs" ] && [ -x "$from_vs" ]; then echo "$from_vs"; return; fi
    fi
    echo "cmake"
}

CMAKE="$(find_cmake)"
export NPIDE_CMAKE_GENERATOR="$(detect_generator)"
export PATH="$(dirname "$CMAKE"):$PATH"
echo "== generator : $NPIDE_CMAKE_GENERATOR"
echo "== cmake     : $CMAKE"
echo "== cmake ver : $("$CMAKE" --version | head -1)"

# v1.3.0 (SR-17 / SIZE-R8-01): the Tree-sitter parse tables are compressed at
# build time and lazily inflated at runtime, which needs a Python 3 interpreter
# (core Python only, no third-party modules). Honour $NPIDE_PYTHON when set.
if [ -z "${NPIDE_PYTHON:-}" ]; then
    for candidate in python3 python; do
        if command -v "$candidate" >/dev/null 2>&1; then
            NPIDE_PYTHON="$(command -v "$candidate")"
            break
        fi
    done
fi
if [ -n "${NPIDE_PYTHON:-}" ]; then
    echo "== python    : $NPIDE_PYTHON"
    export NPIDE_PYTHON
else
    echo "== python    : (not found; configure will need -DNPIDE_PYTHON=... or -DNPIDE_GRAMMAR_COMPRESS=OFF)"
fi

MODE="${1:-debug}"
RUN_TESTS=1
for arg in "$@"; do
    [ "$arg" = "--no-test" ] && RUN_TESTS=0
done

case "$MODE" in
    debug)      PRESET=windows-x64-debug;   CONFIG=Debug;          BUILD_DIR=build/debug ;;
    release)    PRESET=release-tests;       CONFIG=Release;        BUILD_DIR=build/release ;;
    standalone) PRESET=release-standalone;  CONFIG=Release;        BUILD_DIR=build/release-standalone ;;
    portable)   PRESET=release-portable;    CONFIG=Release;        BUILD_DIR=build/release-portable ;;
    asan)       PRESET=windows-x64-asan;    CONFIG=RelWithDebInfo; BUILD_DIR=build/asan ;;
    *) echo "usage: tools/build.sh [debug|release|standalone|portable|asan] [--no-test]" >&2; exit 2 ;;
esac

echo "== configure ($PRESET)"
"$CMAKE" --preset "$PRESET" -G "$NPIDE_CMAKE_GENERATOR" ${NPIDE_PYTHON:+-DNPIDE_PYTHON="$NPIDE_PYTHON"}

echo "== build ($CONFIG)"
"$CMAKE" --build "$BUILD_DIR" --config "$CONFIG" --parallel

if [ "$RUN_TESTS" = 1 ] && [ -f "$BUILD_DIR/CTestTestfile.cmake" ]; then
    echo "== test ($CONFIG)"
    ctest --test-dir "$BUILD_DIR" -C "$CONFIG" --output-on-failure
fi

echo "== artifact"
ls -la "$BUILD_DIR/$CONFIG/NotePadLiteIDE.exe" 2>/dev/null || echo "(no exe in $BUILD_DIR)"
