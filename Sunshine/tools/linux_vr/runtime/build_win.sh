#!/usr/bin/env bash
# §VR-XR-PORT（2026-12-08）建置 Windows 版 viple_openxr.dll（x64；MSYS2 ucrt64 的 g++，libgcc／libstdc++／winpthread 靜態連結，
# 不依賴 MinGW 的 DLL）。原始碼跟 Linux 的 build.sh 是同一份。
# 用法（MSYS2 或 Git Bash）：bash build_win.sh [輸出目錄]（預設 ./build/win，在 .gitignore 的 build/ 底下）。
# 產出：viple_openxr.dll 與 viple_openxr.json（library_path 是相對路徑，XR_RUNTIME_JSON 指到這個 json 即可）。
#
# 需要：
#   - MSYS2 ucrt64 的 g++（預設 C:/msys64/ucrt64/bin，可用 MINGW_BIN 指定）
#   - Vulkan SDK（VULKAN_SDK 環境變數；用它的 Include、Lib/vulkan-1.lib、Bin/glslc）
#   - OpenXR 標頭：OPENXR_INC 指到含 openxr/openxr.h 的目錄；沒指定時從 Khronos 的 OpenXR-SDK 原始碼包
#     （固定版本＋sha256 核對）下載到「輸出目錄/deps」，只解出 include/，不放進 repo。
#     Linux 的 build.sh 用系統的 OpenXR 標頭（openxr 開發套件），這裡沒有系統套件可用。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="$(cygpath -u "${1:-$HERE/build/win}")"
mkdir -p "$OUT"
STAGE="${VIPLE_STAGE:-all}"
OBJ="$(cygpath -u "${VIPLE_OBJ_OUT:-$OUT/viple_openxr.o}")"
MINGW_BIN="${MINGW_BIN:-/c/msys64/ucrt64/bin}"
export PATH="$MINGW_BIN:$PATH"
command -v g++ > /dev/null || { echo "[ERROR] 找不到 g++（MINGW_BIN=$MINGW_BIN）"; exit 1; }
[[ -n "${VULKAN_SDK:-}" ]] || { echo "[ERROR] 沒有 VULKAN_SDK 環境變數（要裝 Vulkan SDK）"; exit 1; }
VKSDK="$(cygpath -u "$VULKAN_SDK")"
[[ -f "$VKSDK/Include/vulkan/vulkan.h" && -f "$VKSDK/Lib/vulkan-1.lib" ]] || { echo "[ERROR] $VKSDK 裡沒有 Include/vulkan/vulkan.h 或 Lib/vulkan-1.lib"; exit 1; }

if [[ "$STAGE" == "compile" || "$STAGE" == "all" ]]; then
  GLSLC="$VKSDK/Bin/glslc"
  [[ -x "$GLSLC" || -x "$GLSLC.exe" ]] || GLSLC=glslc

  # ── OpenXR 標頭 ──
  OPENXR_VER=1.1.65
  OPENXR_SHA256=27aa797baf680c5f836b6138e78e59e2f72d6becfef6d4587ed9a57756d6d3b3
  if [[ -z "${OPENXR_INC:-}" ]]; then
    OPENXR_INC="$OUT/deps/OpenXR-SDK-release-$OPENXR_VER/include"
    if [[ ! -f "$OPENXR_INC/openxr/openxr.h" ]]; then
      mkdir -p "$OUT/deps"
      tarball="$OUT/deps/openxr-sdk-$OPENXR_VER.tar.gz"
      echo "[build] 下載 OpenXR-SDK $OPENXR_VER 標頭到 $OUT/deps"
      curl -fsSL -o "$tarball" "https://github.com/KhronosGroup/OpenXR-SDK/archive/refs/tags/release-$OPENXR_VER.tar.gz"
      echo "$OPENXR_SHA256 *$tarball" | sha256sum -c - > /dev/null || { echo "[ERROR] OpenXR-SDK 原始碼包的 sha256 不符"; rm -f "$tarball"; exit 1; }
      tar -xzf "$tarball" -C "$OUT/deps" "OpenXR-SDK-release-$OPENXR_VER/include"
    fi
  fi
  [[ -f "$OPENXR_INC/openxr/openxr.h" ]] || { echo "[ERROR] OPENXR_INC=$OPENXR_INC 裡沒有 openxr/openxr.h"; exit 1; }

  "$GLSLC" -O -mfmt=c -fshader-stage=vert -o "$OUT/quad_vert.inc" "$HERE/quad.vert"
  "$GLSLC" -O -mfmt=c -fshader-stage=frag -o "$OUT/quad_frag.inc" "$HERE/quad.frag"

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
  g++ -c -I"$OUT" -I"$OPENXR_INC" -I"$VKSDK/Include" -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
    -D_WIN32_WINNT=0x0A00 -D_USE_MATH_DEFINES "${PREFIX_MAP[@]}" \
    -o "$OBJ" "$HERE/viple_openxr.cpp"
fi

if [[ "$STAGE" == "link" || "$STAGE" == "all" ]]; then
  [[ -f "$OBJ" ]] || { echo "[ERROR] 找不到物件檔：$OBJ"; exit 1; }
  EXTRA_OBJS=()
  if [[ -n "${VIPLE_EXTRA_OBJS:-}" ]]; then
    read -r -a EXTRA_OBJS <<< "$VIPLE_EXTRA_OBJS"
  fi
  # -static：libgcc、libstdc++、winpthread 都靜態連結（遊戲資料夾或系統裡不一定有 MinGW 的 DLL）。
  # 只匯出標了 __declspec(dllexport) 的五個符號（xrNegotiateLoaderRuntimeInterface、viple_vr_layer_info、viple_vr_layer_report、viple_vr_swap_eyes_state、viple_vr_gaze_ndc）。
  # 不連 d3d11／dxgi：D3D11 物件都經 COM 介面用，dxgi.dll 用 GetModuleHandle 取遊戲已載入的那一份（DXVK）。
  g++ -shared -o "$OUT/viple_openxr.dll" "$OBJ" "${EXTRA_OBJS[@]}" "$VKSDK/Lib/vulkan-1.lib" \
    -static -ladvapi32 -lwtsapi32 -Wl,--no-insert-timestamp
  cat > "$OUT/viple_openxr.json" << 'JSON'
{
  "file_format_version": "1.0.0",
  "runtime": {
    "name": "VipleStream VR",
    "library_path": "./viple_openxr.dll"
  }
}
JSON
  echo "[build] 完成：$OUT/viple_openxr.dll"
elif [[ "$STAGE" == "compile" ]]; then
  echo "[build] 編譯完成：$OBJ"
else
  echo "[ERROR] 未知的 VIPLE_STAGE=$STAGE（只能 compile|link|all）"
  exit 1
fi
