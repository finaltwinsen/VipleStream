#!/usr/bin/env bash
# §VR-DXVK-SHARE：編譯 share_test.cpp 並對一組 DXVK 的 DLL 跑整套驗證（要有 NVIDIA 卡；不開視窗、不碰 server）。
# 用法（Git Bash 或 MSYS2）：
#   bash run_share_test.sh <放 d3d11.dll 與 dxgi.dll 的目錄> [工作目錄]
#   LAYER=<放 VkLayer_viple_dualgpu.dll／.json 的目錄> 時，另外疊雙顯卡 layer 的單卡模擬跑一輪。
#   兩個檔要在同一個目錄：.json 由 layer 的 build_win.sh 產生，build_mingw/vr 裡只有 DLL，直接指過去會報「layer 沒有啟用」
# 官方 DXVK 在這裡應該每一項共用都失敗（OPEN FAILED），補過的要全部通過。
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DLLS="$(cygpath -u "${1:?要給 DLL 目錄}")"
WORK="$(cygpath -u "${2:-${TEMP:-/tmp}/viple_dxvk_share_test}")"
export PATH="${MINGW_BIN:-/c/msys64/ucrt64/bin}:$PATH" VK_LOADER_LAYERS_DISABLE='~implicit~'
mkdir -p "$WORK" && cd "$WORK" || exit 1
g++ -std=c++17 -O2 -static -o share_test.exe "$HERE/share_test.cpp" -lpsapi -luuid -ldxguid || exit 1
cp -f "$DLLS/d3d11.dll" "$DLLS/dxgi.dll" . || exit 1
# 預設會把 NVIDIA 偽裝成 AMD，小程式就找不到卡
echo 'dxgi.hideNvidiaGpu = False' > dxvk.conf
bad=0
run() {
  rm -f share_test_*.log
  if ./share_test.exe "$@" > out.txt 2> err.txt; then st=ok; else st=FAIL; bad=1; fi
  # 沒有載入 DXVK 時系統的 D3D11 會讓共用成功，變成假的通過。版本行由先建 instance 的 dxgi.dll 寫在 *_dxgi.log
  grep -qs 'DXVK: v' share_test_*.log || { st='NOT DXVK'; bad=1; }
  printf '%-9s %-22s %s\n' "$st" "$*" "$(grep -E '^(kmt|nt|race|rev|first|dual|render|reopen|cost)|BAD|FAILED|failed' out.txt | head -3 | tr '\n' ';')"
}
for m in kmt/wait kmt/flush nt/wait nt/flush kmtmutex ntmutex race-kmtmutex race-ntmutex; do run "$m" 1000; done
for m in kmt/flush nt/flush ntmutex race-ntmutex; do run "$m" 300 300; done
for m in reopen-kmt reopen-nt; do run "$m" 300 300; done
for m in rev-kmt rev-nt rev-ntmutex life sem cross cost-kmt cost-nt cost-ntmutex; do run "$m"; done
# 建立時的清零晚到只在行程剛起來時容易出現，所以各開幾個新行程
for i in 1 2 3 4 5; do for m in first-kmt first-nt first-ntmutex; do run "$m" 20; done; done
run render 200
grep -ho 'DXVK: v.*' share_test_*.log | head -1
if [[ -n "${LAYER:-}" ]]; then
  export VK_ADD_LAYER_PATH="$(cygpath -w "$LAYER")" VK_INSTANCE_LAYERS=VK_LAYER_VIPLE_dualgpu
  export VIPLE_MIRROR_SPLIT=viewport VIPLE_MIRROR_OUT=local VIPLE_MIRROR_MP=0 VIPLE_MIRROR_EYE_RT=512x256
  export VIPLE_MIRROR_DEV_SAME_GPU=1 VIPLE_MIRROR_BDA_DIFF=ignore
  for m in dual-kmt dual-nt dual-kmtmutex dual-ntmutex; do
    run "$m" 300
    cat out.txt err.txt | grep -q 'VIPLE-DUAL-SHARED\] enabled' || { echo "FAIL      layer 沒有啟用共用貼圖"; bad=1; }
  done
fi
[[ $bad == 0 ]] && echo 'RESULT=PASS' || echo 'RESULT=FAIL'
exit $bad
