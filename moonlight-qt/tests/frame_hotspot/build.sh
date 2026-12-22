#!/usr/bin/env bash
# §HOTSPOT-5G-FALLBACK 單元測試。純邏輯：開發機 msys2 ucrt64 或 Linux 的 g++；流程（假的 softapmanager）只在 Linux 跑。
# 執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
COMMONC=${COMMONC:-$HERE/../../moonlight-common-c/moonlight-common-c/src}
OUTDIR=${OUTDIR:-$HERE/../../../temp/frame_hotspot}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" -I"$COMMONC" "$HERE/logic_test.cpp" -o "$OUTDIR/logic_test.exe"
"$OUTDIR/logic_test.exe"
if [ "$(uname -s)" = Linux ]; then
  gen="$OUTDIR/framehotspot_test.h"
  sed -E \
    -e 's|static constexpr const char\* kSocket = "/run/softapmanager.socket";|static inline const std::string kSocketS = std::string(getenv("VIPLE_TEST_RUN")) + "/softapmanager.socket"; static inline const char* const kSocket = kSocketS.c_str();|' \
    -e 's|static constexpr const char\* kLastState = "/run/softapmanager.laststate";|static inline const std::string kLastStateS = std::string(getenv("VIPLE_TEST_RUN")) + "/softapmanager.laststate"; static inline const char* const kLastState = kLastStateS.c_str();|' \
    -e 's|static int wifiMhz\(const char\* ifName\)|static int wifiMhz(const char* ifName) { return testMhz(ifName); }\n    static int realWifiMhz(const char* ifName)|' \
    -e 's|(constexpr int kJoinWaitS = )45|\12|; s|(constexpr int kLanIdleGraceS = )8|\11|; s|(constexpr int kUserApRecordGraceS = )20|\11|; s|(constexpr int kLinkReadMinS = )10|\11|' \
    "$APP/streaming/framehotspot.h" > "$gen"
  # 改名或改寫法讓上面任何一條對不上時要失敗，不可以默默測到真的 /run
  if grep -q '"/run/softapmanager' "$gen" || ! grep -q 'realWifiMhz' "$gen" || [ "$(grep -cE 'constexpr int k(JoinWaitS = 2|LanIdleGraceS = 1|UserApRecordGraceS = 1|LinkReadMinS = 1);' "$gen")" != 4 ]; then
    echo "framehotspot.h changed: update the substitutions in build.sh" >&2
    exit 1
  fi
  g++ -std=c++17 -O1 -g -Wall -Wextra -fsanitize=address,undefined -pthread -DVIPLE_HOTSPOT_5G_SWITCH=1 -I"$HERE/stubs" -I"$OUTDIR" -I"$APP" -I"$APP/streaming" -I"$COMMONC" \
    "$HERE/flow_test.cpp" -o "$OUTDIR/flow_test"
  run=$(mktemp -d)
  rc=0
  VIPLE_TEST_RUN="$run" "$OUTDIR/flow_test" || rc=$?
  rm -rf -- "${run:?}"
  exit "$rc"
fi
