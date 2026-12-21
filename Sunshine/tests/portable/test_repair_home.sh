#!/bin/sh
# VipleStream § LINUX-PORTABLE — repair_home_parents／repair_config_dirs 的非 root 單元測試。
# 不需要容器、root 或 fakeroot：以 VIPLE_INSTALL_LIB_ONLY=1 source install.sh 後覆寫擁有者判斷函式。
# POSIX sh；不用 local，保持純 LF 換行。

set -u
export LC_ALL=C

SCRIPT_DIR=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd) || exit 2
INSTALL_SH=${1:-$SCRIPT_DIR/../../packaging/linux/portable/install.sh}
if [ ! -f "$INSTALL_SH" ]; then
  printf 'error: install.sh not found: %s\n' "$INSTALL_SH" >&2
  exit 2
fi

VIPLE_INSTALL_LIB_ONLY=1
export VIPLE_INSTALL_LIB_ONLY
# shellcheck disable=SC1090
. "$INSTALL_SH"

WORK=$(mktemp -d) || exit 2
trap 'rm -rf -- "$WORK"' EXIT

PASS=0
FAIL=0

pass() {
  PASS=$((PASS + 1))
  printf 'PASS %s\n' "$1"
}

fail() {
  FAIL=$((FAIL + 1))
  printf 'FAIL %s\n' "$1"
}

assert_eq() {
  ae_desc=$1
  ae_want=$2
  ae_got=$3
  if [ "$ae_want" = "$ae_got" ]; then
    pass "$ae_desc"
  else
    fail "$ae_desc (got '$ae_got', expected '$ae_want')"
  fi
}

assert_has() {
  if grep -F -q -- "$2" "$1"; then
    pass "$3"
  else
    fail "$3 (missing '$2')"
  fi
}

assert_lacks() {
  if ! grep -F -q -- "$2" "$1"; then
    pass "$3"
  else
    fail "$3 (unexpected '$2')"
  fi
}

# Windows Git Bash 預設 ln -s 會複製檔案而非建符號連結；優先用 nativestrict，失敗退回 lnk。
make_symlink() {
  ms_target=$1
  ms_link=$2
  case "$(uname -s 2>/dev/null || true)" in
    MINGW*|MSYS*|CYGWIN*)
      if MSYS=winsymlinks:nativestrict ln -s "$ms_target" "$ms_link" 2>/dev/null && [ -L "$ms_link" ]; then
        return 0
      fi
      rm -f -- "$ms_link" 2>/dev/null || true
      MSYS=winsymlinks:lnk ln -s "$ms_target" "$ms_link" && [ -L "$ms_link" ]
      ;;
    *)
      ln -s "$ms_target" "$ms_link" && [ -L "$ms_link" ]
      ;;
  esac
}

# 注入的擁有者模擬表：每行一個視為 root 擁有（uid 0）的完整路徑。
ROOT_LIST=$WORK/root_paths.txt
FAIL_LIST=$WORK/fail_paths.txt
CHOWN_LOG=$WORK/chown.log
OUT=$WORK/out.txt
ERR=$WORK/err.txt
REALPATH_OVERRIDE_PATH=
REALPATH_OVERRIDE_TARGET=

reset_case() {
  CASE_DIR=$WORK/$1
  rm -rf -- "$CASE_DIR"
  mkdir -p -- "$CASE_DIR/home" "$CASE_DIR/outside"
  : > "$ROOT_LIST"
  : > "$FAIL_LIST"
  : > "$CHOWN_LOG"
  : > "$OUT"
  : > "$ERR"
  REALPATH_OVERRIDE_PATH=
  REALPATH_OVERRIDE_TARGET=
  TARGET_USER=vipletest
  TARGET_HOME=$CASE_DIR/home
  PREFIX=$TARGET_HOME/.local/opt/viplestream-server
  PREFIX_NEEDS_ROOT=0
  HOME_AS_USER=1
  CROSS_USER=0
}

mark_root() {
  printf '%s\n' "$1" >> "$ROOT_LIST"
}

mark_chown_fail() {
  printf '%s\n' "$1" >> "$FAIL_LIST"
}

repair_path_uid() {
  if grep -Fx -q -- "$1" "$ROOT_LIST" 2>/dev/null; then
    printf '0\n'
  else
    printf '1000\n'
  fi
}

repair_user_group() {
  printf 'vipletest\n'
}

repair_chown_path() {
  printf '%s %s\n' "$1" "$2" >> "$CHOWN_LOG"
  if grep -Fx -q -- "$2" "$FAIL_LIST" 2>/dev/null; then
    return 1
  fi
  return 0
}

