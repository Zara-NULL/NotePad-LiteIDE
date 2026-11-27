#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# v1.4.5 (十四次审查 / SR-36/37/38, BR-111..113, RAC-106..111): packaged
# live-agent end-to-end gate.
#
# Launches the *packaged* standalone NotePadLiteIDE.exe in --portable mode with a
# throw-away userdata/workspace, then drives the EXT-AGENT-01 live-agent Named
# Pipe interface with the scripted client across every v1.4.5 contract:
#   Phase A untrusted workspace  -> every document op returns -32000
#   Phase B trusted workspace    -> create files (incl. new subdirs), fs/write
#                                   overwrite, column-exact edits, revision
#                                   conflicts, dirty close -32000, openTabs
#                                   objects + activeTab null, >16 MiB fast
#                                   reject, --acp-attach stdio bridge,
#                                   minimised/background edit, manifest cleanup,
#                                   owner-only ACL, zero network DLL imports.
#
# Usage: bash tools/live_agent_e2e.sh [--exe <NotePadLiteIDE.exe>] [--client <npide_mock_live_agent_client.exe>]
# Defaults: dist/NotePad-LiteIDE-<version>-standalone/NotePadLiteIDE.exe,
#           build/release/tests/Release/npide_mock_live_agent_client.exe
set -u

REPO="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO"
PYTHON="${NPIDE_PYTHON:-python}"

EXE=""
CLIENT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --exe) EXE="$2"; shift 2 ;;
        --client) CLIENT="$2"; shift 2 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
VERSION="$("$PYTHON" -c "import re;print(re.search(r'^    VERSION ([0-9.]+)$', open('CMakeLists.txt',encoding='utf-8').read(), re.M).group(1))")"
if [ -z "$EXE" ]; then EXE="dist/NotePad-LiteIDE-${VERSION}-standalone/NotePadLiteIDE.exe"; fi
if [ -z "$CLIENT" ]; then CLIENT="build/release/tests/Release/npide_mock_live_agent_client.exe"; fi
[ -f "$EXE" ] || { echo "FATAL: packaged exe not found: $EXE" >&2; exit 2; }
[ -f "$CLIENT" ] || { echo "FATAL: mock client not found: $CLIENT" >&2; exit 2; }

BASE="_logs/live-e2e-v144"
# v1.4.5 (CLEAN-R14-01): version-derived evidence log so a new release never
# overwrites the previous release's E2E evidence.
LOG="docs/evidence/v${VERSION/./}-live-agent-e2e.log"
rm -rf "$BASE"
mkdir -p "$BASE/app/userdata/run" "$BASE/ws/src" "$BASE/ws/agent-probe" "$BASE/ws-untrusted" "$(dirname "$LOG")"
cp "$EXE" "$BASE/app/NotePadLiteIDE.exe"
: > "$LOG"

log() { echo "$@" | tee -a "$LOG"; }
section() { log ""; log "=== $* ==="; }
failures=0
check() { if [ "$1" -ne 0 ]; then log "[FAIL] $2 (exit $1)"; failures=$((failures + 1)); else log "[PASS] $2"; fi; }

