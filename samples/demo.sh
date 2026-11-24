#!/bin/bash
# SPDX-License-Identifier: MIT
# NotePad-LiteIDE Shell 语法演示（七次审查 RAC-42）：heredoc/${VAR}/$(cmd)/条件/循环。
set -euo pipefail

PROJECT="NotePad-LiteIDE"
COUNTER=0
readonly PREFIX="${PROJECT:-fallback}"
echo "project=${PROJECT} prefix=${PREFIX} now=$(date +%Y)"

if [[ -d "./samples" ]]; then
  echo "samples directory found"
else
  echo "samples directory missing"
fi

while [[ ${COUNTER} -lt 3 ]]; do
  COUNTER=$((COUNTER + 1))
  echo "iteration ${COUNTER}"
done

cat <<EOF2
heredoc content for ${PROJECT}
second line with $(uname -s)
EOF2
