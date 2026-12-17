#!/bin/bash
# §DUAL-BFAIL 的實機小程式（說明見 layer_fail_it.cpp）。需要兩張 NVIDIA 顯示卡、g++、glslc、Vulkan 標頭；不開視窗、不用 root。
# 用法：layer_fail_it.sh <layer 輸出目錄> [情境…]   不給情境＝全部跑，每個約 9 秒（bhang 多 3 秒）；情境寫 build＝只編小程式。
#   情境：none｜degrade｜stopcmd｜blost｜bhang｜balloc，後面可以再接一種變化：
#     _busy   左眼多畫 1500 次全螢幕，第一張卡一幀要十幾毫秒（停分眼時它還有擷取拷貝沒做完）
#     _hitch  停分眼前後每幀停 650 ms（先錄好的舊幀不可以因為等太久就送出去）
#     _load   第 2.5 秒起 3 秒是載入畫面（bhang 是 5 秒：判斷卡住就要 3 秒），故障在那段時間發生：要在載入結束之前就回報、之後不再送東西給第二張卡
#     _nvk    自報別的 engine，走原生 Vulkan 的停分眼（viple_layer_nvk.inc）
# 每個情境印 app／recv／ctl 各自的結果、layer log 的重點與一行 RESULT（app_rc、recv_rc、checks 都是 0 才算過）。
# OUT=<目錄> 指定 log 與執行檔放哪裡；SECS_RUN 改每個情境的秒數；EXTRA_LAYER／EXTRA_LAYER_PATH 在下面再疊一層（例如 validation layer）。
set -uo pipefail
SELF="$(realpath "$0")"
LAYER="$(cd "$1" && pwd)"
shift
cd "$(dirname "$SELF")"
CASES=("$@")
[[ ${#CASES[@]} -gt 0 ]] || CASES=(none degrade stopcmd blost bhang balloc blost_busy degrade_busy degrade_hitch blost_hitch blost_load balloc_load degrade_load bhang_load balloc_load_nvk)
OUT="${OUT:-$(mktemp -d)}"
SECS="${SECS_RUN:-8}"
mkdir -p "$OUT"
ROOT=../..

build() {
  [[ -x "$OUT/it" && "$OUT/it" -nt layer_fail_it.cpp && "$OUT/it" -nt $ROOT/src/platform/linux/vr_linux_ipc.cpp ]] && return 0
  cat > "$OUT/fail_it.vert" <<'GLSL'
#version 450
void main() { gl_Position = vec4(vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2) * 2.0 - 1.0, 0.0, 1.0); }
GLSL
  cat > "$OUT/fail_it.frag" <<'GLSL'
#version 450
layout(push_constant) uniform P { uint c; } p;
layout(set = 0, binding = 0) uniform U { vec4 base; } u;
layout(location = 0) out vec4 o;
void main() { o = p.c == 0u ? u.base : unpackUnorm4x8(p.c); }
GLSL
  glslc -O -o "$OUT/fail_it.vert.spv" "$OUT/fail_it.vert" && glslc -O -o "$OUT/fail_it.frag.spv" "$OUT/fail_it.frag" &&
    g++ -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -DVIPLE_VR_LINUX_STANDALONE \
      -I$ROOT -I$ROOT/tools/linux_vr/runtime -o "$OUT/it" layer_fail_it.cpp $ROOT/src/platform/linux/vr_linux_ipc.cpp -lvulkan -lpthread -ldl
}

run() {
  local c=${1%%_*} v=${1#"${1%%_*}"} d="$OUT/$1" stop=0 checks=0 secs=$SECS
  rm -rf "$d"
  mkdir -p "$d/run/viple-vr"
  {
    printf '%s\n' VIPLE_MIRROR_SPLIT=viewport VIPLE_MIRROR_OUT=local VIPLE_MIRROR_PROTO=vxr1x2 VIPLE_MIRROR_MP=1 VIPLE_MIRROR_VRAM_SPECTATOR=0 \
      "VIPLE_MIRROR_VRAM_LAZY=${LAZY:-1}" VIPLE_MIRROR_VRAM_MINHEAP=1 VIPLE_MIRROR_BDA_DIFF=ignore
    case $c in
      degrade | blost | bhang | balloc) echo "VIPLE_MIRROR_DEV_FAULT=$c:3" ;;
    esac
    [[ $v != *_nvk* ]] || echo "VIPLE_MIRROR_MP_ENGINE=it-native"
  } > "$d/profile"
  [[ $c == stopcmd ]] && stop=4
  export XDG_RUNTIME_DIR="$d/run"
  unset IT_BUSY IT_HITCH IT_LOAD IT_ENGINE
  [[ $v != *_busy* ]] || export IT_BUSY=1500
  [[ $v != *_hitch* ]] || export IT_HITCH=650
  [[ $v != *_load* ]] || export IT_LOAD=3
  [[ $v != *_load* || $c != bhang ]] || export IT_LOAD=5 secs=$((SECS + 2))
  [[ $v != *_nvk* ]] || export IT_ENGINE=it-native
  "$OUT/it" recv $((SECS + 40)) > "$d/recv.log" 2>&1 &
  local r=$!
  "$OUT/it" ctl $((SECS + 40)) "$d/profile" $stop > "$d/ctl.log" 2>&1 &
  local k=$!
  sleep 0.5
  VK_LOADER_LAYERS_DISABLE='~implicit~' VK_ADD_LAYER_PATH="$LAYER${EXTRA_LAYER_PATH:+:$EXTRA_LAYER_PATH}" VK_INSTANCE_LAYERS="VK_LAYER_VIPLE_dualgpu${EXTRA_LAYER:+:$EXTRA_LAYER}" \
    timeout -k 5 $((SECS + 35)) "$OUT/it" app "$secs" "$OUT" > "$d/app.log" 2>&1
  local rc=$?
  touch "$d/run/viple-vr/done"
  wait $r
  local rr=$?
  wait $k
  # layer 的 log 走 stderr，和 app 的混在同一個檔
  grep -hE '^(app:|FAIL)' "$d/app.log"
  grep -hE '^(recv:|FAIL)' "$d/recv.log"
  grep -hE '^(ctl:|FAIL)' "$d/ctl.log"
  grep -hE 'VIPLE-DUAL-BFAIL|停用分眼|擷取提交失敗|give-up|server command|不認得的命令|VIPLE-WD\] (卡住 |恢復)' "$d/app.log" | cut -c1-260 | head -20
  if [[ $c != none ]]; then
    # 注入與 server 命令的原因一律是 DevInjected（5）；壞掉之後不可以還有要送第二張卡的
    grep -q '^ctl: degraded .* reason=5 ' "$d/ctl.log" || { echo "CHECK reason is not 5 (or nothing was reported)"; checks=1; }
    grep -q '壞掉之後擋下 0 筆' "$d/app.log" || { echo "CHECK no takeover line, or work was still headed for the second GPU"; checks=1; }
    if [[ $v == *_load* ]]; then  # 回報的時間要落在載入畫面裡
      awk 'FNR == NR { if (/^app: loading from/) { a = $4; b = $6 } next } /^ctl: degraded at/ { if (a && $4 > a && $4 < b) ok = 1 } END { exit !ok }' "$d/app.log" "$d/ctl.log" ||
        { echo "CHECK not reported while loading"; checks=1; }
    fi
  fi
  echo "RESULT $1 app_rc=$rc recv_rc=$rr checks=$checks"
}

if [[ "${IN_NS:-0}" != 1 ]]; then
  build || exit 2
  [[ ${CASES[0]} != build ]] || exit 0
  # 私有的 network namespace：控制 socket 的 abstract 名稱和這個帳號正在跑的 server 互不相干（使用者身分不變、不用 root）
  export OUT IN_NS=1
  exec unshare -c -n bash "$SELF" "$LAYER" "${CASES[@]}"
fi
for c in "${CASES[@]}"; do
  echo "=== $c"
  run "$c"
done
