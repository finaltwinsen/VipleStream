#!/usr/bin/env bash
# VipleStream §SELF-UPDATE — .deb 更新 helper 的失敗保留／模擬／修復實測（Git Bash 可跑）。
#
# 用假的 apt-get／dpkg／dpkg-deb／dpkg-query／systemctl 跑真正的 self-update-helper.sh 邏輯。
# helper 為了安全把 PATH、/var/cache 與 /usr/bin/viplestream-server 寫死，測試在建置前把這幾處
# 換成暫存目錄（其餘邏輯原樣執行），涵蓋：apt 模擬相依不符、apt 模擬被鎖、apt 實際安裝失敗、
# dpkg 半套狀態（iU／iF／reinst-required）下一次修復、沒有 apt 時的 Depends 比對與 dpkg --dry-run、
# 舊 dpkg 退回 --no-act、dpkg 被鎖、實際安裝失敗、新版試跑失敗、下載檔壞掉。
# 執行：bash Sunshine/tests/portable/test_self_update_helper_deb.sh
set -u

HERE=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd)
SUNSHINE=$(CDPATH= cd -P -- "$HERE/../.." && pwd)
HELPER_SRC=$SUNSHINE/src_assets/linux/misc/self-update-helper.sh
LAYOUT_SRC=$SUNSHINE/packaging/linux/portable/layout-common.sh
[ -f "$HELPER_SRC" ] || { echo "helper not found: $HELPER_SRC" >&2; exit 2; }
[ -f "$LAYOUT_SRC" ] || { echo "layout-common.sh not found: $LAYOUT_SRC" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/viplestream-helper-test.XXXXXX") || exit 2
cleanup() { rm -rf -- "$WORK"; }
trap cleanup EXIT

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); echo "PASS $1"; }
fail() { FAIL=$((FAIL + 1)); echo "FAIL $1: $2"; }

FAKEBIN=$WORK/fakebin
PROBE_DIR=$WORK/probe
PROBE_BIN=$PROBE_DIR/viplestream-server
PROBE_LOG=$WORK/probe.log
FAKE_LOG=$WORK/fake.log
SYSTEMCTL_LOG=$WORK/systemctl.log
FAKE_STATE=$WORK/dpkg-state
DEB=$WORK/VipleStream-Server-2.1.205-linux-x64.deb
HELPER_DIR=$WORK/helper
HELPER=$HELPER_DIR/self-update
DEB_SHA=
mkdir -p "$FAKEBIN" "$PROBE_DIR" "$HELPER_DIR"

# --- 檢查真正的 helper 語法 ---
if sh -n "$HELPER_SRC"; then pass "helper sh -n"; else fail "helper sh -n" "sh -n failed"; fi
if bash -n "$HELPER_SRC"; then pass "helper bash -n"; else fail "helper bash -n" "bash -n failed"; fi
if sh -n "$LAYOUT_SRC"; then pass "layout-common.sh sh -n"; else fail "layout-common.sh sh -n" "sh -n failed"; fi

# --- 假的 probe 執行檔 ---
cat > "$PROBE_BIN" <<'EOF'
#!/bin/sh
[ -n "${FAKE_PROBE_LOG:-}" ] && printf 'probe %s\n' "$*" >> "$FAKE_PROBE_LOG"
echo "viplestream-server ${FAKE_APP_VER:-2.1.205}"
exit "${FAKE_PROBE_RC:-0}"
EOF
chmod 755 "$PROBE_BIN"

