#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# §VR-DUALGPU-WIN（2026-12-08）建置 Windows 版異色瞳 layer：VkLayer_viple_dualgpu.dll（x64；MSYS2 ucrt64 的 g++，
# libgcc／libstdc++／winpthread 靜態連結，不依賴 MinGW 的 DLL）。原始碼跟 Linux 的 build.sh 是同一份，
# 作業系統相關的部分在 viple_layer_os_win32.h 與 viple_layer_win32.inc。
# 用法（MSYS2 或 Git Bash）：bash build_win.sh [輸出目錄]（預設 ./build/win，在 .gitignore 的 build/ 底下）。
# 產出：VkLayer_viple_dualgpu.dll 與 VkLayer_viple_dualgpu.json（explicit layer manifest，library_path 是相對路徑）。
# 只給目前這個行程用（不碰登錄）：VK_ADD_LAYER_PATH=<輸出目錄> VK_INSTANCE_LAYERS=VK_LAYER_VIPLE_dualgpu
#
# 需要：
#   - MSYS2 ucrt64 的 g++（預設 C:/msys64/ucrt64/bin，可用 MINGW_BIN 指定）
#   - Vulkan SDK（VULKAN_SDK 環境變數；用它的 Include 與 share/vulkan/registry/vk.xml 產生包裝）
#   - python 3（PYTHON 指定；沒指定時找 python3，再找 python）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="$(cygpath -u "${1:-$HERE/build/win}")"
mkdir -p "$OUT"
STAGE="${VIPLE_STAGE:-all}"
OBJ="$(cygpath -u "${VIPLE_OBJ_OUT:-$OUT/VkLayer_viple_dualgpu.o}")"
MINGW_BIN="${MINGW_BIN:-/c/msys64/ucrt64/bin}"
export PATH="$MINGW_BIN:$PATH"
command -v g++ > /dev/null || { echo "[ERROR] 找不到 g++（MINGW_BIN=$MINGW_BIN）"; exit 1; }
[[ -n "${VULKAN_SDK:-}" ]] || { echo "[ERROR] 沒有 VULKAN_SDK 環境變數（要裝 Vulkan SDK）"; exit 1; }
VKSDK="$(cygpath -u "$VULKAN_SDK")"
[[ -f "$VKSDK/Include/vulkan/vulkan_core.h" && -f "$VKSDK/share/vulkan/registry/vk.xml" ]] ||
  { echo "[ERROR] $VKSDK 裡沒有 Include/vulkan/vulkan_core.h 或 share/vulkan/registry/vk.xml"; exit 1; }

if [[ "$STAGE" == "compile" || "$STAGE" == "all" ]]; then
  if [[ -z "${PYTHON:-}" ]]; then
    # Windows 的 python3 可能只是 Microsoft Store 的轉址程式（不能執行）：實際跑一次再用
    for c in python3 python; do
      if command -v "$c" > /dev/null && "$c" -c "import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)" > /dev/null 2>&1; then PYTHON="$c"; break; fi
    done
  fi
  [[ -n "${PYTHON:-}" ]] || { echo "[ERROR] 找不到可以執行的 python 3（用 PYTHON 指定）"; exit 1; }
  export PYTHON

  # 產生的包裝每次都重產（跟 Linux 的 build.sh 同理：一定要和產生器、和這份 Vulkan 標頭一致）
  VK_XML="$VKSDK/share/vulkan/registry/vk.xml" VK_CORE_H="$VKSDK/Include/vulkan/vulkan_core.h" bash "$HERE/gen/gen_all.sh" "$OUT/gen"

  PREFIX_MAP=()
  REPO_ROOT="${VIPLE_REPO_ROOT:-}"
  if [[ -z "$REPO_ROOT" ]]; then
    REPO_ROOT="$(git -C "$HERE" rev-parse --show-toplevel 2>/dev/null || true)"
  fi
  if [[ -n "$REPO_ROOT" ]]; then
    REPO_ROOT_U="$(cygpath -u "$REPO_ROOT" 2>/dev/null || printf '%s' "$REPO_ROOT")"
    REPO_ROOT_W="$(cygpath -m "$REPO_ROOT" 2>/dev/null || printf '%s' "$REPO_ROOT")"
    PREFIX_MAP=("-ffile-prefix-map=$REPO_ROOT_U=." "-ffile-prefix-map=$REPO_ROOT_W=.")
  fi

  mkdir -p "$(dirname "$OBJ")"
  g++ -c -std=c++20 -O2 -g -Wall -Wno-missing-field-initializers -Wno-unused-parameter \
    -D_WIN32_WINNT=0x0A00 -DWIN32_LEAN_AND_MEAN -DNOMINMAX "${PREFIX_MAP[@]}" \
    -I"$OUT/gen" -I"$VKSDK/Include" -o "$OBJ" "$HERE/viple_layer.cpp"
fi

if [[ "$STAGE" == "link" || "$STAGE" == "all" ]]; then
  [[ -f "$OBJ" ]] || { echo "[ERROR] 找不到物件檔：$OBJ"; exit 1; }
  EXTRA_OBJS=()
  if [[ -n "${VIPLE_EXTRA_OBJS:-}" ]]; then
    read -r -a EXTRA_OBJS <<< "$VIPLE_EXTRA_OBJS"
  fi
  # -static：libgcc、libstdc++、winpthread 都靜態連結（遊戲資料夾或系統裡不一定有 MinGW 的 DLL）。
  # 只匯出標了 VIPLE_LAYER_EXPORT（__declspec(dllexport)）的那幾個符號。
  # 不連 vulkan-1：layer 只經 loader 給的 GetInstanceProcAddr／GetDeviceProcAddr 往下呼叫（同 Linux 不連 libvulkan）。
  # synchronization：WaitOnAddress（vos::futex_wait）；advapi32：pipe 的 SID 核對（../common/viple_vr_ipc_win32.h）。
  g++ -shared -o "$OUT/VkLayer_viple_dualgpu.dll" "$OBJ" "${EXTRA_OBJS[@]}" \
    -static -lsynchronization -ladvapi32 -Wl,--no-insert-timestamp
  cat > "$OUT/VkLayer_viple_dualgpu.json" << 'JSON'
{
  "file_format_version": "1.0.0",
  "layer": {
    "name": "VK_LAYER_VIPLE_dualgpu",
    "type": "GLOBAL",
    "library_path": ".\\VkLayer_viple_dualgpu.dll",
    "api_version": "1.3.0",
    "implementation_version": "2",
    "description": "VipleStream dual-GPU layer: mirror objects onto a second GPU and render one eye on each card"
  }
}
JSON
  echo "[build] 完成：$OUT/VkLayer_viple_dualgpu.dll"
elif [[ "$STAGE" == "compile" ]]; then
  echo "[build] 編譯完成：$OBJ"
else
  echo "[ERROR] 未知的 VIPLE_STAGE=$STAGE（只能 compile|link|all）"
  exit 1
fi
