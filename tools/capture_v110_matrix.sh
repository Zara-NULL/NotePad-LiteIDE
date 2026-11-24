#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# v1.1.0 GUI 美化专项截图矩阵（GUI-AC-01..12 证据）。
# 使用 capture_window.py（DPI-aware PrintWindow，只抓本进程窗口，不采集桌面）。
#
# 隔离配置：把被测 exe 复制到独立目录并配合 `--portable`，应用会使用
# `<副本目录>/userdata/` 作为配置目录，从而按主题注入 config.json，完全不影响
# 用户真实 %APPDATA%。旧版通过 APPDATA 环境变量注入在 MSYS 下会因路径格式失效。
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
PY="${NPIDE_PYTHON:-/c/Users/31162/.dsh/dsh-runtimes/dsh-primary-runtime/dependencies/python/python.exe}"
SOURCE_EXE="${NPIDE_UI_EXE:-build/debug/Debug/NotePadLiteIDE.exe}"
OUT="_logs/v110"
mkdir -p "$OUT" docs/screenshots
RUN_DIR="$ROOT/_logs/v110-run"
# Windows-style paths for the CLI arguments (the app is a native Win32 binary).
if command -v cygpath >/dev/null 2>&1; then
    WIN_ROOT="$(cygpath -w "$ROOT")"
else
    WIN_ROOT="$ROOT"
fi
WIN_ROOT="${WIN_ROOT//\//}"

prepare_theme() { # theme-slug theme-name
    local slug="$1" theme="$2"
    rm -rf "$RUN_DIR"
    mkdir -p "$RUN_DIR/userdata"
    cp "$SOURCE_EXE" "$RUN_DIR/NotePadLiteIDE.exe"
    cat > "$RUN_DIR/userdata/config.json" <<EOF
{"appearance":{"themeName":"$theme"},"editor":{"fontSize":14},"app":{"restoreSession":false,"showFileTree":true},
 "recentFiles":["$WIN_ROOT\samples\hello.cpp","$WIN_ROOT\samples\demo.lua","$WIN_ROOT\samples\config.jsonc","$WIN_ROOT\samples\broken.lua"],
 "window":{"width":1240,"height":820}}
EOF
    EXE="$RUN_DIR/NotePadLiteIDE.exe"
}

capture() { # out [args...]
    local out="$1"; shift
    "$PY" tools/capture_window.py --exe "$EXE" --out "$OUT/$out" \
        --extra=--portable --smoke-ms 5000 --delay-ms 1600 "$@" 2>&1 | \
        grep -E "CAPTURED|POPUP|EXITCODE" | sed "s/^/[$out] /"
}

prepare_theme dark "Soft Slate Dark"
capture v110-workspace-dark.png --file "$WIN_ROOT\samples\hello.cpp" --extra "$WIN_ROOT\samples"
prepare_theme dark "Soft Slate Dark"
capture v110-welcome-dark.png
prepare_theme dark "Soft Slate Dark"
capture v110-panel-output.png --extra=--open-panel --extra=output --file "$WIN_ROOT\samples\broken.lua"
capture v110-panel-problems.png --extra=--open-panel --extra=problems --file "$WIN_ROOT\samples\broken.lua"
capture v110-panel-search.png --extra=--open-panel --extra=search --file "$WIN_ROOT\samples\broken.lua"
capture v110-findbar.png --extra=--open-find --file "$WIN_ROOT\samples\hello.cpp"
capture v110-toolchain.png --extra=--open-toolchain --popup-class "NoteIDE.ToolchainDialog"
capture v110-menu-dark.png --extra=--menu-capture --extra=0 --popup-class "NoteIDE.ThemedPopupMenu"
capture v110-dpi150.png --env NPIDE_DEBUG_DPI=150 --file "$WIN_ROOT\samples\hello.cpp" --extra "$WIN_ROOT\samples"
capture v110-dpi200.png --env NPIDE_DEBUG_DPI=200 --file "$WIN_ROOT\samples\hello.cpp" --extra "$WIN_ROOT\samples"

prepare_theme light "Warm Paper Light"
capture v110-workspace-light.png --file "$WIN_ROOT\samples\hello.cpp" --extra "$WIN_ROOT\samples"
prepare_theme contrast "High Contrast"
capture v110-workspace-contrast.png --file "$WIN_ROOT\samples\hello.cpp" --extra "$WIN_ROOT\samples"

prepare_theme dark "Soft Slate Dark"
capture v110-settings-appearance.png --extra=--open-settings
capture v110-settings-editor.png --extra=--open-settings --click "60,215"
capture v110-settings-intel.png --extra=--open-settings --click "60,256"
capture v110-settings-toolchain.png --extra=--open-settings --click "60,297"

rm -rf "$RUN_DIR"
echo "screenshot matrix written to $OUT"
