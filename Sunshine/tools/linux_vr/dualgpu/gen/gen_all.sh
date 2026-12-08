#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# 由建置機的 vulkan-headers 產生格式表與函式包裝（viple_fmt_gen.inc、viple_gen_*.inc）。
# 用法：gen_all.sh <輸出目錄>。產生的檔不進 repo：每台建置機用自己要編譯的那份 Vulkan 標頭產生，包裝才會和標頭一致。
# 改了 kHooks／kDxHooks 之後重建就會重新產生（手寫過的函式不會再產生一份）。
set -e
HERE="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:?usage: gen_all.sh <output dir>}"
mkdir -p "$OUT"
X=${VK_XML:-/usr/share/vulkan/registry/vk.xml}
H=${VK_CORE_H:-/usr/include/vulkan/vulkan_core.h}
PY=${PYTHON:-python3}  # Windows（build_win.sh）會指定實際的 python
$PY "$HERE/gen/gen_fmt.py" "$X" "$OUT/viple_fmt_gen.inc" "$H"
$PY "$HERE/gen/gen_feat.py" "$X" "$H" "$OUT/viple_feat_size.inc"
$PY "$HERE/gen/gen_wrap.py" "$X" "$H" "$HERE" "$HERE/gen/dxvk_names.txt" "$OUT"
