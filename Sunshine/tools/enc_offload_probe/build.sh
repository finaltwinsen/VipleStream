#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# 建置 enc_offload_probe：用專案現有的 MSYS2 UCRT64 g++（路徑由 build-config.local.cmd 讀出，
# 這個腳本不會印出也不會改那個檔），靜態連結 C++ runtime，產出放 temp/dual1212/m1/。
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../.." && pwd)"
cfg="$repo/build-config.local.cmd"

msys_raw=""
if [ -f "$cfg" ]; then
  # 只取 set "MSYS2=..." 的值；不要印出來。這個專案的設定值是 bash.exe 的完整路徑，
  # 所以要把 \usr\bin\bash.exe 去掉才是 MSYS2 根目錄。
  # §REVIEW-1215 R088：set -euo pipefail 下 grep 找不到會讓整條替換中止腳本，走不到下面的預設路徑
  msys_raw="$(grep -m1 -i 'set "MSYS2=' "$cfg" | sed -E 's/^[^=]*=//; s/"\r?$//; s/\r$//' || true)"
  msys_raw="$(echo "$msys_raw" | sed -E 's#[/\\][Uu][Ss][Rr][/\\][Bb][Ii][Nn][/\\][Bb][Aa][Ss][Hh](\.[Ee][Xx][Ee])?$##')"
fi
if [ -z "$msys_raw" ]; then
  msys_raw="C:/msys64"
fi

if command -v cygpath >/dev/null 2>&1; then
  msys="$(cygpath -u "$msys_raw")"
else
  msys="${msys_raw//\\//}"
  msys="/$(echo "$msys" | sed -E 's#^([A-Za-z]):#\L\1#')"
fi

gxx="$msys/ucrt64/bin/g++.exe"
if [ ! -x "$gxx" ]; then
  echo "[build] cannot find MSYS2 g++ at the configured path" >&2
  exit 1
fi

# 這個 shell 的 PATH 可能先命中別的 libmpfr／libwinpthread，cc1plus 會無聲失敗；
# 把 UCRT64 的 bin 放到最前面最保險
export PATH="$msys/ucrt64/bin:$PATH"

outdir="$repo/temp/dual1212/m1"
mkdir -p "$outdir"
out="$outdir/enc_offload_probe.exe"

# NVENC 標頭用 Sunshine 既有的 third-party 路徑
nvinc="$repo/Sunshine/third-party/nv-codec-headers/include"

srcs=(
  "$here/adapter_selection.cpp"
  "$here/video_path.cpp"
  "$here/nvenc_session.cpp"
  "$here/nv12_convert.cpp"
  "$here/main.cpp"
)

echo "[build] compiling with UCRT64 g++ ..."
"$gxx" -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter \
  -I"$here" -I"$nvinc" \
  "${srcs[@]}" \
  -o "$out" \
  -ld3d12 -ld3d11 -ldxgi -ld3dcompiler -luuid -lole32 \
  -static -static-libgcc -static-libstdc++ \
  -Wl,--subsystem,console

echo "[build] OK -> $out"
ls -l "$out"