repair_realpath() {
  if [ -n "$REALPATH_OVERRIDE_PATH" ] && [ "$1" = "$REALPATH_OVERRIDE_PATH" ]; then
    printf '%s\n' "$REALPATH_OVERRIDE_TARGET"
    return 0
  fi
  readlink -f -- "$1" 2>/dev/null || true
}

run_repair() {
  repair_home_parents > "$OUT" 2> "$ERR"
}

chown_count() {
  wc -l < "$CHOWN_LOG" | tr -d ' '
}

# 1. .config 不存在：靜默跳過，不呼叫 chown。
reset_case c1_missing
run_repair
assert_eq "c1: exit 0 when .config missing" 0 $?
assert_eq "c1: no chown called" 0 "$(chown_count)"
assert_eq "c1: no warnings" 0 "$(wc -l < "$ERR" | tr -d ' ')"

# 2. .config 為 root 擁有、內有其他程式子目錄（無 sunshine）：只修 .config 本身，不遞迴。
reset_case c2_config_only
mkdir -p -- "$TARGET_HOME/.config/other-app"
printf 'x\n' > "$TARGET_HOME/.config/other-app/cfg.ini"
mark_root "$TARGET_HOME/.config"
mark_root "$TARGET_HOME/.config/other-app"
mark_root "$TARGET_HOME/.config/other-app/cfg.ini"
run_repair
assert_eq "c2: exit 0" 0 $?
assert_eq "c2: only .config chowned" 1 "$(chown_count)"
assert_has "$CHOWN_LOG" "vipletest:vipletest $TARGET_HOME/.config" "c2: chowned .config"
assert_lacks "$CHOWN_LOG" "other-app" "c2: did not recurse into other-app"
assert_has "$OUT" "gave it back to vipletest" "c2: info message printed"

# 3. .config 為使用者擁有、.config/sunshine 混合項目：只修 root 一般檔與目錄，跳過使用者檔與 symlink。
reset_case c3_sunshine_mixed
sun=$TARGET_HOME/.config/sunshine
mkdir -p -- "$sun/nested" "$CASE_DIR/outside/dir"
printf 'r\n' > "$sun/root.conf"
printf 'u\n' > "$sun/user.conf"
printf 'n\n' > "$sun/nested/sub.conf"
printf 'o\n' > "$CASE_DIR/outside/target.conf"
printf 'd\n' > "$CASE_DIR/outside/dir/inside.conf"
make_symlink "$CASE_DIR/outside/target.conf" "$sun/link_file" || { fail "c3: symlink file setup"; exit 1; }
make_symlink "$CASE_DIR/outside/dir" "$sun/link_dir" || { fail "c3: symlink dir setup"; exit 1; }
mark_root "$sun"
mark_root "$sun/root.conf"
mark_root "$sun/nested"
mark_root "$sun/nested/sub.conf"
mark_root "$sun/link_file"
mark_root "$sun/link_dir"
mark_root "$CASE_DIR/outside/target.conf"
mark_root "$CASE_DIR/outside/dir/inside.conf"
run_repair
assert_eq "c3: exit 0" 0 $?
assert_eq "c3: exactly 4 root items chowned" 4 "$(chown_count)"
assert_has "$CHOWN_LOG" "vipletest:vipletest $sun" "c3: chowned sunshine dir"
assert_has "$CHOWN_LOG" "vipletest:vipletest $sun/root.conf" "c3: chowned root.conf"
assert_has "$CHOWN_LOG" "vipletest:vipletest $sun/nested" "c3: chowned nested dir"
assert_has "$CHOWN_LOG" "vipletest:vipletest $sun/nested/sub.conf" "c3: chowned nested/sub.conf"
assert_lacks "$CHOWN_LOG" "user.conf" "c3: skipped user-owned file"
assert_lacks "$CHOWN_LOG" "link_file" "c3: skipped symlink file"
assert_lacks "$CHOWN_LOG" "link_dir" "c3: skipped symlink dir"
assert_lacks "$CHOWN_LOG" "outside" "c3: did not follow symlink outside"
assert_has "$ERR" "skipping symlink inside $sun" "c3: warned on skipped symlink"
assert_has "$OUT" "(4 item(s) given back to vipletest)" "c3: summary printed"

# 4. .config 與 .config/sunshine 皆為使用者擁有：不呼叫 chown、無警告。
reset_case c4_user_owned
mkdir -p -- "$TARGET_HOME/.config/sunshine"
printf 'ok\n' > "$TARGET_HOME/.config/sunshine/sunshine.conf"
run_repair
assert_eq "c4: exit 0" 0 $?
assert_eq "c4: no chown called" 0 "$(chown_count)"
assert_eq "c4: no warnings" 0 "$(wc -l < "$ERR" | tr -d ' ')"

