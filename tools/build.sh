#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Unified build / test entry point.
#   tools/build.sh debug            -> configure + build + ctest (Debug)
#   tools/build.sh release          -> configure + build + ctest (Release, LTO)
#   tools/build.sh asan             -> configure + build ASan test configuration
#   tools/build.sh debug --no-test  -> skip ctest
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CMAKE_DIR="/d/VS2026/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"
export PATH="$CMAKE_DIR:$PATH"
cd "$ROOT"

MODE="${1:-debug}"
RUN_TESTS=1
for arg in "$@"; do
    [ "$arg" = "--no-test" ] && RUN_TESTS=0
done

case "$MODE" in
    debug)   PRESET=windows-x64-debug;   CONFIG=Debug;        BUILD_DIR=build/debug ;;
    release) PRESET=windows-x64-release; CONFIG=Release;      BUILD_DIR=build/release ;;
    asan)    PRESET=windows-x64-asan;    CONFIG=RelWithDebInfo; BUILD_DIR=build/asan ;;
    *) echo "usage: tools/build.sh [debug|release|asan] [--no-test]" >&2; exit 2 ;;
esac

echo "== configure ($PRESET)"
cmake --preset "$PRESET"

echo "== build ($CONFIG)"
cmake --build "$BUILD_DIR" --config "$CONFIG" --parallel

if [ "$RUN_TESTS" = 1 ]; then
    echo "== test ($CONFIG)"
    ctest --test-dir "$BUILD_DIR" -C "$CONFIG" --output-on-failure
fi

echo "== artifact"
ls -la "$BUILD_DIR/$CONFIG/NotePadLiteIDE.exe" 2>/dev/null || true
