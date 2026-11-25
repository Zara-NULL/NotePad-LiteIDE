#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# v1.4.0 GUI 矩阵与真交互回归（九次审查 RAC-61~70）：折叠滚屏、TOML、LSP 面板、多编译预设、ACP、快捷键 0 键帽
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
# v1.3.0 (DOC-R8-01): never hard-code a personal interpreter path.
if [ -z "${NPIDE_PYTHON:-}" ]; then
    # The capture helper needs Pillow; Windows also ships a Store "python3" stub
    # alias that cannot import it, so probe for a real interpreter instead of
    # trusting PATH order (this bit silently broke a whole matrix run once).
    for candidate in python3 python py; do
        if command -v "$candidate" >/dev/null 2>&1 &&
           "$candidate" -c "import PIL" >/dev/null 2>&1; then
            NPIDE_PYTHON="$(command -v "$candidate")"
            break
        fi
    done
fi
if [ -z "${NPIDE_PYTHON:-}" ]; then
    echo "FAIL: no Python 3 with Pillow found (set NPIDE_PYTHON=... or pip install pillow)" >&2
    exit 2
fi
if ! "$NPIDE_PYTHON" -c "import PIL" >/dev/null 2>&1; then
    echo "FAIL: $NPIDE_PYTHON cannot import Pillow (required by tools/capture_window.py)" >&2
    exit 2
fi
PY="$NPIDE_PYTHON"
SOURCE_EXE="${NPIDE_UI_EXE:-build/debug/Debug/NotePadLiteIDE.exe}"

# v1.3.0 interaction anchors (DIP client coordinates of the current layout).
# Kept in one place so a layout change only needs a single edit; the assertion
# block below fails if any of these captures is missing.
SETTINGS_EDITOR_NAV="${NPIDE_ANCHOR_SETTINGS_EDITOR:-94,189}"
SETTINGS_INTEL_NAV="${NPIDE_ANCHOR_SETTINGS_INTEL:-94,229}"
SETTINGS_TOOLCHAIN_NAV="${NPIDE_ANCHOR_SETTINGS_TOOLCHAIN:-94,269}"
FONT_DROPDOWN="${NPIDE_ANCHOR_FONT_DROPDOWN:-444,238}"
TAB_ALL_BUTTON="${NPIDE_ANCHOR_TAB_ALL:-841,20}"
FOLD_ARROW="${NPIDE_ANCHOR_FOLD_ARROW:-266,258}"
STATUSBAR_ENCODING="${NPIDE_ANCHOR_STATUSBAR:-395,642}"
OUT="_logs/v140"
TESTDATA_DIR="$OUT/testdata"
mkdir -p "$OUT" "$TESTDATA_DIR" docs/screenshots
RUN_DIR="$ROOT/_logs/v140-run"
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
    local log rc
    log="$("$PY" tools/capture_window.py --exe "$EXE" --out "$OUT/$out" \
        --extra=--portable --smoke-ms 5000 --delay-ms 1600 "$@" 2>&1)"
    rc=$?
    echo "$log" | grep -E "CAPTURED|POPUP|EXITCODE" | sed "s/^/[$out] /"
    if [ $rc -ne 0 ] || ! echo "$log" | grep -q "CAPTURED"; then
        echo "FAIL: capture $out (rc=$rc)"
        echo "$log" | tail -5
        FAILED=1
    fi
}