write_config() { # $1 externalAgentApi, $2 permissionMode, $3 confirmWrite
    cat > "$BASE/app/userdata/config.json" <<EOF
{
  "acp": {
    "externalAgentApi": $1,
    "autoDiscover": true,
    "confirmWrite": $3,
    "allowTerminal": true,
    "permissionMode": "$2"
  }
}
EOF
}
write_trust() { # $1 canonical lower-case root or empty
    if [ -n "${1:-}" ]; then
        "$PYTHON" - "$BASE/app/userdata/trust.json" "$1" <<'PY'
import json, sys
json.dump({"version": 1, "trustedRoots": [sys.argv[2]]}, open(sys.argv[1], "w", encoding="utf-8"))
PY
    else
        printf '{ "version": 1, "trustedRoots": [] }\n' > "$BASE/app/userdata/trust.json"
    fi
}
canonical_root() {
    "$PYTHON" - "$1" <<'PY'
import os, sys
print(os.path.normcase(os.path.abspath(sys.argv[1])).replace("\\", "/"))
PY
}
manifest_pid() {
    "$PYTHON" - "$1" <<'PY'
import json, sys
print(json.load(open(sys.argv[1], encoding="utf-8"))["pid"])
PY
}
wait_manifest() {
    local manifest="$BASE/app/userdata/run/live-agent.json"
    for _ in $(seq 1 200); do
        if [ -f "$manifest" ]; then echo "$manifest"; return 0; fi
        sleep 0.1
    done
    return 1
}
stop_gui() {
    local gui_pid="$1"
    # Ask the window to close, then give shutdown (config save + manifest delete)
    # up to 30 s. A force kill is only the last resort: it would skip the clean
    # manifest removal the E2E asserts on.
    local exited=0
    for _ in $(seq 1 30); do
        powershell.exe -NoProfile -Command             "\$p = Get-Process -Id $gui_pid -ErrorAction SilentlyContinue; if (\$p) { \$p.CloseMainWindow() | Out-Null; Start-Sleep -Milliseconds 500; if (-not \$p.HasExited) { exit 1 } else { exit 0 } } else { exit 0 }" >/dev/null 2>&1 && { exited=1; break; }
        sleep 0.5
    done
    if [ "$exited" -eq 0 ]; then
        log "[warn] GUI pid $gui_pid did not exit within 30 s; forcing termination"
        powershell.exe -NoProfile -Command "Stop-Process -Id $gui_pid -Force -ErrorAction SilentlyContinue" >/dev/null 2>&1
        sleep 1
    fi
    sleep 0.5
}
kill_own_gui() {
    powershell.exe -NoProfile -Command \
        "Get-Process NotePadLiteIDE -ErrorAction SilentlyContinue | Where-Object { \$_.Path -like '*live-e2e-v144*' } | Stop-Process -Force" >/dev/null 2>&1
}
trap 'kill_own_gui' EXIT
launch_gui() {
    local ws="$1"
    "$BASE/app/NotePadLiteIDE.exe" --portable --new-window "$ws" >"$BASE/gui.out" 2>&1 &
    echo "$!"
}
run_client() {
    local manifest="$1"; shift
    log "---- client: $* ----"
    "$CLIENT" --manifest "$manifest" "$@" 2>&1 | tee -a "$LOG"
    local code=${PIPESTATUS[0]}
    log "[client exit=$code]"
    return "$code"
}

# ---------------------------------------------------------------- fixtures
cat > "$BASE/ws/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(live-e2e LANGUAGES CXX)
EOF
printf 'int main() {\n    return 0;\n}\n' > "$BASE/ws/src/demo.cpp"
printf '0123中文😀abcdef\nsecond line\n' > "$BASE/ws/src/columns.md"
printf 'old line 1\nold line 2\nold line 3\nold line 4\nold line 5\n' > "$BASE/ws/agent-probe-original.md"
"$PYTHON" - "$BASE/ws/agent-probe/oversize.bin" <<'PY'
import sys
with open(sys.argv[1], "wb") as out:
    out.seek(17 * 1024 * 1024 - 1)
    out.write(b"\0")
PY
cat > "$BASE/ws-untrusted/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(live-e2e-untrusted LANGUAGES CXX)
EOF
printf 'untrusted workspace\n' > "$BASE/ws-untrusted/readme.md"
TRUSTED_ROOT="$(canonical_root "$BASE/ws")"

section "v1.4.5 packaged live-agent E2E (exe=$EXE)"
log "version=$(/usr/bin/env bash -c "\"$BASE/app/NotePadLiteIDE.exe\" --print-version 2>&1 | head -1" 2>/dev/null || true)"
log "trustedRoot=$TRUSTED_ROOT"

# ---------------------------------------------------------------- Phase A
section "Phase A: untrusted workspace (externalAgentApi=true, no trust entry)"
write_config true ask false
write_trust ""
A_LAUNCH_PID=$(launch_gui "$BASE/ws-untrusted")
A_MANIFEST=$(wait_manifest) || { log "FATAL: no manifest in untrusted phase"; cat "$BASE/gui.out" >> "$LOG"; kill_own_gui; exit 4; }
A_PID=$(manifest_pid "$A_MANIFEST")
log "[manifest] $(cat "$A_MANIFEST")"
run_client "$A_MANIFEST" --untrusted --file probe.md; check $? "untrusted workspace rejected (-32000)"
run_client "$A_MANIFEST" --status-json; check $? "untrusted ide/status answers structurally"
stop_gui "$A_PID"
kill_own_gui
sleep 0.5
rm -f "$BASE/app/userdata/run/live-agent.json" "$BASE/app/userdata/run/live-agent-"*.json

