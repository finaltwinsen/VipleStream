#!/bin/bash
# 獨立建置 Linux VR P1 的單元測試。不改 Sunshine/CMakeLists.txt。
# GCC 與 Clang 各編一次，nice -n 15、最多 4 個平行工作。GPU 測試限 28 秒、用 GPU 1。
# 整合測試的外部程式只從這支腳本的環境變數讀，再轉成 CMake cache 與命令列參數。三個都有值才跑。
set -euo pipefail
cd "$(dirname "$0")"

VIPLE_SYNTH="${VIPLE_SYNTH:-}"
VIPLE_XR_RUNTIME_A="${VIPLE_XR_RUNTIME_A:-}"
VIPLE_XR_RUNTIME_B="${VIPLE_XR_RUNTIME_B:-}"

build_one() {
  local compiler="$1"
  local dir="$2"
  rm -rf "$dir"
  nice -n 15 cmake -S . -B "$dir" \
    -DCMAKE_CXX_COMPILER="$compiler" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DVIPLE_SYNTH="${VIPLE_SYNTH}" \
    -DVIPLE_XR_RUNTIME_A="${VIPLE_XR_RUNTIME_A}" \
    -DVIPLE_XR_RUNTIME_B="${VIPLE_XR_RUNTIME_B}"
  nice -n 15 cmake --build "$dir" -j 4
  nice -n 15 ctest --test-dir "$dir" --output-on-failure --verbose
}

build_one g++ build-gcc
build_one clang++ build-clang

if [[ -z "${VIPLE_SYNTH}" || -z "${VIPLE_XR_RUNTIME_A}" || -z "${VIPLE_XR_RUNTIME_B}" ]]; then
  echo "跳過整合測試。外部程式路徑是空的。指定方式（三個都要有值）："
  echo "  環境變數：VIPLE_SYNTH、VIPLE_XR_RUNTIME_A、VIPLE_XR_RUNTIME_B"
  echo "  CMake cache：-DVIPLE_SYNTH=<viple_synth> -DVIPLE_XR_RUNTIME_A=<json> -DVIPLE_XR_RUNTIME_B=<json>"
  echo "  命令列：viple_vr_linux_it --synth <viple_synth> --runtime-a <json> --runtime-b <json>"
  exit 0
fi

echo "=== nvidia-smi（整合測試前） ==="
nvidia-smi --query-gpu=index,name,memory.used,utilization.gpu,utilization.encoder --format=csv
log="$(mktemp)"
set +e
nice -n 15 timeout 28 ./build-gcc/viple_vr_linux_it \
  --synth "${VIPLE_SYNTH}" \
  --runtime-a "${VIPLE_XR_RUNTIME_A}" \
  --runtime-b "${VIPLE_XR_RUNTIME_B}" | tee "$log"
it_status=${PIPESTATUS[0]}
set -e
echo "IT_EXIT ${it_status}"
if [[ "$it_status" -ne 0 ]]; then
  exit "$it_status"
fi
hevc="$(sed -n 's/.* hevc=\([^ ]*\).*/\1/p' "$log" | tail -n 1)"
width="$(sed -n 's/.* width=\([0-9]*\).*/\1/p' "$log" | tail -n 1)"
height="$(sed -n 's/.* height=\([0-9]*\).*/\1/p' "$log" | tail -n 1)"
probe="$(ffprobe -v error -f hevc -select_streams v:0 -show_entries stream=codec_name,width,height -of csv=p=0 "$hevc")"
echo "FFPROBE ${probe}"
if [[ "$probe" != "hevc,${width},${height}" ]]; then
  echo "FFPROBE mismatch"
  exit 1
fi
key_lines="$(ffprobe -v error -f hevc -select_streams v:0 -show_frames -show_entries frame=key_frame,pict_type -of csv=p=0 "$hevc")"
key_count="$(printf '%s\n' "$key_lines" | awk -F, '$1==1 {c++} END {print c+0}')"
first_key="$(printf '%s\n' "$key_lines" | awk 'NF{print; exit}')"
echo "KEY_FRAMES ${key_count} FIRST ${first_key}"
if [[ "$key_count" != "1" || "$first_key" != 1,* ]]; then
  echo "keyframe check failed"
  exit 1
fi
set +e
ffmpeg -v error -f hevc -i "$hevc" -f null - 2>"$log.ffmpeg"
ffmpeg_status=$?
set -e
echo "FFMPEG_EXIT ${ffmpeg_status}"
if [[ -s "$log.ffmpeg" ]]; then
  echo "FFMPEG_STDERR"
  cat "$log.ffmpeg"
  exit 1
fi
exit "$ffmpeg_status"
