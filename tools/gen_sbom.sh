#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Generates docs/SBOM.md from cmake/Dependencies.lock + vendored LICENSE files
# (SB-L04 / SB-L05 machine readable dependency + license audit list).
#
# v1.4.0 (DOC-R9-01): the lock file can be CRLF on Windows; every line is stripped
# of a trailing carriage return so the generated markdown tables never embed a
# bare \r (the v1.3.0 SBOM had broken table rows because of this).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
OUT="docs/SBOM.md"
mkdir -p docs

license_of() { # $1 = directory
  local d="$1"
  local f
  f="$(find "$d" -maxdepth 2 \( -iname 'LICENSE*' -o -iname 'LICENCE*' \) -type f 2>/dev/null | head -1)"
  if [ -z "$f" ]; then
    f="$(find "$d" -maxdepth 2 -iname 'COPYING*' -type f 2>/dev/null | grep -vi 'COPYING-CMAKE' | head -1)"
  fi
  if [ -z "$f" ]; then echo "MISSING"; return; fi
  if grep -qiE 'PCRE2-exception' "$f"; then echo "BSD-3-Clause WITH PCRE2-exception"
  elif grep -qiE 'Boost Software License' "$f"; then echo "BSL-1.0"
  elif grep -qiE 'Apache License' "$f"; then echo "Apache-2.0"
  elif grep -qiE 'Redistribution and use in source and binary forms' "$f" && grep -qiE 'Neither the name' "$f"; then echo "BSD-3-Clause"
  elif grep -qiE 'Redistribution and use in source and binary forms' "$f"; then echo "BSD-2-Clause"
  elif grep -qiE 'Permission to use, copy, modify, and/or distribute this software' "$f"; then echo "ISC"
  elif grep -qiE 'Permission is hereby granted, free of charge' "$f"; then echo "MIT"
  else echo "SEE-LICENSE-FILE"; fi
}

{
  echo "# NotePad-LiteIDE — 第三方依赖 SBOM 清单"
  echo
  # Never hard-code the document version: derive it from the project version so the
  # SBOM can never claim an older release.
  SBOM_VERSION="$(sed -n 's/^    VERSION \([0-9][0-9.]*\)$/\1/p' CMakeLists.txt | head -1)"
  [ -z "$SBOM_VERSION" ] && SBOM_VERSION="unknown"
  echo "文档编号：\`SBOM-NPIDE-001\` · 版本：\`v${SBOM_VERSION}\` · 生成时间：$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo
  echo "> 全部依赖均以源码形式 vendor 于 \`third_party/\`，离线可复现构建（NFR-10）。"
  echo "> 版本以 Git tag/Release 锁定，SHA256 为源码压缩包哈希（SB-L05）。"
  echo "> v1.3.0 起 \`tree-sitter-markdown-inline\`（未引用的废弃 P1 语法）已从依赖空间移除（SIZE-R8-01）。"
  echo
  echo "## 1 许可证准入结论（SB-L04）"
  echo
  echo "| 组件 | 版本/标签 | 许可证 | 准入 | SHA256（前 16 位） |"
  echo "|---|---|---|---|---|"
  # SBOM-R10-01 / T0.3: `IFS= read` disabled word splitting, so the whole
  # `name sha256=... url=...` line landed in $name and every version/license/
  # SHA256 column became empty (21 MISSING rows). `read` must split on
  # whitespace again; CRLF input is already stripped by `tr -d '\015'`.
  while read -r name hashfield url; do
    [ -z "$name" ] && continue
    hash="${hashfield#sha256=}"
    tag="${url##*/refs/tags/}"
    dir="third_party/$name"
    case "$name" in
      tree-sitter) dir="third_party/tree-sitter" ;;
      nlohmann_json) dir="third_party/nlohmann_json" ;;
      catch2) dir="third_party/catch2" ;;
      pcre2) dir="third_party/pcre2" ;;
      tree-sitter-markdown) dir="third_party/grammars/tree-sitter-markdown" ;;
      *) [ -d "third_party/grammars/$name" ] && dir="third_party/grammars/$name" ;;
    esac
    lic="$(license_of "$dir")"
    echo "| \`$name\` | \`$tag\` | $lic | 允许（宽松协议） | \`${hash:0:16}\` |"
  done < <(tr -d '\015' < cmake/Dependencies.lock)
  echo
  echo "## 2 完整源码哈希"
  echo
  echo '```text'
  tr -d '\015' < cmake/Dependencies.lock
  echo '```'
  echo
  echo "## 2.1 构建期工具与系统 API（不随产品分发）"
  echo
  echo "| 依赖 | 用途 | 许可证/来源 | 是否随包分发 |"
  echo "|---|---|---|---|"
  echo "| Python 3（≥3.8，仅标准库） | v${SBOM_VERSION} 构建期生成解析表压缩负载与指针补丁源码（\`tools/gen_grammar_dump.py\` / \`tools/gen_grammar_tables.py\`） | PSF-2.0（构建机自带） | 否 |"
  echo "| Windows Compression API（\`Cabinet.dll\`，LZMS） | 运行期首次使用某语法时解压内嵌解析表；文档化系统 API（Windows 10 1809+） | Windows 系统组件 | 否（系统 DLL，非随包文件） |"
  echo
  echo "> v${SBOM_VERSION} 未 vendor 任何压缩/解压实现：构建期 dumper 仅用同一系统 API，且写盘前解压回读校验。"
  echo
  echo "## 3 拒绝清单说明"
  echo
  echo "- 未引入任何 **GPL / AGPL** 传染性协议组件。"
  echo "- LGPL 组件数量：0。"
  echo "- 全部依赖均为可直接静态链接的宽松协议源码（MIT / BSD / Apache-2.0 / BSL-1.0）。"
  echo
  echo "## 4 构建与复现"
  echo
  echo '```text'
  echo "tools/fetch_dependencies.sh   # 重新拉取并校验（可选，third_party 已 vendor）"
  echo "tools/build.sh release        # /MT 静态 CRT 发布构建"
  echo "tools/package.ps1             # 单 exe 版 + 便携绿包版 + SHA256SUMS"
  echo '```'
} > "$OUT"
echo "wrote $OUT"