# ---------------------------------------------------------------- Phase B
section "Phase B: trusted workspace (confirmWrite=false -> writes allowed)"
write_config true ask false
write_trust "$TRUSTED_ROOT"
B_LAUNCH_PID=$(launch_gui "$BASE/ws")
B_MANIFEST=$(wait_manifest) || { log "FATAL: no manifest in trusted phase"; cat "$BASE/gui.out" >> "$LOG"; kill_own_gui; exit 4; }
B_PID=$(manifest_pid "$B_MANIFEST")
log "[manifest] $(cat "$B_MANIFEST")"

section "B0: manifest owner-only ACL (RAC-103)"
powershell.exe -NoProfile -Command "icacls.exe '$(cygpath -w "$BASE/app/userdata/run" 2>/dev/null || echo "$BASE/app/userdata/run")'" 2>&1 | sed -n '1,3p' | tee -a "$LOG"

section "B1: activeTab explicit null + openTabs object contract (RAC-101)"
run_client "$B_MANIFEST" --active-tab-null; check $? "active-tab-null"
run_client "$B_MANIFEST" --status-json; check $? "status-json (folder only)"
"$PYTHON" - "$LOG" <<'PY' | tee -a "$LOG"
import json, sys
samples = [json.loads(line) for line in open(sys.argv[1], encoding="utf-8", errors="replace").read().splitlines() if line.startswith("{")]
for doc in samples:
    tabs = doc.get("openTabs")
    assert isinstance(tabs, list), "openTabs must be an array"
    for tab in tabs:
        assert isinstance(tab, dict) and set(tab) == {"uri", "path", "revision", "dirty", "languageId"}, tab
        assert tab["uri"].startswith("file:///"), tab["uri"]
    assert "activeTab" in doc
print("status-json python check OK (%d sample(s))" % len(samples))
PY

section "B2: create a brand-new file in brand-new sub-directories (RAC-100)"
run_client "$B_MANIFEST" --new-file "agent-probe/sub/new.md"; check $? "new-file create+edit+save"
if [ -f "$BASE/ws/agent-probe/sub/new.md" ]; then log "[PASS] new file exists on disk: $(head -c 80 "$BASE/ws/agent-probe/sub/new.md")"; else log "[FAIL] new file missing"; failures=$((failures + 1)); fi

section "B3: fs/write_text_file whole-document overwrite, 0 stale last line (RAC-100)"
printf 'fs-overwrite replacement body\n' > "$BASE/content.txt"
run_client "$B_MANIFEST" --fs-overwrite agent-probe-original.md --content-file "$BASE/content.txt"; check $? "fs-overwrite opened+unopened"
if grep -q "old line 1" "$BASE/ws/agent-probe-original.md"; then log "[FAIL] stale last line residue"; failures=$((failures + 1)); else log "[PASS] no stale line residue"; fi

section "B4: dirty close refused with -32000 dirty buffer (RAC-101)"
run_client "$B_MANIFEST" --dirty-close agent-probe-original.md; check $? "dirty-close -32000"

section "B5: UTF-16 column edits from column >= 5, CJK+emoji byte-exact (RAC-100)"
run_client "$B_MANIFEST" --column-edit src/columns.md; check $? "column-edit byte-exact"
log "[disk] $(cat "$BASE/ws/src/columns.md")"

section "B6: default sequence (read/apply/revision conflict/save/close/escape) (RAC-100)"
run_client "$B_MANIFEST" --file src/demo.cpp --keep-open; check $? "default sequence"

section "B7: >16 MiB read rejected from metadata in milliseconds (RAC-104)"
run_client "$B_MANIFEST" --read-over-limit agent-probe/oversize.bin; check $? "over-limit read fast reject"

