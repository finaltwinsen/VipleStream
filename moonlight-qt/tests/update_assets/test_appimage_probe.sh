#!/usr/bin/env bash
# §UPDATE-PROBE：Linux AppImage 更新前試跑 helper 的實測（Git Bash／Linux bash）。
# 從 app/backend/updater.cpp 抽出內嵌的 probe 腳本，用假 AppImage（小 shell script）
# 跑成功、GLIBC 錯誤、逾時卡住、版號不符、沒有執行權限、路徑含空白與中文、
# 沒有 FUSE 退回 extract-and-run，以及 environment 隔離。執行：
#   bash moonlight-qt/tests/update_assets/test_appimage_probe.sh
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
UPDATER=${UPDATER:-$HERE/../../app/backend/updater.cpp}
DEB_HELPER=${DEB_HELPER:-$HERE/../../scripts/linux/client-self-update.sh}
[ -f "$UPDATER" ] || { echo "updater.cpp not found: $UPDATER" >&2; exit 2; }
[ -f "$DEB_HELPER" ] || { echo "deb helper not found: $DEB_HELPER" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/viplestream-probe-test.XXXXXX") || exit 2
cleanup() { rm -rf -- "$WORK"; }
trap cleanup EXIT

PROBE="$WORK/probe.sh"
awk '
    /R"VIPLEPROBE\(/ {
        sub(/^.*R"VIPLEPROBE\(/, "")
        inside = 1
    }
    inside {
        if (index($0, ")VIPLEPROBE\"") > 0) {
            rest = substr($0, 1, index($0, ")VIPLEPROBE\"") - 1)
            if (rest != "") print rest
            exit
        }
        print
    }
' "$UPDATER" | sed 's/\r$//' > "$PROBE"
[ -s "$PROBE" ] || { echo "could not extract probe helper from $UPDATER" >&2; exit 2; }

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); echo "PASS $1"; }
fail() { FAIL=$((FAIL + 1)); echo "FAIL $1: $2"; }

if bash -n "$PROBE"; then
    pass "probe helper syntax"
else
    fail "probe helper syntax" "bash -n failed"
fi
if sh -n "$DEB_HELPER"; then
    pass "deb helper syntax"
else
    fail "deb helper syntax" "sh -n failed"
fi

LAST_OUT=""
LAST_RC=0
run_probe() {
    LAST_OUT=$("$PROBE" "$@" 2>&1)
    LAST_RC=$?
}

expect() {
    local name=$1 want=$2
    if [ "$LAST_RC" -eq "$want" ]; then
        pass "$name (rc=$LAST_RC)"
    else
        fail "$name" "want rc=$want, got rc=$LAST_RC; output: $LAST_OUT"
    fi
}

expect_output() {
    local name=$1 needle=$2
    case "$LAST_OUT" in
        *"$needle"*) pass "$name" ;;
        *) fail "$name" "output did not contain '$needle': $LAST_OUT" ;;
    esac
}

make_appimage() {
    local path=$1
    mkdir -p "$(dirname -- "$path")"
    cat > "$path"
    chmod +x "$path"
}