# --- 共用假工具函式 ---
cat > "$FAKEBIN/fakelib.sh" <<'EOF'
# 假工具共用：狀態檔每行 pkg|Status-Abbrev|Version。
fake_state_set() {
  fss_pkg=$1
  fss_status=$2
  fss_ver=$3
  fss_tmp="$FAKE_STATE.tmp.$$"
  if [ -f "$FAKE_STATE" ]; then
    awk -F'|' -v p="$fss_pkg" -v s="$fss_status" -v v="$fss_ver" '
      BEGIN { done = 0 }
      $1 == p { if (!done) { print p "|" s "|" v; done = 1 }; next }
      { print }
      END { if (!done) print p "|" s "|" v }
    ' "$FAKE_STATE" > "$fss_tmp" && mv -f -- "$fss_tmp" "$FAKE_STATE"
  else
    printf '%s|%s|%s\n' "$fss_pkg" "$fss_status" "$fss_ver" > "$FAKE_STATE"
  fi
}
fake_state_get() {
  fg_status=
  fg_version=
  [ -f "$FAKE_STATE" ] || return 1
  fg_line=$(awk -F'|' -v p="$1" '$1 == p { print $2 "|" $3; exit }' "$FAKE_STATE")
  [ -n "$fg_line" ] || return 1
  fg_status=${fg_line%%|*}
  fg_version=${fg_line#*|}
  return 0
}
fake_deb_field() {
  awk -v f="$2" 'index($0, f ": ") == 1 { print substr($0, length(f) + 3); exit }' "$1"
}
fake_log() {
  [ -n "${FAKE_LOG:-}" ] && printf '%s\n' "$*" >> "$FAKE_LOG"
}
EOF

cat > "$FAKEBIN/dpkg-deb" <<'EOF'
#!/bin/sh
set -u
. "$FAKE_TOOLS_DIR/fakelib.sh"
fake_log "dpkg-deb $*"
if [ "${1:-}" = "-f" ] && [ "$#" -ge 3 ]; then
  val=$(fake_deb_field "$2" "$3")
  [ -n "$val" ] && printf '%s\n' "$val"
  exit 0
fi
exit 1
EOF

cat > "$FAKEBIN/dpkg-query" <<'EOF'
#!/bin/sh
set -u
. "$FAKE_TOOLS_DIR/fakelib.sh"
fake_log "dpkg-query $*"
dpq_pkg=
while [ "$#" -gt 0 ]; do
  case "$1" in
    -W) ;;
    -f) shift ;;
    -f=*) ;;
    *) dpq_pkg=$1 ;;
  esac
  shift
done
[ -n "$dpq_pkg" ] || exit 1
fake_state_get "$dpq_pkg" || exit 1
printf '%s|%s\n' "$fg_status" "$fg_version"
exit 0
EOF

cat > "$FAKEBIN/dpkg" <<'EOF'
#!/bin/sh
set -u
. "$FAKE_TOOLS_DIR/fakelib.sh"
fake_log "dpkg $*"
if [ "${1:-}" = "--validate-version" ]; then
  case "${2:-}" in
    '' | *[[:space:]]*) exit 1 ;;
    *) exit 0 ;;
  esac
fi
if [ "${1:-}" = "--compare-versions" ]; then
  [ "$#" -eq 4 ] || exit 2
  awk -v a="$2" -v op="$3" -v b="$4" '
    function num(s) { sub(/[^0-9].*$/, "", s); return s + 0 }
    BEGIN {
      na = split(a, aa, "."); nb = split(b, bb, ".");
      n = (na > nb) ? na : nb; r = 0;
      for (i = 1; i <= n; i++) {
        x = (i <= na) ? num(aa[i]) : 0;
        y = (i <= nb) ? num(bb[i]) : 0;
        if (x < y) { r = -1; break }
        if (x > y) { r = 1; break }
      }
      ok = (op == "lt" && r < 0) || (op == "le" && r <= 0) || (op == "eq" && r == 0) ||
           (op == "ge" && r >= 0) || (op == "gt" && r > 0);
      exit ok ? 0 : 1
    }
  '
  exit $?
fi
if [ "${1:-}" = "--dry-run" ] || [ "${1:-}" = "--no-act" ]; then
  dpkm=$1
  unsupported=${FAKE_DPKG_UNSUPPORTED:-}
  if [ "$dpkm" = "--dry-run" ] && { [ "$unsupported" = dry ] || [ "$unsupported" = both ]; }; then
    echo "dpkg: unknown option --dry-run" >&2
    exit 2
  fi
  if [ "$dpkm" = "--no-act" ] && { [ "$unsupported" = noact ] || [ "$unsupported" = both ]; }; then
    echo "dpkg: unknown option --no-act" >&2
    exit 2
  fi
  rc=${FAKE_DPKG_DRYRUN_RC:-0}
  [ -n "${FAKE_DPKG_DRYRUN_MSG:-}" ] && printf '%s\n' "$FAKE_DPKG_DRYRUN_MSG" >&2
  [ "$rc" = 0 ] && printf 'Preparing to unpack %s ...\n' "${3:-package}"
  exit "$rc"