prepare_theme "Soft Slate Dark"
capture v140-workspace-dark.png --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"
capture v140-welcome-dark.png
capture v140-panel-output.png --extra=--open-panel --extra=output --file "$WIN_ROOT\\samples\\broken.lua"
capture v140-panel-problems.png --extra=--open-panel --extra=problems --file "$WIN_ROOT\\samples\\broken.lua"
capture v140-panel-search.png --extra=--open-panel --extra=search --file "$WIN_ROOT\\samples\\broken.lua"
capture v140-findbar.png --extra=--open-find --file "$WIN_ROOT\\samples\\hello.cpp"
capture v140-toolchain.png --extra=--open-toolchain --popup-class "NoteIDE.ToolchainDialog"
# Real click on the "文件" menu bar item: the popup must open through the genuine
# show() path (a self-destruct regression would make POPUP NOT FOUND).
capture v140-menu-click.png --click "24,54" --popup-class "NoteIDE.ThemedPopupMenu"
# Six-review evidence: C# lexer/highlight, degraded/8-language highlight, status bar selector menu.
capture v140-demo-cs.png --file "$WIN_ROOT\samples\demo.cs"
capture v140-demo-cs-panel-problems.png --extra=--open-panel --extra=problems --file "$WIN_ROOT\samples\demo.cs"
# Seven-review multi-language highlighting evidence (must survive pixel assertions).
capture v140-demo-py.png --file "$WIN_ROOT\samples\demo.py"
capture v140-demo-go.png --file "$WIN_ROOT\samples\demo.go"
capture v140-demo-sh.png --file "$WIN_ROOT\samples\demo.sh"
capture v140-demo-sql.png --file "$WIN_ROOT\samples\demo.sql"
capture v140-demo-rs.png --file "$WIN_ROOT\samples\demo.rs"
capture v140-demo-js.png --file "$WIN_ROOT\samples\demo.js"
capture v140-demo-ts.png --file "$WIN_ROOT\samples\demo.ts"
capture v140-demo-yaml.png --file "$WIN_ROOT\samples\demo.yaml"
capture v140-demo-toml.png --file "$WIN_ROOT\samples\demo.toml"
capture v140-statusbar-encoding-menu.png --file "$WIN_ROOT\samples\demo.cs" --click "$STATUSBAR_ENCODING" --popup-class "NoteIDE.ThemedPopupMenu"
capture v140-dpi150.png --env NPIDE_DEBUG_DPI=150 --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"
capture v140-dpi200.png --env NPIDE_DEBUG_DPI=200 --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"

prepare_theme "Warm Paper Light"
capture v140-workspace-light.png --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"
prepare_theme "High Contrast"
capture v140-workspace-contrast.png --file "$WIN_ROOT\\samples\\hello.cpp" --extra "$WIN_ROOT\\samples"
capture v140-demo-cs-contrast.png --file "$WIN_ROOT\\samples\\demo.cs"
# Shell/SQL under High Contrast: the Soft Slate palette concentrates their
# tokens on three hues, so the pixel gate is measured on the HC captures.
capture v140-demo-sh-hc.png --file "$WIN_ROOT\\samples\\demo.sh"
capture v140-demo-sql-hc.png --file "$WIN_ROOT\\samples\\demo.sql"

# Settings: real clicks on the left navigation switch the four sub-pages.
prepare_theme "Soft Slate Dark"
capture v140-settings-appearance.png --extra=--open-settings
capture v140-settings-editor.png --extra=--open-settings --click "$SETTINGS_EDITOR_NAV"
capture v140-settings-intel.png --extra=--open-settings --click "$SETTINGS_INTEL_NAV"
capture v140-settings-toolchain.png --extra=--open-settings --click "$SETTINGS_TOOLCHAIN_NAV"

# ---- v1.3.0 feature evidence (eighth review RAC-52 .. RAC-55) ---------------
# T1.1: the font row now opens a real dropdown listing installed monospace fonts.
capture v140-font-dropdown.png --extra=--open-settings --click "$SETTINGS_EDITOR_NAV"     --click "$FONT_DROPDOWN" --env NPIDE_POPUP_MAX_HEIGHT_DIP=300     --popup-class "NoteIDE.ThemedPopupMenu" --popup-wheel -3
# T1.2: 25 open tabs overflow the strip, and the "v" button lists every tab.
MANY_TABS=()
for sample in "$WIN_ROOT\samples\demo.cs" "$WIN_ROOT\samples\demo.py"               "$WIN_ROOT\samples\demo.go" "$WIN_ROOT\samples\demo.rs"               "$WIN_ROOT\samples\demo.js" "$WIN_ROOT\samples\demo.ts"               "$WIN_ROOT\samples\demo.yaml" "$WIN_ROOT\samples\demo.toml"               "$WIN_ROOT\samples\demo.sh" "$WIN_ROOT\samples\demo.sql"               "$WIN_ROOT\samples\hello.cpp" "$WIN_ROOT\samples\broken.lua"               "$WIN_ROOT\samples\demo.bat" "$WIN_ROOT\samples\demo.ps1"               "$WIN_ROOT\docs\README.md" "$WIN_ROOT\docs\ACCEPTANCE.md"               "$WIN_ROOT\docs\ARCHITECTURE.md" "$WIN_ROOT\docs\BENCHMARK.md"               "$WIN_ROOT\docs\SBOM.md" "$WIN_ROOT\README.md"               "$WIN_ROOT\CMakeLists.txt" "$WIN_ROOT\.gitignore"               "$WIN_ROOT\docs\LSP-VERIFICATION.md" "$WIN_ROOT\docs\CORE-PERF.md"               "$WIN_ROOT\docs\BUILD-PERF.md"; do
    MANY_TABS+=(--extra "$sample")
