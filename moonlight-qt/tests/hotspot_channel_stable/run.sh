#!/usr/bin/env bash
# §VR-HOTSPOT-CH-STABLE-1214：安裝腳本內嵌的 update-hotspot.sh 熱點頻道穩定規則測試。
# 只用 bash 與 python（不需要頭盔、NetworkManager、journalctl、iw）。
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
exec "$PY" "$HERE/test_hotspot_channel.py"
