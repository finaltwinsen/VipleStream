#!/bin/bash
# 編 VR 場次用的 xrizer（OpenVR→OpenXR 轉譯層，GPL-3.0）：上游固定的 commit 加上 viple-xrizer.patch。
#
# 為什麼不直接用上游發佈檔：v0.6 的 IVRCompositor::GetPosesForFrame 還沒實作，遊戲一呼叫就整個當掉
# （Half-Life: Alyx、HITMAN）。上游修好並發佈新版後，改回用發佈檔、刪掉這個目錄。
#
# 用法：build_viple_xrizer.sh --out <輸出目錄> [--work <快取目錄>] [--jobs N]
# 需要 cargo、rustc（1.85 以上）、glslc、clang、cmake、git。
# 輸出：<out>/bin/linux64/vrclient.so、bin/version.txt、viple-xrizer.patch、VERSION
# CMake（compile_definitions/linux.cmake）看到 <build>/xrizer/VERSION 就用它，沒有才下載上游發佈檔。
set -euo pipefail

REPO=https://github.com/Supreeeme/xrizer
COMMIT=a1216c7b53fb562a5bc4de473163e97a483042af  # v0.6
BASE=v0.6

here=$(cd "$(dirname "$0")" && pwd)
patch_file=$here/viple-xrizer.patch
out='' work=${XDG_CACHE_HOME:-$HOME/.cache}/viple-xrizer jobs=$(nproc)
while [ $# -gt 0 ]; do
  case $1 in
    --out) out=$2; shift 2 ;;
    --work) work=$2; shift 2 ;;
    --jobs) jobs=$2; shift 2 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
[ -n "$out" ] || { echo "--out is required" >&2; exit 2; }
mkdir -p "$out" "$work"
out=$(cd "$out" && pwd)

version=$BASE+viple.$(cat "$patch_file" "$0" | sha256sum | cut -c1-8)
if [ -f "$out/VERSION" ] && [ "$(cat "$out/VERSION")" = "$version" ] && [ -f "$out/bin/linux64/vrclient.so" ]; then
  echo "xrizer $version already built"
  exit 0
fi
for tool in cargo rustc glslc clang cmake git; do
  command -v "$tool" > /dev/null || { echo "missing tool: $tool" >&2; exit 1; }
done

src=$work/src
if [ ! -d "$src/.git" ]; then
  rm -rf "$src"
  git init -q "$src"
  git -C "$src" remote add origin "$REPO"
fi
git -C "$src" cat-file -e "$COMMIT^{commit}" 2> /dev/null || git -C "$src" fetch -q --depth 1 origin "$COMMIT"
git -C "$src" checkout -q -f "$COMMIT"
git -C "$src" apply --whitespace=nowarn "$patch_file"

# Cargo.lock 照上游（--locked），所以上游 release 附的 dependencies.zip 仍是這份的相依原始碼
(cd "$src" && XRIZER_VERSION=$version CARGO_TARGET_DIR="$work/target" \
  cargo build --release --locked --jobs "$jobs" -p xrizer --no-default-features --features monado,static-openxr)

rm -f "$out/VERSION"
install -Dm755 "$work/target/release/libxrizer.so" "$out/bin/linux64/vrclient.so"
: > "$out/bin/version.txt"
install -m644 "$patch_file" "$out/viple-xrizer.patch"
echo "$version" > "$out/VERSION"
echo "xrizer $version built"
