#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Integration gate: compiles every module object target and the final exe,
# then runs all tests. Prints a per-module PASS/FAIL matrix used by the lead.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
if [ -z "${CMAKE_BIN_DIR:-}" ]; then
    if command -v cmake >/dev/null 2>&1; then
        CMAKE_BIN_DIR="$(dirname "$(command -v cmake)")"
    else
        for candidate in             "/d/VS2026/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"             "/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"; do
            [ -x "$candidate/cmake.exe" ] && CMAKE_BIN_DIR="$candidate" && break
        done
    fi
fi
if [ -z "${CMAKE_BIN_DIR:-}" ]; then echo "FAIL: cmake not found (set CMAKE_BIN_DIR=...)" >&2; exit 2; fi
CMAKE_DIR="$CMAKE_BIN_DIR"
export PATH="$CMAKE_DIR:$PATH"
cd "$ROOT"

CONFIG="${1:-Debug}"
BUILD_DIR="build/integration"
mkdir -p "$BUILD_DIR"

echo "== configure"
cmake -S . -B "$BUILD_DIR" -G "Visual Studio 18 2026" -A x64 \
    -DNPIDE_BUILD_TESTS=ON > "$BUILD_DIR/configure.log" 2>&1
if [ $? -ne 0 ]; then
    echo "CONFIGURE FAILED: see $BUILD_DIR/configure.log"
    tail -40 "$BUILD_DIR/configure.log"
    exit 1
fi

FAILED=0
MODULES=(npide_core_obj npide_security_obj npide_platform_obj npide_editor_obj npide_intel_obj npide_toolchain_obj npide_ui_obj NotePadLiteIDE)
for target in "${MODULES[@]}"; do
    log="$BUILD_DIR/build_${target}.log"
    if cmake --build "$BUILD_DIR" --config "$CONFIG" --target "$target" --parallel > "$log" 2>&1; then
        echo "  PASS  $target"
    else
        echo "  FAIL  $target   ($(grep -cE 'error [A-Z]+[0-9]+|error:' "$log") errors)  -> $log"
        FAILED=1
    fi
done

echo "== tests"
ctest --test-dir "$BUILD_DIR" -C "$CONFIG" --output-on-failure > "$BUILD_DIR/ctest.log" 2>&1
CTEST_RC=$?
tail -20 "$BUILD_DIR/ctest.log"
[ $CTEST_RC -ne 0 ] && FAILED=1

if [ $FAILED -eq 0 ]; then echo "INTEGRATION: PASS"; else echo "INTEGRATION: FAIL"; fi
exit $FAILED
