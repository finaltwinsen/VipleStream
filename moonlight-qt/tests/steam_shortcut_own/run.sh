#!/usr/bin/env bash
# §SHORTCUT-OWN：安裝腳本的 Steam 捷徑歸屬查詢（SHORTCUT_PY）測試，不需要 Steam 或頭盔。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PY=
for c in python3 python; do
  if command -v "$c" >/dev/null 2>&1 && "$c" -c 'import sys' >/dev/null 2>&1; then
    PY="$c"
    break
  fi
done
if [ -z "$PY" ]; then
  echo "python3/python not found" >&2
  exit 1
fi
exec "$PY" "$HERE/test_shortcut_own.py"
