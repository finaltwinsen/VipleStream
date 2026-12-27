#!/usr/bin/env bash
# §VR-RATE-HZ 單元測試（不連 Qt／OpenXR／SteamVR）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   ratehz_test        頭盔端的判斷（xrratehz.h 的 HzLadder，和 AutoRate 接在一起）
#   hz_roundtrip_test  C2S_HZ／S2C_HZ 的協定往返：頭盔端的 HzLadder 對 host 端的 vr_refresh.h（只靠 TLV 位元組溝通）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
COMMONC=${COMMONCDIR:-$HERE/../../moonlight-common-c/moonlight-common-c/src}
SUNSHINE=${SUNSHINEDIR:-$HERE/../../../Sunshine}
OUTDIR=${OUTDIR:-$HERE/../../../temp/xr_rate_hz}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" "$HERE/ratehz_test.cpp" -o "$OUTDIR/ratehz_test.exe"
"$OUTDIR/ratehz_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" -I"$COMMONC" -I"$SUNSHINE" "$HERE/hz_roundtrip_test.cpp" -o "$OUTDIR/hz_roundtrip_test.exe"
"$OUTDIR/hz_roundtrip_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" "$HERE/hostdominant_test.cpp" -o "$OUTDIR/hostdominant_test.exe"
"$OUTDIR/hostdominant_test.exe"
# §RATE-CAUSE-HOST-DRIFT／§RATE-UP-STALL-1214／§RATE-PROBE-HOST-1214：半速升不回全速（12-14 CachyOS 場次的時間線重播）
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" "$HERE/rateup_1214_test.cpp" -o "$OUTDIR/rateup_1214_test.exe"
"$OUTDIR/rateup_1214_test.exe"
# T42：重啟空檔不觸發自動半速、忽略降速回覆、主機重設回全速、ModeLadder calm() 零星斷流升回
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" -I"$COMMONC" -I"$SUNSHINE" "$HERE/rate_relaunch_test.cpp" -o "$OUTDIR/rate_relaunch_test.exe"
"$OUTDIR/rate_relaunch_test.exe"
# §VR-RATE-GAMEHALF：遊戲穩定跑面板一半時半速＋補幀的降／升回、試升加倍退避、補幀不可用不降
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" "$HERE/gamehalf_test.cpp" -o "$OUTDIR/gamehalf_test.exe"
"$OUTDIR/gamehalf_test.exe"
