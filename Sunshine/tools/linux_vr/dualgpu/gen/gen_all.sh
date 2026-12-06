#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# 由系統的 vulkan-headers 重新產生格式表與函式包裝。改了 kHooks／kDxHooks 之後要重跑（手寫過的函式不會再產生一份）。
set -e
cd "$(dirname "$0")/.."
X=/usr/share/vulkan/registry/vk.xml
python3 gen/gen_fmt.py $X viple_fmt_gen.inc
python3 gen/gen_wrap.py $X /usr/include/vulkan/vulkan_core.h . gen/dxvk_names.txt
