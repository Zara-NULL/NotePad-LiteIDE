#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Offline dependency vendoring for NotePad-LiteIDE (SB-L05: pinned tag + SHA256).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CACHE="$ROOT/_cache"
TP="$ROOT/third_party"
LOCK="$ROOT/cmake/Dependencies.lock"
mkdir -p "$CACHE" "$TP" "$(dirname "$LOCK")"
: > "$LOCK"

fetch() { # name url
  local name="$1" url="$2"
  local out="$CACHE/$name.tar.gz"
  if [ ! -s "$out" ]; then
    echo "== download $name"
    curl -fsSL --retry 3 --retry-delay 2 -m 300 -o "$out" "$url"
  fi
  local hash
  hash="$(sha256sum "$out" | cut -d' ' -f1)"
  echo "$name sha256=$hash url=$url" >> "$LOCK"
  echo "$name $hash"
}

extract() { # name subdir dest
  local name="$1" sub="$2" dest="$3"
  rm -rf "$dest"
  mkdir -p "$dest"
  tar -xzf "$CACHE/$name.tar.gz" -C "$dest" --strip-components=1 ${sub:+"--wildcards" "$sub"}
  if [ -z "$sub" ]; then
    # flatten single top-level dir
    local top
    top="$(ls -A "$dest" | head -1)"
    if [ -d "$dest/$top" ] && [ "$(ls -A "$dest" | wc -l)" -eq 1 ]; then
      mv "$dest/$top"/* "$dest/$top"/.[!.]* "$dest"/ 2>/dev/null || true
      rmdir "$dest/$top"
    fi
  fi
}

echo "### tree-sitter runtime"
fetch tree-sitter "https://codeload.github.com/tree-sitter/tree-sitter/tar.gz/refs/tags/v0.25.10"
extract tree-sitter "" "$TP/tree-sitter"

echo "### grammars"
# name repo tag sub-for-extract
while read -r name url sub; do
  echo "-- grammar $name"
  fetch "$name" "$url"
  extract "$name" "$sub" "$TP/grammars/$name"
done <<'EOF'
tree-sitter-c https://codeload.github.com/tree-sitter/tree-sitter-c/tar.gz/refs/tags/v0.24.2
tree-sitter-cpp https://codeload.github.com/tree-sitter/tree-sitter-cpp/tar.gz/refs/tags/v0.23.4
tree-sitter-lua https://codeload.github.com/tree-sitter-grammars/tree-sitter-lua/tar.gz/refs/tags/v0.5.0
tree-sitter-json https://codeload.github.com/tree-sitter/tree-sitter-json/tar.gz/refs/tags/v0.24.8
tree-sitter-cmake https://codeload.github.com/uyha/tree-sitter-cmake/tar.gz/refs/tags/v0.7.6
tree-sitter-powershell https://codeload.github.com/airbus-cert/tree-sitter-powershell/tar.gz/refs/tags/v0.26.6
tree-sitter-batch https://codeload.github.com/wharflab/tree-sitter-batch/tar.gz/refs/tags/v0.11.1
EOF

echo "-- grammar markdown (block+inline)"
fetch tree-sitter-markdown "https://codeload.github.com/tree-sitter-grammars/tree-sitter-markdown/tar.gz/refs/tags/v0.5.4"
extract tree-sitter-markdown "*/tree-sitter-markdown/*" "$TP/grammars/tree-sitter-markdown"
extract tree-sitter-markdown "*/tree-sitter-markdown-inline/*" "$TP/grammars/tree-sitter-markdown-inline"

echo "### nlohmann/json"
fetch nlohmann_json "https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0"
extract nlohmann_json "" "$TP/nlohmann_json"
mkdir -p "$TP/nlohmann_json/include/nlohmann"
cp "$TP/nlohmann_json/single_include/nlohmann/json.hpp" "$TP/nlohmann_json/include/nlohmann/json.hpp"

echo "### Catch2"
fetch catch2 "https://codeload.github.com/catchorg/Catch2/tar.gz/refs/tags/v3.8.1"
extract catch2 "" "$TP/catch2"
mkdir -p "$TP/catch2/amalgamated"
cp "$TP/catch2/extras/catch_amalgamated.hpp" "$TP/catch2/extras/catch_amalgamated.cpp" "$TP/catch2/amalgamated/"

echo "### PCRE2"
fetch pcre2 "https://codeload.github.com/PCRE2Project/pcre2/tar.gz/refs/tags/pcre2-10.45"
extract pcre2 "" "$TP/pcre2"

echo
echo "=== licenses ==="
for d in "$TP"/*/ "$TP"/grammars/*/; do
  n="$(basename "$d")"
  found="$(find "$d" -maxdepth 2 \( -iname 'LICENSE*' -o -iname 'COPYING*' -o -iname 'LICENCE*' \) | head -1)"
  if [ -n "$found" ]; then echo "$n -> ${found#$ROOT/}"; else echo "$n -> MISSING"; fi
done
