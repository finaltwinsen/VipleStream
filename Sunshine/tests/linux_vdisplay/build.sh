#!/bin/bash
# §LINUX-VDISP：獨立建置並執行虛擬螢幕純邏輯的單元測試（GCC 與 Clang 各一次）。
set -euo pipefail
cd "$(dirname "$0")"

build_one() {
  local compiler="$1"
  local dir="$2"
  rm -rf "$dir"
  nice -n 15 cmake -S . -B "$dir" -DCMAKE_CXX_COMPILER="$compiler" -DCMAKE_BUILD_TYPE=RelWithDebInfo
  nice -n 15 cmake --build "$dir" -j 4
  nice -n 15 ctest --test-dir "$dir" --output-on-failure
}

build_one g++ build-gcc
if command -v clang++ > /dev/null; then
  build_one clang++ build-clang
fi
