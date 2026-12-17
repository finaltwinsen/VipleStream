#!/usr/bin/env bash
# §CM-TASK-GATE：命令列動作結束時，背景的「加入電腦」工作還在跑的測試（Linux；需要 Qt 6 開發套件、OpenSSL、SDL2 標頭）。
#   task_gate_test 工作與擁有者之間的門（app/backend/taskgate.h），只用標準函式庫
#   cli_exit_test  真的 ComputerManager＋CliListApps＋CliPair，對著假主機跑六個情境（見 cli_exit_test.cpp 檔頭）
#
# 用法：bash run.sh [情境…]   （有給情境就只跑那幾個，不跑 task_gate_test）
#   APPDIR    moonlight-qt/app（預設是這個 repo 的）
#   QMDNSDIR  qmdnsengine 子模組的 src（預設 ../../qmdnsengine/qmdnsengine/src；工作樹沒抓子模組時指到別處）
#   OUTDIR    目的檔與執行檔（預設 repo 的 temp，不入 git）
# 整個測試在自己的網路命名空間裡跑（unshare -Urn，不需要 root）：假主機的位址設在 lo 上，碰不到真的網路。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
APP=$(cd "${APPDIR:-$HERE/../../app}" && pwd)
COMMON=$APP/../moonlight-common-c/moonlight-common-c/src
QMDNS=$(cd "${QMDNSDIR:-$HERE/../../qmdnsengine/qmdnsengine/src}" && pwd)
OUT=${OUTDIR:-$HERE/../../../temp/cli_exit}
mkdir -p "$OUT/moc"
OUT=$(cd "$OUT" && pwd)
MOC=${MOC:-$(pkg-config --variable=libexecdir Qt6Core)/moc}

fail=0
if [ $# -eq 0 ]; then
  for san in thread address,undefined; do
    g++ -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=$san -I"$APP" "$HERE/task_gate_test.cpp" -o "$OUT/task_gate_test" -pthread
    echo -n "[$san] "
    "$OUT/task_gate_test" || fail=1
  done
fi

FLAGS="-std=c++20 -O1 -g -fPIC -fno-omit-frame-pointer -fsanitize=address,undefined -w"
INC="-I$APP -I$APP/backend -I$COMMON -I$QMDNS/include -I$QMDNS/../.. -I$OUT/moc $(pkg-config --cflags Qt6Core Qt6Network Qt6Gui Qt6Qml sdl2 openssl)"
LIBS="$(pkg-config --libs Qt6Core Qt6Network Qt6Gui Qt6Qml sdl2 openssl)"
JOBS=${JOBS:-4}

: > "$OUT/units"
for h in backend/computermanager.h backend/computerseeker.h backend/nvhttp.h settings/compatfetcher.h settings/streamingpreferences.h \
         cli/listapps.h cli/pair.h; do
  if grep -q Q_OBJECT "$APP/$h"; then
    m=$OUT/moc/moc_$(basename "$h" .h).cpp
    "$MOC" $INC "$APP/$h" -o "$m"
    echo "$m" >> "$OUT/units"
  fi
done
"$MOC" $INC "$APP/backend/computermanager.cpp" -o "$OUT/moc/computermanager.moc"
for h in "$QMDNS"/include/qmdnsengine/*.h "$QMDNS"/src/*_p.h; do
  if grep -q Q_OBJECT "$h"; then
    m=$OUT/moc/mocq_$(basename "$h" .h).cpp
    "$MOC" $INC "$h" -o "$m"
    echo "$m" >> "$OUT/units"
  fi
done
for c in backend/computermanager backend/computerseeker backend/nvcomputer backend/nvhttp backend/nvapp backend/nvaddress \
         backend/identitymanager backend/nvpairingmanager backend/relaylookup backend/relaytls backend/uiactivity \
         settings/compatfetcher settings/streamingpreferences cli/listapps cli/pair path; do
  echo "$APP/$c.cpp" >> "$OUT/units"
done
ls "$QMDNS"/src/*.cpp >> "$OUT/units"
printf '%s\n' "$HERE/cli_exit_test.cpp" "$HERE/stubs.cpp" >> "$OUT/units"

export FLAGS INC OUT
compile() {
  g++ $FLAGS $INC -I"$(dirname "$1")" -c "$1" -o "$OUT/$(basename "$(dirname "$1")")_$(basename "$1" .cpp).o"
}
export -f compile
xargs -P "$JOBS" -n 1 bash -c 'compile "$0"' < "$OUT/units"
g++ $FLAGS "$OUT"/*.o -o "$OUT/cli_exit_test" $LIBS

for s in ${*:-list-unpaired list-own-stun list-by-name pair-starting exit-mdns exit-mdns-late}; do
  cfg=$(mktemp -d)
  log=$OUT/$s.log
  rc=0
  XDG_CONFIG_HOME=$cfg XDG_CACHE_HOME=$cfg XDG_DATA_HOME=$cfg ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:exitcode=99 \
    UBSAN_OPTIONS=print_stacktrace=1 QT_QPA_PLATFORM=offscreen timeout 90 unshare -Urn bash -c \
    'ip link set lo up && ip addr add 10.99.0.1/24 dev lo && exec "$@"' _ "$OUT/cli_exit_test" "$s" > "$log" 2>&1 || rc=$?
  if [ "$rc" -eq 0 ]; then
    grep "^$s:" "$log"
  else
    fail=1
    echo "$s: FAIL (exit code $rc, log: $log)"
    grep -m 12 "FAIL\|ERROR: AddressSanitizer\|^    #[0-9] \|heap-use-after-free\|runtime error" "$log" || tail -5 "$log"
  fi
done
exit $fail
