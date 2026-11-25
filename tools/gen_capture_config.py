#!/usr/bin/env python3
"""Write the isolated portable config used by capture_v141_matrix.sh.

Generating the fixture with json.dumps guarantees that Windows path backslashes
are escaped legally; the previous shell here-doc emitted invalid JSON, which made
ConfigStore discard the whole file and silently invalidated theme screenshots
(DOC-R5-01).
"""
import json
import sys

target, theme, win_root = sys.argv[1], sys.argv[2], sys.argv[3]
samples = win_root.rstrip("\\/") + "\\samples\\"
config = {
    "appearance": {"themeName": theme},
    "editor": {"fontSize": 14, "overlayScrollbars": True},
    "app": {"restoreSession": False, "showFileTree": True},
    "recentFiles": [samples + name for name in
                    ("hello.cpp", "demo.lua", "config.jsonc", "broken.lua")],
    "window": {"width": 1240, "height": 820},
}
with open(target, "w", encoding="utf-8") as handle:
    json.dump(config, handle, ensure_ascii=False, indent=2)
print(f"WROTE {target} theme={theme}")