# 5. .config 本身是指向家目錄外的 symlink：不動 .config 也不動 sunshine。
reset_case c5_config_symlink
mkdir -p -- "$CASE_DIR/outside/cfg/sunshine"
printf 's\n' > "$CASE_DIR/outside/cfg/sunshine/a.conf"
make_symlink "$CASE_DIR/outside/cfg" "$TARGET_HOME/.config" || { fail "c5: symlink setup"; exit 1; }
mark_root "$TARGET_HOME/.config"
mark_root "$TARGET_HOME/.config/sunshine"
mark_root "$TARGET_HOME/.config/sunshine/a.conf"
run_repair
assert_eq "c5: exit 0" 0 $?
assert_eq "c5: no chown called" 0 "$(chown_count)"
assert_has "$ERR" "it is a symlink" "c5: symlink warning printed"

# 6. .config/sunshine 是指向家目錄外的 symlink（.config 為 root 實體目錄）：只修 .config。
reset_case c6_sunshine_symlink
mkdir -p -- "$TARGET_HOME/.config" "$CASE_DIR/outside/sun"
printf 's\n' > "$CASE_DIR/outside/sun/a.conf"
make_symlink "$CASE_DIR/outside/sun" "$TARGET_HOME/.config/sunshine" || { fail "c6: symlink setup"; exit 1; }
mark_root "$TARGET_HOME/.config"
mark_root "$TARGET_HOME/.config/sunshine"
mark_root "$CASE_DIR/outside/sun/a.conf"
run_repair
assert_eq "c6: exit 0" 0 $?
assert_eq "c6: only .config chowned" 1 "$(chown_count)"
assert_has "$CHOWN_LOG" "vipletest:vipletest $TARGET_HOME/.config" "c6: chowned .config"
assert_lacks "$CHOWN_LOG" ".config/sunshine" "c6: skipped symlinked sunshine"
assert_lacks "$CHOWN_LOG" "outside" "c6: did not touch outside dir"
assert_has "$ERR" "skipping ownership repair for $TARGET_HOME/.config/sunshine: it is a symlink." "c6: symlink warning printed"

# 7. realpath 落在家目錄外（非 symlink 防線）：.config 與 .config/sunshine 各擋一次。
reset_case c7_realpath_escape_cfg
mkdir -p -- "$TARGET_HOME/.config/sunshine"
mark_root "$TARGET_HOME/.config"
REALPATH_OVERRIDE_PATH=$TARGET_HOME/.config
REALPATH_OVERRIDE_TARGET=$CASE_DIR/outside/cfg
run_repair
assert_eq "c7a: no chown when .config resolves outside" 0 "$(chown_count)"
assert_has "$ERR" "resolves outside" "c7a: resolves outside warning"

reset_case c7_realpath_escape_sun
mkdir -p -- "$TARGET_HOME/.config/sunshine"
mark_root "$TARGET_HOME/.config/sunshine"
REALPATH_OVERRIDE_PATH=$TARGET_HOME/.config/sunshine
REALPATH_OVERRIDE_TARGET=$CASE_DIR/outside/sun
run_repair
assert_eq "c7b: no chown when sunshine resolves outside" 0 "$(chown_count)"
assert_has "$ERR" "resolves outside" "c7b: resolves outside warning"

# 8. .config 或 .config/sunshine 是一般檔而非目錄：跳過、不呼叫 chown。
reset_case c8_not_dir_cfg
printf 'file\n' > "$TARGET_HOME/.config"
mark_root "$TARGET_HOME/.config"
run_repair
assert_eq "c8a: no chown when .config is file" 0 "$(chown_count)"
assert_has "$ERR" "not a directory" "c8a: warning printed"

reset_case c8_not_dir_sun
mkdir -p -- "$TARGET_HOME/.config"
printf 'file\n' > "$TARGET_HOME/.config/sunshine"
mark_root "$TARGET_HOME/.config/sunshine"
run_repair
assert_eq "c8b: no chown when sunshine is file" 0 "$(chown_count)"
assert_has "$ERR" "not a directory" "c8b: warning printed"

# 9. 非自己 sudo 條件：HOME_AS_USER=0 與 CROSS_USER=1 都不呼叫 chown，並印手動修復提示。
reset_case c9_non_sudo
mkdir -p -- "$TARGET_HOME/.config/sunshine"
mark_root "$TARGET_HOME/.config"
mark_root "$TARGET_HOME/.config/sunshine"
HOME_AS_USER=0
CROSS_USER=0
run_repair
assert_eq "c9a: no chown when HOME_AS_USER=0" 0 "$(chown_count)"
assert_has "$ERR" "sudo chown -h vipletest:vipletest '$TARGET_HOME/.config'" "c9a: manual hint for .config"
assert_has "$ERR" "sudo find '$TARGET_HOME/.config/sunshine'" "c9a: manual hint for sunshine"

