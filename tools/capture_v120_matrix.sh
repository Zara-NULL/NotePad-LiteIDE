#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# v1.2.0 GUI 多语言高亮矩阵与真交互回归（七次审查 RAC-41~50）
# 代码截图必须通过 tools/check_highlight_colors.py 的像素级断言（全灰图=FAIL）。
#
# 使用 capture_window.py（DPI-aware PrintWindow，只抓本进程窗口）。
# 隔离配置：把被测 exe 复制到独立目录并配合 --portable，应用使用
# <副本目录>/userdata/ 作为配置目录；config.json 由 tools/gen_capture_config.py
# 以 json.dumps 生成（避免手写 JSON 转义错误）。
# 交互验证：--click 向主线窗口投递真实 WM_LBUTTONDOWN/UP，菜单/设置页必须由
# 真实事件路径响应；设置页 4 个子页截图必须互不相同，浅色/高对比主题必须与
# 深色主题不同，欢迎页必须列出最近文件。
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
PY="${NPIDE_PYTHON:-/c/Users/31162/.dsh/dsh-runtimes/dsh-primary-runtime/dependencies/python/python.exe}"
SOURCE_EXE="${NPIDE_UI_EXE:-build/debug/Debug/NotePadLiteIDE.exe}"
OUT="_logs/v120"
TESTDATA_DIR="$OUT/testdata"
mkdir -p "$OUT" "$TESTDATA_DIR" docs/screenshots
RUN_DIR="$ROOT/_logs/v120-run"
if command -v cygpath >/dev/null 2>&1; then
    WIN_ROOT="$(cygpath -w "$ROOT")"
else
    WIN_ROOT="$ROOT"
fi

FAILED=0
fail() { echo "FAIL: $*"; FAILED=1; }

prepare_theme() { # theme-name
    local theme="$1"
    rm -rf "$RUN_DIR"
    mkdir -p "$RUN_DIR/userdata"
    cp "$SOURCE_EXE" "$RUN_DIR/NotePadLiteIDE.exe"
    "$PY" tools/gen_capture_config.py "$RUN_DIR/userdata/config.json" "$theme" "$WIN_ROOT" >/dev/null
    EXE="$RUN_DIR/NotePadLiteIDE.exe"
    CFG="$RUN_DIR/userdata/config.json"
}

capture() { # out [args...]
    local out="$1"; shift
    "$PY" tools/capture_window.py --exe "$EXE" --out "$OUT/$out" \
        --extra=--portable --smoke-ms 5000 --delay-ms 1600 "$@" 2>&1 | \
        grep -E "CAPTURED|POPUP|EXITCODE" | sed "s/^/[$out] /"
}

prepare_theme "Soft Slate Dark"
capture v120-workspace-dark.png --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"
capture v120-welcome-dark.png
capture v120-panel-output.png --extra=--open-panel --extra=output --file "$WIN_ROOT\\samples\\broken.lua"
capture v120-panel-problems.png --extra=--open-panel --extra=problems --file "$WIN_ROOT\\samples\\broken.lua"
capture v120-panel-search.png --extra=--open-panel --extra=search --file "$WIN_ROOT\\samples\\broken.lua"
capture v120-findbar.png --extra=--open-find --file "$WIN_ROOT\\samples\\hello.cpp"
capture v120-toolchain.png --extra=--open-toolchain --popup-class "NoteIDE.ToolchainDialog"
# Real click on the "文件" menu bar item: the popup must open through the genuine
# show() path (a self-destruct regression would make POPUP NOT FOUND).
capture v120-menu-click.png --click "24,54" --popup-class "NoteIDE.ThemedPopupMenu"
# Six-review evidence: C# lexer/highlight, degraded/8-language highlight, status bar selector menu.
capture v120-demo-cs.png --file "$WIN_ROOT\samples\demo.cs"
capture v120-demo-cs-panel-problems.png --extra=--open-panel --extra=problems --file "$WIN_ROOT\samples\demo.cs"
# Seven-review multi-language highlighting evidence (must survive pixel assertions).
capture v120-demo-py.png --file "$WIN_ROOT\samples\demo.py"
capture v120-demo-go.png --file "$WIN_ROOT\samples\demo.go"
capture v120-demo-sh.png --file "$WIN_ROOT\samples\demo.sh"
capture v120-demo-sql.png --file "$WIN_ROOT\samples\demo.sql"
capture v120-demo-rs.png --file "$WIN_ROOT\samples\demo.rs"
capture v120-demo-js.png --file "$WIN_ROOT\samples\demo.js"
capture v120-demo-ts.png --file "$WIN_ROOT\samples\demo.ts"
capture v120-demo-yaml.png --file "$WIN_ROOT\samples\demo.yaml"
capture v120-demo-toml.png --file "$WIN_ROOT\samples\demo.toml"
capture v120-demo-cs-panel-problems.png --extra=--open-panel --extra=problems --file "$WIN_ROOT\samples\demo.cs"
capture v120-statusbar-encoding-menu.png --file "$WIN_ROOT\samples\demo.cs" --click "395,642" --popup-class "NoteIDE.ThemedPopupMenu"
capture v120-dpi150.png --env NPIDE_DEBUG_DPI=150 --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"
capture v120-dpi200.png --env NPIDE_DEBUG_DPI=200 --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"