fi
if [ "${1:-}" = "--unpack" ] && [ "$#" -eq 2 ]; then
  fake_state_set viplestream-server iU "$(fake_deb_field "$2" Version)"
  exit 0
fi
if [ "${1:-}" = "-i" ] && [ "$#" -ge 2 ]; then
  deb=$2
  rc=${FAKE_DPKG_INSTALL_RC:-0}
  [ -n "${FAKE_DPKG_INSTALL_MSG:-}" ] && printf '%s\n' "$FAKE_DPKG_INSTALL_MSG" >&2
  if [ "$rc" = 0 ]; then
    ver=$(fake_deb_field "$deb" Version)
    fake_state_set viplestream-server "${FAKE_DPKG_INSTALL_STATUS:-ii}" "$ver"
  elif [ -n "${FAKE_DPKG_PARTIAL_STATUS:-}" ]; then
    ver=$(fake_deb_field "$deb" Version)
    fake_state_set viplestream-server "$FAKE_DPKG_PARTIAL_STATUS" "$ver"
  fi
  exit "$rc"
fi
exit 2
EOF

cat > "$FAKEBIN/apt-get" <<'EOF'
#!/bin/sh
set -u
. "$FAKE_TOOLS_DIR/fakelib.sh"
fake_log "apt-get $*"
sim=0
reinstall=0
deb=
for arg in "$@"; do
  case "$arg" in
    -s | --simulate) sim=1 ;;
    --reinstall) reinstall=1 ;;
    *.deb)
      case "$arg" in
        */*) deb=$arg ;;
      esac
      ;;
  esac
done
if [ "$sim" = 1 ]; then
  rc=${FAKE_APT_SIM_RC:-0}
  [ -n "${FAKE_APT_SIM_MSG:-}" ] && printf '%s\n' "$FAKE_APT_SIM_MSG" >&2
  [ "$rc" = 0 ] && echo "Inst viplestream-server (2.1.205 local [amd64])"
  exit "$rc"
fi
rc=${FAKE_APT_INSTALL_RC:-0}
[ -n "${FAKE_APT_INSTALL_MSG:-}" ] && printf '%s\n' "$FAKE_APT_INSTALL_MSG" >&2
if [ "$rc" = 0 ]; then
  [ -n "$deb" ] || { echo "apt-get fake: no local .deb argument" >&2; exit 2; }
  newv=$(fake_deb_field "$deb" Version)
  have=0
  if fake_state_get viplestream-server; then have=1; fi
  if [ "$have" = 1 ] && [ "$fg_version" = "$newv" ]; then
    # 跟真的 apt 一樣：同一版裝到一半時 --reinstall 會失敗，不加才會把設定做完
    if [ "$fg_status" != ii ] && [ "$reinstall" = 1 ]; then
      echo "E: Internal Error, No file name for viplestream-server:amd64" >&2
      exit 100
    fi
    if [ "$fg_status" = ii ] && [ "$reinstall" != 1 ]; then
      echo "viplestream-server is already the newest version ($newv)."
      exit 0
    fi
  fi
  fake_state_set viplestream-server ii "$newv"
  echo "Setting up viplestream-server ($newv) ..."
  exit 0
fi
if [ -n "${FAKE_APT_PARTIAL_STATUS:-}" ] && [ -n "$deb" ]; then
  newv=$(fake_deb_field "$deb" Version)
  fake_state_set viplestream-server "$FAKE_APT_PARTIAL_STATUS" "$newv"
fi
exit "$rc"
EOF

cat > "$FAKEBIN/systemctl" <<'EOF'
#!/bin/sh
set -u
. "$FAKE_TOOLS_DIR/fakelib.sh"
fake_log "systemctl $*"
[ -n "${FAKE_SYSTEMCTL_LOG:-}" ] && printf 'systemctl %s\n' "$*" >> "$FAKE_SYSTEMCTL_LOG"
exit 0
EOF

# Git Bash 的 install -d -m 0700／stat 在 Windows 上不照 POSIX：測試版 helper 改用 mkdir -p，
# 並由假的 stat 回報 root 與 0700，讓原本的 cache 安全檢查照原樣執行。
cat > "$FAKEBIN/stat" <<'EOF'
#!/bin/sh
printf '0 700\n'
EOF

chmod 755 "$FAKEBIN"/*.sh "$FAKEBIN/dpkg-deb" "$FAKEBIN/dpkg-query" "$FAKEBIN/dpkg" "$FAKEBIN/apt-get" "$FAKEBIN/systemctl" "$FAKEBIN/stat"

# --- 把 helper 的系統路徑改成暫存目錄（其餘內容照原樣） ---
cp -f -- "$LAYOUT_SRC" "$HELPER_DIR/layout-common.sh"
awk -v fakebin="$FAKEBIN" -v cachebase="$WORK/cache" -v probebin="$PROBE_BIN" '
  {
    gsub(/PATH=\/usr\/sbin:\/usr\/bin:\/sbin:\/bin/, "PATH=" fakebin ":/usr/bin:/bin")
    gsub(/CACHE_BASE=\/var\/cache\/viplestream-server/, "CACHE_BASE=" cachebase)
    gsub(/install -d -m 0755/, "mkdir -p")
    gsub(/install -d -m 0700/, "mkdir -p")
    gsub(/-o root -g root /, "")
    gsub(/\/usr\/bin\/viplestream-server/, probebin)
    print
  }
' "$HELPER_SRC" > "$HELPER" || exit 2
chmod 755 "$HELPER"

make_deb() {
  mkdir -p "$WORK/pkg"
  cat > "$DEB" <<EOF
Package: viplestream-server
Version: $1
Depends: $2
EOF
  DEB_SHA=$(sha256sum "$DEB" | awk '{print $1}')
}

write_state() {
  cat > "$FAKE_STATE"
}

reset_scenario() {
  APT_SIM_RC=0
  APT_SIM_MSG=
  APT_INSTALL_RC=0
  APT_INSTALL_MSG=
  APT_PARTIAL_STATUS=
  DPKG_DRYRUN_RC=0
  DPKG_DRYRUN_MSG=
  DPKG_UNSUPPORTED=
  DPKG_INSTALL_RC=0
  DPKG_INSTALL_MSG=
  DPKG_PARTIAL_STATUS=
  PROBE_RC=0
  SHA_OVERRIDE=
}

run_helper() {
  local reinstall=${1:-0}
  : > "$FAKE_LOG"
  : > "$PROBE_LOG"
  : > "$SYSTEMCTL_LOG"
  LAST_OUT=$(
    cd "$WORK" && env \
      FAKE_TOOLS_DIR="$FAKEBIN" \
      FAKE_LOG="$FAKE_LOG" \
      FAKE_STATE="$FAKE_STATE" \
      FAKE_PROBE_LOG="$PROBE_LOG" \
      FAKE_PROBE_RC="${PROBE_RC:-0}" \
      FAKE_APT_SIM_RC="${APT_SIM_RC:-0}" \
      FAKE_APT_SIM_MSG="${APT_SIM_MSG:-}" \
      FAKE_APT_INSTALL_RC="${APT_INSTALL_RC:-0}" \
      FAKE_APT_INSTALL_MSG="${APT_INSTALL_MSG:-}" \
      FAKE_APT_PARTIAL_STATUS="${APT_PARTIAL_STATUS:-}" \
      FAKE_DPKG_DRYRUN_RC="${DPKG_DRYRUN_RC:-0}" \
      FAKE_DPKG_DRYRUN_MSG="${DPKG_DRYRUN_MSG:-}" \
      FAKE_DPKG_UNSUPPORTED="${DPKG_UNSUPPORTED:-}" \
      FAKE_DPKG_INSTALL_RC="${DPKG_INSTALL_RC:-0}" \
      FAKE_DPKG_INSTALL_MSG="${DPKG_INSTALL_MSG:-}" \
      FAKE_DPKG_PARTIAL_STATUS="${DPKG_PARTIAL_STATUS:-}" \
      FAKE_SYSTEMCTL_LOG="$SYSTEMCTL_LOG" \
      sh "$HELPER" "$DEB" "${SHA_OVERRIDE:-$DEB_SHA}" "$reinstall" 2>&1
  )
  LAST_RC=$?
  LOG_TEXT=$(cat "$FAKE_LOG" 2>/dev/null || true)
}

expect_rc() {
  local name=$1 want=$2
  if [ "$LAST_RC" -eq "$want" ]; then
    pass "$name (rc=$LAST_RC)"
  else
    fail "$name" "want rc=$want got rc=$LAST_RC; output: $LAST_OUT"
  fi
}

expect_out() {
  local name=$1 needle=$2
  case "$LAST_OUT" in
    *"$needle"*) pass "$name" ;;
    *) fail "$name" "output did not contain '$needle': $LAST_OUT" ;;
  esac
}

expect_log() {
  local name=$1 needle=$2
  case "$LOG_TEXT" in
    *"$needle"*) pass "$name" ;;
    *) fail "$name" "fake log did not contain '$needle': $LOG_TEXT" ;;
  esac
}

reject_log() {
  local name=$1 needle=$2
  case "$LOG_TEXT" in
    *"$needle"*) fail "$name" "fake log unexpectedly contained '$needle': $LOG_TEXT" ;;
    *) pass "$name" ;;
  esac
}

expect_state() {
  local name=$1 want_status=$2 want_ver=$3
  local got
  got=$(awk -F'|' -v p="viplestream-server" '$1 == p { print $2 "|" $3; exit }' "$FAKE_STATE" 2>/dev/null)
  if [ "$got" = "$want_status|$want_ver" ]; then
    pass "$name"
  else
    fail "$name" "dpkg state was '$got', want '$want_status|$want_ver'"
  fi
}

expect_no_systemctl() {
  if [ -s "$SYSTEMCTL_LOG" ]; then
    fail "$1" "systemctl was called: $(cat "$SYSTEMCTL_LOG")"
  else
    pass "$1"
  fi
}

expect_probed() {
  if grep -q '^probe ' "$PROBE_LOG" 2>/dev/null; then
    pass "$1"
  else
    fail "$1" "probe was not run"
  fi
}

expect_not_probed() {
  if [ -s "$PROBE_LOG" ]; then
    fail "$1" "probe ran unexpectedly: $(cat "$PROBE_LOG")"
  else
    pass "$1"
  fi
}

BASE_STATE='viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
openssl|ii|3.0.13'

# ---------------------------------------------------------------------------
# 1) apt 模擬相依不符：不安裝、不動舊檔，回 7
# ---------------------------------------------------------------------------
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
$BASE_STATE
EOF
APT_SIM_RC=100
APT_SIM_MSG="E: Unable to correct problems, you have held broken packages."
run_helper 0
expect_rc "apt simulation dependency mismatch exits 7" 7
expect_out "apt simulation failure reason says untouched" "apt-get -s install rejected it (dependencies are not satisfied); previous version untouched"
expect_log "apt simulation was run" "apt-get -s install"
reject_log "apt simulation failure did not run apt-get install" "apt-get install -y"
reject_log "apt simulation failure did not run dpkg -i" "dpkg -i"
reject_log "apt simulation failure did not run dpkg --dry-run" "dpkg --dry-run"
expect_state "apt simulation failure kept old dpkg state" ii 2.1.204
expect_not_probed "apt simulation failure did not probe"
expect_no_systemctl "apt simulation failure did not call systemctl"

# ---------------------------------------------------------------------------
# 2) apt 模擬成功、實際安裝成功
# ---------------------------------------------------------------------------
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
$BASE_STATE
EOF
APT_SIM_RC=0
APT_INSTALL_RC=0
run_helper 0
expect_rc "apt upgrade succeeds" 0
expect_log "apt simulation ran before install" "apt-get -s install"
expect_log "apt install actually ran" "apt-get install -y"
expect_state "apt upgrade updated dpkg state" ii 2.1.205
expect_probed "apt upgrade probed new binary"
expect_no_systemctl "apt upgrade did not call systemctl"

# ---------------------------------------------------------------------------
# 3) apt 實際安裝失敗（模擬通過）：不退回 dpkg，回 2，可留下半套待下次修復
# ---------------------------------------------------------------------------
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
$BASE_STATE
EOF
APT_SIM_RC=0
APT_INSTALL_RC=100
APT_INSTALL_MSG="dpkg: error processing archive package.deb (--unpack): unable to create ... No space left on device"
APT_PARTIAL_STATUS=iU
run_helper 0
expect_rc "apt actual install failure exits 2" 2
expect_out "apt actual install failure names disk space" "install failed: not enough disk space; previous version may be incomplete"
expect_log "apt actual failure ran simulation" "apt-get -s install"
expect_log "apt actual failure ran actual install" "apt-get install -y"
reject_log "apt actual failure did not fall back to dpkg -i" "dpkg -i"
reject_log "apt actual failure did not fall back to apt-get -f" "apt-get -f"
expect_state "apt actual failure may leave partial state" iU 2.1.205
expect_not_probed "apt actual failure did not probe"

# 4) 同一個半套狀態，下一次更新（相依已滿足）重新拆封再補完設定
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
viplestream-server|iU|2.1.205
libc6|ii|2.35-0ubuntu3
openssl|ii|3.0.13
EOF
run_helper 0
expect_rc "partial iU same version repaired" 0
expect_out "partial state logged" "viplestream-server is in a partial dpkg state (2.1.205); will reinstall/configure it"
expect_log "partial state unpacked the same version again" "dpkg --unpack"
reject_log "partial state did not use --reinstall" "--reinstall"
expect_log "partial state configured by apt" "apt-get install -y --no-remove"
expect_state "partial iU state became installed" ii 2.1.205
expect_probed "partial repair probed new binary"

# 5) iF 與 reinst-required（第三欄 R）也重新拆封
for st in iF iiR; do
  reset_scenario
  make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
  write_state <<EOF
viplestream-server|$st|2.1.205
libc6|ii|2.35-0ubuntu3
openssl|ii|3.0.13
EOF
  run_helper 0
  expect_rc "partial $st same version repaired" 0
  expect_log "partial $st unpacked again" "dpkg --unpack"
  reject_log "partial $st did not use --reinstall" "--reinstall"
  expect_state "partial $st became installed" ii 2.1.205
done

# 6) 半套且這次相依仍不符：回 7 不動舊檔；修復後下一次更新成功
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
viplestream-server|iF|2.1.204
libc6|ii|2.35-0ubuntu3
openssl|ii|3.0.13
EOF
APT_SIM_RC=100
APT_SIM_MSG="E: Unable to correct problems, you have held broken packages."
run_helper 0
expect_rc "partial state with unsatisfied deps exits 7" 7
expect_state "partial state stays until dependencies are fixed" iF 2.1.204
reject_log "partial unsatisfied deps did not run actual install" "apt-get install -y"
reset_scenario
run_helper 0
expect_rc "next update repairs partial state" 0
reject_log "next update did not unpack by hand" "dpkg --unpack"
expect_state "repaired partial state became installed" ii 2.1.205

# ---------------------------------------------------------------------------
# 7) apt 被別的程式鎖住：模擬失敗要當暫時性（回 2），不當成這版裝不了
# ---------------------------------------------------------------------------
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
$BASE_STATE
EOF
APT_SIM_RC=100
APT_SIM_MSG="E: Could not get lock /var/lib/dpkg/lock-frontend. It is held by process 4242 (apt-get)"
run_helper 0
expect_rc "apt lock during simulation exits 2" 2
expect_out "apt lock says postponed" "install postponed: apt-get simulation failed because apt is locked"
expect_log "apt lock ran simulation only" "apt-get -s install"
reject_log "apt lock did not run actual install" "apt-get install -y"
expect_state "apt lock kept old state" ii 2.1.204
expect_not_probed "apt lock did not probe"

# apt 模擬因磁碟空間失敗：也是暫時性（回 2），不記成這版裝不了
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
$BASE_STATE
EOF
APT_SIM_RC=100
APT_SIM_MSG="E: You don't have enough free space in /var/cache/apt/archives/."
run_helper 0
expect_rc "apt simulation disk space exits 2" 2
expect_out "apt simulation disk space says not enough disk space" "apt-get simulation failed: not enough disk space; nothing was changed"
reject_log "apt simulation disk space did not run actual install" "apt-get install -y"
expect_state "apt simulation disk space kept old state" ii 2.1.204

# 模擬通過後，真正安裝時才被另一個 apt 鎖住：回 2，狀態檔最後一行說鎖住
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
$BASE_STATE
EOF
APT_INSTALL_RC=100
APT_INSTALL_MSG="E: Could not get lock /var/lib/dpkg/lock-frontend. It is held by process 777 (apt-get)"
run_helper 0
expect_rc "apt lock during actual install exits 2" 2
expect_out "apt actual lock names lock reason" "install failed: apt-get is locked by another process; previous version may be incomplete"
reject_log "apt actual lock did not fall back to dpkg" "dpkg -i"
expect_state "apt actual lock kept old state" ii 2.1.204

# ---------------------------------------------------------------------------
# 8) 沒有 apt：Depends 滿足（含 | 替代與版本比較）才跑 dpkg --dry-run 與 dpkg -i
# ---------------------------------------------------------------------------
mv -f "$FAKEBIN/apt-get" "$FAKEBIN/apt-get.off"

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
openssl|ii|3.0.13
EOF
run_helper 0
expect_rc "no-apt satisfied deps installs" 0
expect_log "no-apt compared Depends via dpkg-query" "dpkg-query -W"
expect_log "no-apt ran dpkg --dry-run" "dpkg --dry-run -i"
expect_log "no-apt ran dpkg -i" "dpkg -i"
reject_log "no-apt did not call apt-get" "apt-get "
expect_state "no-apt updated dpkg state" ii 2.1.205
expect_probed "no-apt probed new binary"
expect_no_systemctl "no-apt did not call systemctl"

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.36), libssl3 | openssl"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
openssl|ii|3.0.13
EOF
run_helper 0
expect_rc "no-apt unsatisfied versioned dep exits 7" 7
expect_out "no-apt names missing dependency" "missing dependency: libc6 (>= 2.36)"
expect_out "no-apt deps failure kept previous version" "previous version untouched"
reject_log "no-apt unsatisfied dep did not dry-run" "dpkg --dry-run"
reject_log "no-apt unsatisfied dep did not dpkg -i" "dpkg -i"
expect_state "no-apt unsatisfied dep kept old state" ii 2.1.204

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35), libssl3 | openssl"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
EOF
run_helper 0
expect_rc "no-apt unsatisfied alternatives exits 7" 7
expect_out "no-apt names missing alternative clause" "missing dependency: libssl3 | openssl"
reject_log "no-apt missing alternative did not dpkg -i" "dpkg -i"

# Depends 欄位空（沒有相依）也可以安裝：fake dpkg-deb 找不到欄位輸出空行
reset_scenario
make_deb 2.1.205 ""
write_state <<EOF
viplestream-server|ii|2.1.204
EOF
run_helper 0
expect_rc "no-apt empty Depends installs" 0
expect_log "no-apt empty Depends ran dpkg --dry-run" "dpkg --dry-run -i"

# ---------------------------------------------------------------------------
# 9) 沒有 apt：dpkg --dry-run 拒絕 / 被鎖 / 舊版 dpkg 退回 --no-act / 實際失敗
# ---------------------------------------------------------------------------
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35)"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
EOF
DPKG_DRYRUN_RC=1
DPKG_DRYRUN_MSG="dpkg: error: parsing file '/var/lib/dpkg/status' near line 1: bad archive"
run_helper 0
expect_rc "dpkg dry-run rejection exits 7" 7
expect_out "dpkg dry-run rejection reason" "dpkg --dry-run rejected it; nothing was changed"
expect_log "dpkg dry-run was run" "dpkg --dry-run -i"
reject_log "dpkg dry-run rejection did not dpkg -i" "dpkg -i"
expect_state "dpkg dry-run rejection kept old state" ii 2.1.204

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35)"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
EOF
DPKG_DRYRUN_RC=2
DPKG_DRYRUN_MSG="dpkg: error: unable to acquire the dpkg frontend lock (/var/lib/dpkg/lock-frontend), is another process using it?"
run_helper 0
expect_rc "dpkg lock during dry-run exits 2" 2
expect_out "dpkg lock says postponed" "install postponed: dpkg is locked"
reject_log "dpkg lock dry-run did not dpkg -i" "dpkg -i"
expect_state "dpkg lock dry-run kept old state" ii 2.1.204

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35)"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
EOF
DPKG_UNSUPPORTED=dry
run_helper 0
expect_rc "old dpkg falls back to --no-act" 0
expect_log "old dpkg tried --dry-run" "dpkg --dry-run -i"
expect_log "old dpkg used --no-act" "dpkg --no-act -i"
expect_log "old dpkg then installed" "dpkg -i"
expect_state "old dpkg fallback installed new version" ii 2.1.205

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35)"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
EOF
DPKG_UNSUPPORTED=both
run_helper 0
expect_rc "dpkg without any simulation relies on Depends" 0
expect_out "dpkg without simulation warns" "WARN: this dpkg cannot simulate an install; relied on the Depends check"
expect_log "dpkg without simulation still installed" "dpkg -i"
expect_state "dpkg without simulation installed new version" ii 2.1.205

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35)"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
EOF
DPKG_INSTALL_RC=1
DPKG_INSTALL_MSG="dpkg: error processing archive package.deb (--unpack): No space left on device"
DPKG_PARTIAL_STATUS=iU
run_helper 0
expect_rc "dpkg actual failure exits 2" 2
expect_out "dpkg actual failure names disk space" "install failed: not enough disk space; previous version may be incomplete"
expect_state "dpkg actual failure left partial state" iU 2.1.205

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35)"
write_state <<EOF
viplestream-server|iU|2.1.205
libc6|ii|2.35-0ubuntu3
EOF
run_helper 0
expect_rc "no-apt next update repairs partial dpkg state" 0
expect_log "no-apt partial repair reinstalled" "dpkg -i"
expect_state "no-apt partial repair became installed" ii 2.1.205

# ---------------------------------------------------------------------------
# 10) 新版裝好但起不來回 5；下載檔壞掉回 4 且不執行任何安裝
# ---------------------------------------------------------------------------
reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35)"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
EOF
PROBE_RC=1
run_helper 0
expect_rc "new binary probe failure exits 5" 5
expect_out "probe failure reason" "installed viplestream-server 2.1.205, but it does not start (exit 1)"
expect_state "probe failure installed package state" ii 2.1.205

reset_scenario
make_deb 2.1.205 "libc6 (>= 2.35)"
write_state <<EOF
viplestream-server|ii|2.1.204
libc6|ii|2.35-0ubuntu3
EOF
SHA_OVERRIDE=0000000000000000000000000000000000000000000000000000000000000000
run_helper 0
expect_rc "bad package checksum rejected" 4
expect_out "bad checksum reason" "sha256 mismatch"
reject_log "bad checksum did not run apt-get" "apt-get"
reject_log "bad checksum did not run dpkg -i" "dpkg -i"
expect_state "bad checksum kept old state" ii 2.1.204
expect_not_probed "bad checksum did not probe"

mv -f "$FAKEBIN/apt-get.off" "$FAKEBIN/apt-get"

echo "self-update helper .deb: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