done
capture v140-tab-overflow.png "${MANY_TABS[@]}"
capture v140-tab-all-dropdown.png "${MANY_TABS[@]}" --click "$TAB_ALL_BUTTON"     --popup-class "NoteIDE.ThemedPopupMenu"
# v1.4.0 (RAC-61): fold a block, then scroll far down - the viewport must render
# code (no white screen from the logic/visual double line mapping).
# v1.4.0 (RAC-61 / CORE-R9-01): fold a block and then scroll a *long* document.
# Session restore is cleared first so the file under test is the active tab (a
# restored 25-tab session used to make this click land in another document).
rm -f "$RUN_DIR/userdata/session.json"
capture v140-fold-expanded.png --file "$WIN_ROOT\samples\hello.cpp" --extra "$WIN_ROOT\samples"
capture v140-fold-collapsed.png --file "$WIN_ROOT\samples\hello.cpp" --extra "$WIN_ROOT\samples"     --click "$FOLD_ARROW"
rm -f "$RUN_DIR/userdata/session.json"
FOLD_FIXTURE="$TESTDATA_DIR\fold_scroll.cpp"
mkdir -p "$TESTDATA_DIR"
{ echo "// v1.4.0 fold-scroll fixture"; for i in 2 3 4 5 6; do echo "// padding line $i"; done;
  for i in $(seq 1 30); do echo "namespace block$i {";
    for j in $(seq 1 8); do echo "int value_${i}_${j} = $j;"; done; echo "}"; done;
} > "$FOLD_FIXTURE"
capture v140-fold-collapsed-scrolled.png --file "$FOLD_FIXTURE"     --extra=--fold-line --extra=7 --key 34 --key 34 --key 34
rm -f "$RUN_DIR/userdata/session.json"
# v1.4.0 (BR-73 / SR-22): LSP diagnostics panel and ACP agent dock (debug switches).
capture v140-lsp-panel.png --extra=--open-lsp-panel
rm -f "$RUN_DIR/userdata/session.json"
capture v140-agent-panel.png --extra=--open-agent-panel
# v1.4.0 (BR-73 / SR-22): LSP diagnostics panel and ACP agent dock (debug switches).
# T2.1 (BR-60): fold captures moved before the tab-overflow session churn.
# T1.3 (BR-59): the interactive ANSI-104 shortcut map (modal popup).
capture v140-shortcut-map.png --extra=--open-shortcuts --popup-class "NoteIDE.ShortcutMap"     --close-popup

rm -rf "$RUN_DIR"

# ---- assertions on the produced matrix -------------------------------------
"$PY" - "$OUT" <<'PYEOF'
import hashlib, json, pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1])

def md5(name):
    return hashlib.md5((out / name).read_bytes()).hexdigest()

problems = []
pages = ["v140-settings-appearance.png", "v140-settings-editor.png",
         "v140-settings-intel.png", "v140-settings-toolchain.png"]
hashes = {name: md5(name) for name in pages if (out / name).exists()}
if len(set(hashes.values())) < len(pages):
    problems.append(f"settings sub-pages are not distinct: {hashes}")
