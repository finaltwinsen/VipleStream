#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# §DUAL-VERIFY 在兩張實體卡上的驗證（不啟動 server、不開遊戲、不開視窗）。需要兩張 NVIDIA 卡、g++、glslc與 python3。
# 用法：bash dual_verify.sh <layer 目錄（build.sh 的輸出）> <工作目錄> [案例…]
#   每個案例跑一次 app（約 8～20 秒）。頭盔會看到的兩張（第一張卡的左眼、第二張卡的右眼）和不經 layer 的單卡參考逐位元組比，
#   抽樣的幀跨過「打開核對」與「關掉核對」的前後；再看 [VIPLE-DUAL-VERIFY] 的結論是不是預期的。
# VVL=<validation layer 的目錄>：疊 VK_LAYER_KHRONOS_validation，數它報的錯誤。注意：layer 自己配置的 command buffer 與 queue 沒有補
#   dispatch key（驅動不看），validation layer 排在它下面會直接 abort；要用時先在暫存的原始碼補上
#   「*(void **) <cb 或 queue> = *(void **) <裝置>」再建一份 layer。
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LAYER="$(cd "$1" && pwd)"
mkdir -p "$2"
OUT="$(cd "$2" && pwd)"
shift 2
export XDG_RUNTIME_DIR="$OUT/viple-dual-verify-rt"  # 私人的：常駐 server 的擷取 socket 與 eye_state 不可以碰
mkdir -p -m 700 "$XDG_RUNTIME_DIR"
for s in scene.vert scene.frag blend.vert blend.frag; do glslc -O -mfmt=c --target-env=vulkan1.3 "$HERE/$s" -o "$OUT/${s/./_}.h" || exit 1; done
glslc -O -mfmt=c --target-env=vulkan1.3 -DLAYERED "$HERE/scene_inst.vert" -o "$OUT/inst_vert.h" && glslc -O -mfmt=c --target-env=vulkan1.3 "$HERE/scene_inst.vert" -o "$OUT/isr_vert.h" || exit 1
g++ -std=c++20 -O2 -g -Wall -Wno-missing-field-initializers -I"$OUT" "$HERE/app.cpp" -o "$OUT/app" -lvulkan -pthread || exit 1
TICKS="${TICKS:-$(seq -s, 52 2 80),$(seq -s, 112 12 340)}"  # 第一次核對約在第 55～60 幀；太密 layer 的寫檔佇列會滿（每張 4 MB）
REF_FRAMES="${REF_FRAMES:-345}"
export VK_LOADER_LAYERS_DISABLE='~implicit~'
fail=0
ref() {  # <模式> <幀數>：單卡參考（同一個模式只做一次）
  [[ "$(cat "$OUT/ref_$1/ok" 2> /dev/null)" == "$TICKS" ]] && return  # 換了抽樣的幀就重做
  rm -rf "$OUT/ref_$1"; mkdir -p "$OUT/ref_$1"
  VIPLE_MIRROR_DUMP_TICKS="$TICKS" "$OUT/app" --mode "$1" --frames "$REF_FRAMES" --fps 0 --ref "$OUT/ref_$1" --stat "$OUT/ref_$1/stat" > "$OUT/ref_$1/out" 2>&1 && echo "$TICKS" > "$OUT/ref_$1/ok"
}
LENV=(VIPLE_MIRROR_SPLIT=viewport VIPLE_MIRROR_OUT=local VIPLE_MIRROR_PROTO=vxr1x2 VIPLE_MIRROR_MP=1 VIPLE_MIRROR_BDA_DIFF=ignore)
# 歷史緩衝的模式：分眼的第一幀第二張卡沒畫眼睛（還不知道眼別），8 位元的累積和單卡會一直差一點點，
# 所以參考改用「同樣分眼、但關掉核對」的那一次
ref_layer() {  # <模式>
  [[ "$(cat "$OUT/ref_$1/ok" 2> /dev/null)" == "$TICKS" ]] && return  # 換了抽樣的幀就重做
  rm -rf "$OUT/ref_$1"; mkdir -p "$OUT/ref_$1/dump"
  env VK_ADD_LAYER_PATH="$LAYER" VK_INSTANCE_LAYERS=VK_LAYER_VIPLE_dualgpu "${LENV[@]}" VIPLE_MIRROR_VERIFY_SCHED=0 VIPLE_MIRROR_DUMP_TICKS="$TICKS" VIPLE_MIRROR_DUMP_DIR="$OUT/ref_$1/dump" \
    timeout 55 "$OUT/app" --mode "$1" --frames 345 --stat "$OUT/ref_$1/stat" > "$OUT/ref_$1/out" 2>&1 && mv "$OUT/ref_$1"/dump/*.raw "$OUT/ref_$1/" && echo "$TICKS" > "$OUT/ref_$1/ok"
}
# run <案例名> <模式> <幀數> <預期結論的正規式> <注入> <逐位元組比:0 不比、1 和單卡比、2 和關掉核對的那一次比> [app 的其他參數…]
run() {
  local name=$1 mode=$2 frames=$3 want=$4 fault=$5 cmp=$6
  shift 6
  local d="$OUT/$name" layers="VK_LAYER_VIPLE_dualgpu" path="$LAYER"
  rm -rf "$d"; mkdir -p "$d/dump"
  [[ "$cmp" == 1 ]] && ref "$mode"
  [[ "$cmp" == 2 ]] && ref_layer "$mode"
  if [[ -n "${VVL:-}" ]]; then layers="$layers:VK_LAYER_KHRONOS_validation" path="$LAYER:$VVL"; fi
  env VK_ADD_LAYER_PATH="$path" VK_INSTANCE_LAYERS="$layers" "${LENV[@]}" \
    VIPLE_MIRROR_VERIFY_SCHED="${SCHED:-600:3000:1000:30000}" ${fault:+VIPLE_MIRROR_DEV_FAULT=$fault} ${MVS:+VIPLE_MIRROR_MVS=$MVS} \
    $([[ "$cmp" != 0 ]] && echo "VIPLE_MIRROR_DUMP_TICKS=$TICKS VIPLE_MIRROR_DUMP_DIR=$d/dump") \
    timeout 55 "$OUT/app" --mode "$mode" --frames "$frames" --stat "$d/stat" "$@" > "$d/log" 2>&1
  local rc=$? ok=1 msg=""
  local got
  got="$(grep -o 'VERIFY\] #[0-9]* why=[^|]*' "$d/log" | sed 's/.*why=//' | paste -sd'|')"
  [[ $rc == 0 ]] || ok=0 msg+=" rc=$rc"
  [[ "$got" =~ $want ]] || ok=0 msg+=" 結論不符（要 $want）"
  if [[ "$cmp" != 0 ]]; then
    local c
    c="$(python3 "$HERE/compare.py" "$OUT/ref_$mode" "$d" "$d/log")" || ok=0
    msg+=" $c"
  fi
  if [[ -n "${VVL:-}" ]]; then
    local v
    v="$(grep -c 'Validation Error' "$d/log")"
    msg+=" vvl=$v"
  fi
  [[ $ok == 1 ]] && echo "PASS $name: $got$msg" || { echo "FAIL $name: $got$msg"; fail=1; }
  grep -o 'APP done.*' "$d/log" | sed 's/^/     /'
}
CASES=("$@")
[[ ${#CASES[@]} -gt 0 ]] || CASES=(mp sbs mv inst isr eye2 taa badeye_mp badeye_sbs badeye_mv badeye_inst badeye_isr stale_mp stale_sbs stale_mv stale_inst stale_isr resubmit dark off cost load)
for c in "${CASES[@]}"; do
  case "$c" in
    mp | sbs | isr | eye2) run "$c" "$c" 700 '^start: same.*periodic: same' "" 1 ;;
    mv | inst) MVS=2 run "$c" "$c" 700 '^start: same.*periodic: same' "" 1 ;;
    taa) run "$c" taa 700 '^start: converged' "" 2 ;;
    badeye_mv | stale_mv | badeye_inst | stale_inst) MVS=2 run "$c" "${c#*_}" 900 "$([[ $c == badeye* ]] && echo '^start: second GPU wrong.*retry: second GPU wrong' || echo '^start: first GPU stale')" "${c%_*}:0" 0 ;;
    badeye_*) run "$c" "${c#*_}" 900 '^start: second GPU wrong.*retry: second GPU wrong' badeye:0 0 ;;
    stale_*) run "$c" "${c#*_}" 900 '^start: first GPU stale' stale:0 0 ;;
    resubmit) run "$c" mp 700 '^start: not possible' "" 0 --resubmit ;;
    dark) run "$c" mp 700 '^start: same' "" 0 --dark 300 ;;
    # 不傾印，只看核對那幾幀遊戲執行緒花多久（錄製＋送出）
    cost) run "$c" sbs 1500 '^start: same' "" 0 && python3 "$HERE/cost.py" "$OUT/$c" ;;
    # 兩張卡都吃滿時，核對那幾幀多花多少（看 extra／ratio；第一張卡要畫兩眼，最多約一倍）
    load) run "$c" sbs 1200 '^start: same' "" 0 --load 400 --fps 0 ;;
    off) SCHED=0 run "$c" mp 345 '^$' "" 1 ;;
    *) echo "不認得的案例 $c"; fail=1 ;;
  esac
done
exit $fail
