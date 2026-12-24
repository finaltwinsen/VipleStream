#!/usr/bin/env bash
# 離線檢查 Qt 與 Android 的 VR 卡住提示／vr_launch_* 翻譯是否齊全（TODO C 節「介面翻譯補齊」）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
node "$HERE/check.mjs"