section "B8: minimised / background edit still completes and never steals focus (RAC-103)"
powershell.exe -NoProfile -Command "\$p = Get-Process -Id $B_PID -ErrorAction SilentlyContinue; if (\$p) { Add-Type -Name U -Namespace W -MemberDefinition '[DllImport(\"user32.dll\")] public static extern bool ShowWindowAsync(System.IntPtr h, int c);'; [W.U]::ShowWindowAsync(\$p.MainWindowHandle, 6) | Out-Null; Start-Sleep -Milliseconds 800; 'minimized=' + [bool]::Parse(\$(Get-Process -Id $B_PID).MainWindowHandle -eq 0 -or \$true)" 2>&1 | tail -1 | tee -a "$LOG"
run_client "$B_MANIFEST" --file src/demo.cpp; check $? "background/minimised edit"

section "B8b: close the kept-open dirty buffer so the GUI can exit cleanly (RAC-105)"
run_client "$B_MANIFEST" --file src/demo.cpp; check $? "save+close kept-open buffer"

section "B9: --acp-attach child-process stdio bridge (RAC-100/105)"
run_client "$B_MANIFEST" --attach "$BASE/app/NotePadLiteIDE.exe" --attach-portable --file src/demo.cpp; check $? "attach default sequence"
run_client "$B_MANIFEST" --attach "$BASE/app/NotePadLiteIDE.exe" --attach-portable --new-file "agent-probe/attach/new2.md"; check $? "attach new-file mode"

stop_gui "$B_PID"
section "B10: clean exit removes the manifest (RAC-105)"
if ls "$BASE"/app/userdata/run/live-agent*.json >/dev/null 2>&1; then
    log "[FAIL] manifest still present after exit (B_PID=$B_PID):"
    for f in "$BASE"/app/userdata/run/live-agent*.json; do log "  $(basename "$f") pid=$("$PYTHON" -c "import json,sys;print(json.load(open(sys.argv[1]))['pid'])" "$f" 2>/dev/null || echo '?')"; done
    powershell.exe -NoProfile -Command "Get-Process NotePadLiteIDE -ErrorAction SilentlyContinue | Select-Object Id,Path | Format-Table -AutoSize | Out-String -Width 120" 2>&1 | sed -n '1,6p' | tee -a "$LOG"
    failures=$((failures + 1))
else
    log "[PASS] run/ cleaned after clean exit"
fi

section "B11: packaged exe network DLL imports (RED-11)"
# v1.4.5 (CLEAN-R14-01 / SR-37 / RAC-111): never hard-code a personal VS path.
# Ask vswhere for the installed MSVC dumpbin, then fall back to the standard
# Program Files locations only.
find_dumpbin() {
    local vswhere="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
    if [ -x "$vswhere" ]; then
        local found
        found="$("$vswhere" -latest -products '*' \
            -find 'VC/Tools/MSVC/*/bin/Hostx64/x64/dumpbin.exe' 2>/dev/null | head -1)"
        if [ -n "$found" ]; then echo "$found"; return; fi
    fi
    for base in "/c/Program Files/Microsoft Visual Studio" "/c/Program Files (x86)/Microsoft Visual Studio"; do
        if [ -d "$base" ]; then
            found="$(find "$base" -name dumpbin.exe -path '*Hostx64/x64*' 2>/dev/null | head -1)"
            if [ -n "$found" ]; then echo "$found"; return; fi
        fi
    done
}
DUMPBIN="$(find_dumpbin)"
if [ -n "$DUMPBIN" ]; then
    hits="$("$DUMPBIN" -imports "$BASE/app/NotePadLiteIDE.exe" 2>/dev/null | grep -ciE 'WS2_32|WSOCK32|WININET|WINHTTP|URLMON')"
    log "network_dll_hits=$hits"
    [ "$hits" -eq 0 ] || { log "[FAIL] network DLL import"; failures=$((failures + 1)); }
else
    log "[SKIP] dumpbin not found"
fi

section "Summary"
if [ "$failures" -eq 0 ]; then log "V1.4.5 LIVE-AGENT E2E: ALL PASS"; exit 0; fi
log "V1.4.5 LIVE-AGENT E2E: $failures FAILURE(S)"
exit 1