# 1) 成功，順便確認 probe 的環境隔離（offscreen、沒有 DISPLAY/APPIMAGE、HOME/XDG 在暫存）
GOOD="$WORK/含 空白 與 中文/VipleStream-Client-2.1.204-linux-x64.AppImage"
make_appimage "$GOOD" <<'EOF'
#!/bin/bash
[ "$1" = "--version" ] || { echo "unexpected args: $*" >&2; exit 2; }
[ "$QT_QPA_PLATFORM" = "offscreen" ] || { echo "QT_QPA_PLATFORM=$QT_QPA_PLATFORM" >&2; exit 2; }
[ -z "${DISPLAY:-}" ] || { echo "DISPLAY is set" >&2; exit 2; }
[ -z "${WAYLAND_DISPLAY:-}" ] || { echo "WAYLAND_DISPLAY is set" >&2; exit 2; }
[ -z "${APPIMAGE:-}" ] || { echo "APPIMAGE is set" >&2; exit 2; }
[ -z "${APPIMAGE_EXTRACT_AND_RUN:-}" ] || { echo "APPIMAGE_EXTRACT_AND_RUN is set" >&2; exit 2; }
case "$HOME" in *viplestream-probe.*) ;; *) echo "HOME not isolated: $HOME" >&2; exit 2 ;; esac
case "$XDG_CONFIG_HOME" in *viplestream-probe.*) ;; *) echo "XDG_CONFIG_HOME not isolated: $XDG_CONFIG_HOME" >&2; exit 2 ;; esac
case "$XDG_CACHE_HOME" in *viplestream-probe.*) ;; *) echo "XDG_CACHE_HOME not isolated: $XDG_CACHE_HOME" >&2; exit 2 ;; esac
echo "Redirecting log output to $XDG_CACHE_HOME/x.log"
echo "VipleStream 2.1.204"
EOF
run_probe "$GOOD" 2.1.204
expect "path with spaces and Chinese, success" 0
expect_output "success prints version" "VipleStream 2.1.204"

# 2) GLIBC 太舊
GLIBC="$WORK/glibc.AppImage"
make_appimage "$GLIBC" <<'EOF'
#!/bin/bash
echo "/tmp/VipleStream: /lib/x86_64-linux-gnu/libc.so.6: version 'GLIBC_2.43' not found (required by /tmp/VipleStream)" >&2
exit 127
EOF
run_probe "$GLIBC" 2.1.204
expect "GLIBC too old" 20
expect_output "GLIBC detail kept" "GLIBC_2.43"
expect_output "GLIBC detail says not found" "not found"

# 3) 逾時卡住（1 秒逾時；helper 自己回 22）
HANG="$WORK/hang.AppImage"
make_appimage "$HANG" <<'EOF'
#!/bin/bash
sleep 30
echo "VipleStream 2.1.204"
EOF
run_probe "$HANG" 2.1.204 1
expect "hanging AppImage times out" 22
expect_output "timeout diagnostic" "timed out"

# 4) 版號不符
MISMATCH="$WORK/mismatch.AppImage"
make_appimage "$MISMATCH" <<'EOF'
#!/bin/bash
echo "VipleStream 2.1.203"
EOF
run_probe "$MISMATCH" 2.1.204
expect "version mismatch" 21
expect_output "mismatch reports got version" "2.1.203"
expect_output "mismatch reports expected version" "2.1.204"

# 5) 沒有執行權限（一般檔案，沒有 execute bit；Windows Git Bash 用無 shebang 的檔）
NOEXEC="$WORK/noexec.AppImage"
printf 'this is not an executable AppImage\n' > "$NOEXEC"
chmod 0644 "$NOEXEC" 2>/dev/null || true
run_probe "$NOEXEC" 2.1.204
expect "not executable" 23
expect_output "not executable diagnostic" "not executable"

# 6) 沒有 FUSE：第一次輸出 libfuse 錯誤，帶 APPIMAGE_EXTRACT_AND_RUN=1 第二次成功
FUSE="$WORK/fuse.AppImage"
make_appimage "$FUSE" <<'EOF'
#!/bin/bash
if [ "${APPIMAGE_EXTRACT_AND_RUN:-}" = "1" ]; then
    echo "VipleStream 2.1.204"
    exit 0
fi
echo "dlopen(): error loading libfuse.so.2" >&2
echo "AppImages require FUSE to run." >&2
exit 1
EOF
run_probe "$FUSE" 2.1.204
expect "no FUSE falls back to extract-and-run" 0
expect_output "FUSE fallback prints version" "VipleStream 2.1.204"
expect_output "FUSE fallback is logged" "appimage-extract-and-run"

echo "appimage probe: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