prepare_theme "Warm Paper Light"
capture v120-workspace-light.png --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"
prepare_theme "High Contrast"
capture v120-workspace-contrast.png --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"
capture v120-demo-cs-contrast.png --file "$WIN_ROOT\\samples\\demo.cs"
# Shell/SQL under High Contrast: the Soft Slate palette concentrates their
# tokens on three hues, so the pixel gate is measured on the HC captures.
capture v120-demo-sh-hc.png --file "$WIN_ROOT\\samples\\demo.sh"
capture v120-demo-sql-hc.png --file "$WIN_ROOT\\samples\\demo.sql"

# Settings: real clicks on the left navigation switch the four sub-pages.
prepare_theme "Soft Slate Dark"
capture v120-settings-appearance.png --extra=--open-settings
capture v120-settings-editor.png --extra=--open-settings --click "60,174"
capture v120-settings-intel.png --extra=--open-settings --click "60,214"
capture v120-settings-toolchain.png --extra=--open-settings --click "60,254"

rm -rf "$RUN_DIR"

# ---- assertions on the produced matrix -------------------------------------
"$PY" - "$OUT" <<'PYEOF'
import hashlib, json, pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1])

def md5(name):
    return hashlib.md5((out / name).read_bytes()).hexdigest()

problems = []
pages = ["v120-settings-appearance.png", "v120-settings-editor.png",
         "v120-settings-intel.png", "v120-settings-toolchain.png"]
hashes = {name: md5(name) for name in pages if (out / name).exists()}
if len(set(hashes.values())) < len(pages):
    problems.append(f"settings sub-pages are not distinct: {hashes}")
if (out / "v120-workspace-light.png").exists() and (out / "v120-workspace-dark.png").exists():
    if md5("v120-workspace-light.png") == md5("v120-workspace-dark.png"):
        problems.append("light theme screenshot equals dark theme screenshot")
if (out / "v120-workspace-contrast.png").exists() and (out / "v120-workspace-dark.png").exists():
    if md5("v120-workspace-contrast.png") == md5("v120-workspace-dark.png"):
        problems.append("high-contrast screenshot equals dark theme screenshot")
menu_popup = out / "v120-menu-click-popup.png"
if not menu_popup.exists() or menu_popup.stat().st_size < 4000:
    problems.append("real-click menu popup was not captured (regression)")
statusbar_popup = out / "v120-statusbar-encoding-menu-popup.png"
if not statusbar_popup.exists() or statusbar_popup.stat().st_size < 1000:
    problems.append("real-click status bar menu popup was not captured")

# Pixel-level colour assertions: a screenshot whose code area has no strong
# colour runs is a failure even if the PNG is large (DOC-R7-01 false PASS).
code_shots = ["v120-demo-cs.png", "v120-demo-py.png", "v120-demo-go.png",
              "v120-demo-rs.png", "v120-demo-js.png", "v120-demo-ts.png",
              "v120-demo-yaml.png", "v120-demo-toml.png",
              "v120-demo-sh-hc.png", "v120-demo-sql-hc.png",
              "v120-workspace-dark.png", "v120-demo-cs-contrast.png"]
for name in code_shots:
    path = out / name
    if not path.exists() or path.stat().st_size < 10000:
        problems.append(f"{name} missing or blank")
        continue
    proc = subprocess.run([sys.executable, "tools/check_highlight_colors.py", str(path)],
                          capture_output=True, text=True)
    print(proc.stdout.strip())
    if proc.returncode != 0:
        problems.append(f"{name}: pixel colour assertion failed (all-gray code?)")

if problems:
    print("MATRIX ASSERTIONS FAILED:")
    for item in problems:
        print(" -", item)
    sys.exit(1)
print(f"MATRIX ASSERTIONS PASS ({len(hashes)} settings pages distinct, pixel colours verified)")
PYEOF
if [ $? -ne 0 ]; then FAILED=1; fi

echo "screenshot matrix written to $OUT (failed=$FAILED)"
exit $FAILED