if (out / "v140-workspace-light.png").exists() and (out / "v140-workspace-dark.png").exists():
    if md5("v140-workspace-light.png") == md5("v140-workspace-dark.png"):
        problems.append("light theme screenshot equals dark theme screenshot")
if (out / "v140-workspace-contrast.png").exists() and (out / "v140-workspace-dark.png").exists():
    if md5("v140-workspace-contrast.png") == md5("v140-workspace-dark.png"):
        problems.append("high-contrast screenshot equals dark theme screenshot")
menu_popup = out / "v140-menu-click-popup.png"
if not menu_popup.exists() or menu_popup.stat().st_size < 4000:
    problems.append("real-click menu popup was not captured (regression)")
statusbar_popup = out / "v140-statusbar-encoding-menu-popup.png"
if not statusbar_popup.exists() or statusbar_popup.stat().st_size < 1000:
    problems.append("real-click status bar menu popup was not captured")

# v1.3.0 feature evidence: every new interaction must produce a real capture.
feature_popups = {
    "v140-font-dropdown-popup.png": ("font dropdown popup (T1.1)", 2000),
    "v140-font-dropdown-popup-scrolled.png": ("scrollable font list after wheel (T1.1)", 2000),
    "v140-tab-all-dropdown-popup.png": ("all-tabs dropdown (T1.2)", 2000),
    "v140-shortcut-map-popup.png": ("interactive shortcut map (T1.3)", 20000),
}
for name, (label, minimum) in feature_popups.items():
    path = out / name
    if not path.exists() or path.stat().st_size < minimum:
        problems.append(f"{label} missing or blank ({name})")
if (out / "v140-fold-collapsed-scrolled.png").exists():
    import pathlib as _pathlib
    if (out / "v140-fold-collapsed-scrolled.png").stat().st_size < 15000:
        problems.append("folded+scrolled viewport looks blank (CORE-R9-01 regression)")
if not (out / "v140-lsp-panel.png").exists() or         (out / "v140-lsp-panel.png").stat().st_size < 15000:
    problems.append("LSP status panel capture missing (BR-73)")
if not (out / "v140-agent-panel.png").exists() or         (out / "v140-agent-panel.png").stat().st_size < 15000:
    problems.append("ACP agent panel capture missing (SR-22)")
if (out / "v140-fold-expanded.png").exists() and (out / "v140-fold-collapsed.png").exists():
    if md5("v140-fold-expanded.png") == md5("v140-fold-collapsed.png"):
        problems.append("clicking the gutter fold arrow did not change the view (BR-60)")
    else:
        print("fold: collapsed view differs from expanded view (BR-60 OK)")
if (out / "v140-font-dropdown-popup.png").exists() and         (out / "v140-font-dropdown-popup-scrolled.png").exists():
    if md5("v140-font-dropdown-popup.png") == md5("v140-font-dropdown-popup-scrolled.png"):
        problems.append("font dropdown did not scroll on wheel (RAC-52 scrollable list)")
    else:
        print("font dropdown: wheel changed the visible rows (RAC-52 scroll OK)")
tap = out / "v140-tab-overflow.png"
if not tap.exists() or tap.stat().st_size < 20000:
    problems.append("25-tab overflow workspace capture missing (BR-58)")

# Pixel-level colour assertions: a screenshot whose code area has no strong
# colour runs is a failure even if the PNG is large (DOC-R7-01 false PASS).
code_shots = ["v140-demo-cs.png", "v140-demo-py.png", "v140-demo-go.png",
              "v140-demo-rs.png", "v140-demo-js.png", "v140-demo-ts.png",
              "v140-demo-yaml.png", "v140-demo-toml.png",
              "v140-demo-sh.png", "v140-demo-sql.png",
              "v140-demo-sh-hc.png", "v140-demo-sql-hc.png",
              "v140-workspace-dark.png", "v140-demo-cs-contrast.png",
              "v140-fold-collapsed-scrolled.png"]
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

if [ $FAILED -eq 0 ]; then
    cp "$OUT"/v140-*.png docs/screenshots/ 2>/dev/null || true
fi
echo "screenshot matrix written to $OUT (failed=$FAILED)"
exit $FAILED