reset_case c9_cross_user
mkdir -p -- "$TARGET_HOME/.config/sunshine"
mark_root "$TARGET_HOME/.config"
mark_root "$TARGET_HOME/.config/sunshine"
HOME_AS_USER=1
CROSS_USER=1
run_repair
assert_eq "c9b: no chown when CROSS_USER=1" 0 "$(chown_count)"
assert_has "$ERR" "sudo chown -h vipletest:vipletest '$TARGET_HOME/.config'" "c9b: manual hint for .config"
assert_has "$ERR" "sudo find '$TARGET_HOME/.config/sunshine'" "c9b: manual hint for sunshine"

# 10. 模式區分：system/--from-package 只修 .config 家族；user 模式也修 .local/.local/opt，且 .local 為 symlink 時停。
reset_case c10_system_mode
mkdir -p -- "$TARGET_HOME/.local/opt" "$TARGET_HOME/.config/sunshine"
mark_root "$TARGET_HOME/.local"
mark_root "$TARGET_HOME/.local/opt"
mark_root "$TARGET_HOME/.config"
mark_root "$TARGET_HOME/.config/sunshine"
PREFIX=/opt/viplestream-server
PREFIX_NEEDS_ROOT=1
run_repair
assert_eq "c10a: exit 0" 0 $?
assert_eq "c10a: only .config and .config/sunshine chowned" 2 "$(chown_count)"
assert_lacks "$CHOWN_LOG" ".local" "c10a: did not touch .local in system mode"

reset_case c10_user_mode
mkdir -p -- "$TARGET_HOME/.local/opt" "$TARGET_HOME/.config"
mark_root "$TARGET_HOME/.local"
mark_root "$TARGET_HOME/.local/opt"
mark_root "$TARGET_HOME/.config"
run_repair
assert_eq "c10b: exit 0" 0 $?
assert_eq "c10b: .local, .local/opt, .config chowned" 3 "$(chown_count)"
assert_has "$CHOWN_LOG" "vipletest:vipletest $TARGET_HOME/.local" "c10b: chowned .local"
assert_has "$CHOWN_LOG" "vipletest:vipletest $TARGET_HOME/.local/opt" "c10b: chowned .local/opt"
assert_has "$CHOWN_LOG" "vipletest:vipletest $TARGET_HOME/.config" "c10b: chowned .config"

reset_case c10_user_local_symlink
mkdir -p -- "$CASE_DIR/outside/local/opt" "$TARGET_HOME/.config"
make_symlink "$CASE_DIR/outside/local" "$TARGET_HOME/.local" || { fail "c10c: symlink setup"; exit 1; }
mark_root "$TARGET_HOME/.local"
mark_root "$TARGET_HOME/.local/opt"
mark_root "$TARGET_HOME/.config"
run_repair
assert_eq "c10c: exit 0" 0 $?
assert_eq "c10c: only .config chowned" 1 "$(chown_count)"
assert_lacks "$CHOWN_LOG" ".local" "c10c: skipped symlinked .local and .local/opt"
assert_has "$ERR" "skipping ownership repair for $TARGET_HOME/.local: it is a symlink." "c10c: symlink warning"

# 11. chown 失敗：仍回 0、其他項目照修、印出使用者看得懂的手動指令。
reset_case c11_chown_fail
sun=$TARGET_HOME/.config/sunshine
mkdir -p -- "$sun"
printf 'a\n' > "$sun/bad.conf"
printf 'b\n' > "$sun/good.conf"
mark_root "$TARGET_HOME/.config"
mark_root "$sun"
mark_root "$sun/bad.conf"
mark_root "$sun/good.conf"
mark_chown_fail "$TARGET_HOME/.config"
mark_chown_fail "$sun/bad.conf"
run_repair
assert_eq "c11: returns 0 despite chown failures" 0 $?
assert_has "$ERR" "sudo chown -h vipletest:vipletest '$TARGET_HOME/.config'" "c11: manual hint for failed .config"
assert_has "$ERR" "could not give $sun/bad.conf back to vipletest" "c11: per-file failure warning"
assert_has "$ERR" "sudo find '$sun'" "c11: manual hint for failed sunshine item"
assert_has "$OUT" "(2 item(s) given back to vipletest)" "c11: remaining items still repaired"

printf '== result: %d passed, %d failed\n' "$PASS" "$FAIL"
if [ "$FAIL" -gt 0 ]; then
  exit 1
fi
exit 0
