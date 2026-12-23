#!/bin/sh
# VipleStream § LINUX-PORTABLE §5 — 可攜 Linux server 的安裝、檢查、移除。
#
# POSIX sh（dash 可跑）。不用 bash 專屬語法，也不用 `local`。
# dash 的 set -e 在函式裡不會因為呼叫端寫了 `||` 就關掉，所以允許失敗的
# 指令都寫成 `cmd || return`，避免移除或 setcap 失敗時整個腳本直接退出。
#
# 用了 POSIX 沒有、但目標發行版都有的：readlink -f、cp -a、mv -T、sha256sum -c --quiet。
# 不看 --version 印的名字（Ubuntu 25.10 起 coreutils 是 uutils，不印 GNU），而是在暫存目錄
# 實際跑一次（probe_tools）。跑不出預期結果的實作（例如 BusyBox 的 mv 沒有 -T）才拒絕。
#
# 安裝根（一版一個目錄，再加上 current 符號連結）：
#   系統模式          /opt/viplestream-server
#   Bazzite／rpm-ostree  /var/opt/viplestream-server
#   SteamOS           ~/.local/opt/viplestream-server
#   使用者模式        ~/.local/opt/viplestream-server
# 「/usr 不可寫」指的是檔案系統掛載成唯讀（/proc/mounts 的 ro），不是一般使用者
# 對 /usr 沒有寫入權限。否則每台 Ubuntu 都會被當成不可變系統。
#
# current 的切換是原子的：先在同目錄建暫時符號連結，再 mv -Tf 蓋過去。
# 安裝過程失敗會把 current 切回舊版。setcap 失敗只警告（KMS 不能用，其餘照常），
# 不觸發回滾。
#
# --from-package 給 .deb 薄殼的 postinst：不複製檔案、不移除 dpkg 套件、
# 不建命令列符號連結、不裝 desktop。只做 setcap、udev、modules-load、
# systemd 使用者 unit、linger，並確保 current 指到這一版（unit 的 ExecStart
# 指到 current/bin，沒有這個連結 unit 會是斷的；這不是搬檔）。
#
# 不會寫 sudoers、不會加 NOPASSWD、不會改 polkit。SteamOS 使用者沒有密碼時
# 只印出步驟並停下。
#
# 任何 rm -rf 都經過 safe_rm_install_path：路徑非空、不是符號連結、解析後仍在
# 預期的安裝根底下，而且安裝根解析後必須以 viplestream-server 結尾。
# --purge 刪的 ~/.config/sunshine 不在安裝根裡，走另一個只接受該精確路徑的函式。

# 供單元測試 source 函式用；正常執行時維持原本的嚴格模式與 layout helper 檢查。
if [ "${VIPLE_INSTALL_LIB_ONLY:-0}" != 1 ]; then
  set -eu
  umask 022
  export LC_ALL=C

  # 清單核對與可攜版換版跟 self-update helper 共用。缺檔或是符號連結就拒絕。
  _viple_layout_base=$(dirname -- "$0")
  _viple_layout_sh=$_viple_layout_base/layout-common.sh
  if [ -L "$_viple_layout_sh" ] || [ ! -f "$_viple_layout_sh" ]; then
    printf 'refusing to load layout helper: %s\n' "$_viple_layout_sh" >&2
    exit 1
  fi
  # shellcheck disable=SC1090
  . "$_viple_layout_sh"
fi


UNIT_NAME=app-app.viplestream.server.service
UNIT_ALIAS=sunshine.service
RULES_FILE=/etc/udev/rules.d/60-viplestream.rules
MODULES_FILE=/etc/modules-load.d/60-viplestream.conf
PKG_NAME=viplestream-server
MIN_GLIBC_MINOR=35

SUCCESS=0
DO_ROLLBACK=0
SWITCHED=0
PREVIOUS_SET=0
PREVIOUS_CURRENT=
PARTIAL=
BACKUP=
PROBE_DIR=
PROBE_SHA=0
PROBE_MV=0
PROBE_CP=0
PROBE_READLINK=0
DEST=
PREFIX=
PREFIX_NEEDS_ROOT=0
ALLOW_RM_ROOT=0
TMP_FILE=
FAILS=0
MISSES=0
HAVE_SUDO=0
SUDO_NOTICE=0
FROM_PACKAGE=0
PURGE=0
MODE=auto
ACTION=install
FOR_USER=
IS_STEAMOS=0
IS_OSTREE=0
USR_READONLY=0
TARGET_USER=
TARGET_HOME=
CROSS_USER=0
HOME_AS_USER=0
VERSION=
SCRIPT_DIR=
SAVED_CMD=
UNINSTALL_PROBLEM=0
OS_ID=
OS_ID_LIKE=
OS_VARIANT=
GLIBC_MAJOR=
GLIBC_MINOR=
LIBC_RAW=

usage() {
  cat <<'EOF'
usage: install.sh [--system|--user] [--for-user USER] [--from-package]
       install.sh --check [--system|--user] [--for-user USER] [--from-package]
       install.sh --uninstall [--purge] [--system|--user] [--for-user USER]

  --system         install for the machine (default is to choose automatically)
  --user           install under the user's home directory
  --for-user USER  when run as root, which user receives the systemd user unit
  --from-package   deb postinst mode: do not copy files; setcap, udev,
                   modules-load, user unit, and linger only
  --check          print OK / FAIL / MISS and change nothing
  --uninstall      remove the install
  --purge          with --uninstall, also delete ~/.config/sunshine
EOF
}

die() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}

warn() {
  printf 'warning: %s\n' "$*" >&2
}

info() {
  printf '%s\n' "$*"
}

note_ok() {
  printf 'OK   %s\n' "$*"
}

note_fail() {
  FAILS=$((FAILS + 1))
  printf 'FAIL %s\n' "$*"
}

note_miss() {
  MISSES=$((MISSES + 1))
  printf 'MISS %s\n' "$*"
}

note_info() {
  printf 'INFO %s\n' "$*"
}

cleanup() {
  rc=$?
  trap - EXIT
  trap - INT
  trap - TERM
  if [ "$SUCCESS" != 1 ] && [ "$DO_ROLLBACK" = 1 ]; then
    rollback || true
  fi
  if [ -n "$TMP_FILE" ]; then
    rm -f -- "$TMP_FILE" || true
  fi
  if command -v probe_cleanup >/dev/null 2>&1; then
    probe_cleanup || true
  fi
  # 函式要等腳本讀到後面才存在。提早退出（例如參數錯誤）時不要呼叫。
  if command -v manifest_cleanup >/dev/null 2>&1; then
    manifest_cleanup || true
  fi
  exit "$rc"
}

if [ "${VIPLE_INSTALL_LIB_ONLY:-0}" != 1 ]; then
  trap cleanup EXIT
  trap 'exit 130' INT
  trap 'exit 143' TERM
fi

is_root() {
  [ "$(id -u)" -eq 0 ]
}

can_root() {
  if is_root; then
    return 0
  fi
  [ "$HAVE_SUDO" = 1 ]
}

as_root() {
  if is_root; then
    "$@" || return $?
    return 0
  fi
  if [ "$HAVE_SUDO" != 1 ]; then
    return 1
  fi
  if [ "$SUDO_NOTICE" != 1 ]; then
    info "Administrator rights are required for some steps. sudo may ask for your password."
    SUDO_NOTICE=1
  fi
  sudo "$@" || return $?
  return 0
}

# 系統目錄用 root 寫；使用者目錄用目前的使用者寫，避免家目錄裡的檔案變成 root 擁有。
place() {
  if [ "$PREFIX_NEEDS_ROOT" = 1 ]; then
    as_root "$@" || return $?
    return 0
  fi
  as_home_owner "$@" || return $?
  return 0
}

# §REVIEW-1204 U027#1、靜態審查 #29／#30：以 root 執行、而且知道是替哪個帳號安裝時（HOME_AS_USER=1），
# 他家目錄裡的檔案操作一律以他的身分執行。用 root 做的話，路徑可以被換成符號連結，讓 root 寫到、
# chmod 到或刪到別的地方；建出來的目錄也會變成 root 擁有，之後他自己（自我更新）就寫不進去。
# 使用者自己 `sudo ./install.sh` 也算（HOME_AS_USER=1、CROSS_USER=0）。不是 root 時直接執行。
as_home_owner() {
  if [ "$HOME_AS_USER" = 1 ]; then
    # 目前的目錄可能是他進不去的（例如 /root）。傳進來的路徑都是絕對路徑。
    (cd / && as_target_user "$@") || return $?
    return 0
  fi
  "$@" || return $?
  return 0
}

# 把 stdin 寫進家目錄裡的檔案。`>` 是由目前的 shell 開檔，以 root 執行時就是 root，所以改由他自己的 tee 開檔。
write_home_file() {
  if [ "$HOME_AS_USER" = 1 ]; then
    as_home_owner tee -- "$1" > /dev/null || return $?
    return 0
  fi
  cat > "$1" || return $?
  return 0
}

# 刪除家目錄安裝根裡的東西。平常以他的身分刪。舊版以 root 做使用者模式安裝會留下 root 擁有的樹，
# 他自己刪不掉；只有他自己 sudo 執行（不是跨帳號）時才退回由 root 刪。跨帳號時不退回：
# 那個帳號可以把上層目錄換成符號連結，讓 root 刪到別的地方。
home_rm() {
  if [ "$HOME_AS_USER" = 1 ] && [ "$CROSS_USER" != 1 ]; then
    if as_home_owner rm "$@" 2>/dev/null; then
      return 0
    fi
    rm "$@" || return $?
    return 0
  fi
  as_home_owner rm "$@" || return $?
  return 0
}

as_target_user() {
  if [ -z "$TARGET_USER" ]; then
    return 1
  fi
  if [ "$(id -un)" = "$TARGET_USER" ]; then
    "$@" || return $?
    return 0
  fi
  if ! is_root; then
    return 1
  fi
  if command -v runuser >/dev/null 2>&1; then
    runuser -u "$TARGET_USER" -- "$@" || return $?
    return 0
  fi
  if command -v sudo >/dev/null 2>&1; then
    sudo -u "$TARGET_USER" -- "$@" || return $?
    return 0
  fi
  return 1
}

parse_args() {
  while [ $# -gt 0 ]; do
    case "$1" in
      --system)
        if [ "$MODE" = user ]; then
          die "--system and --user together are not valid"
        fi
        MODE=system
        ;;
      --user)
        if [ "$MODE" = system ]; then
          die "--system and --user together are not valid"
        fi
        MODE=user
        ;;
      --check)
        if [ "$ACTION" != install ]; then
          die "--check cannot be combined with --uninstall"
        fi
        ACTION=check
        ;;
      --uninstall)
        if [ "$ACTION" = check ]; then
          die "--check cannot be combined with --uninstall"
        fi
        ACTION=uninstall
        ;;
      --purge)
        PURGE=1
        ;;
      --from-package)
        FROM_PACKAGE=1
        ;;
      --for-user)
        shift
        if [ $# -lt 1 ]; then
          die "--for-user needs a user name"
        fi
        FOR_USER=$1
        ;;
      --for-user=*)
        FOR_USER=${1#--for-user=}
        ;;
      -h|--help)
        usage
        exit 0
        ;;
      *)
        usage >&2
        die "unknown argument: $1"
        ;;
    esac
    shift
  done

  if [ "$PURGE" = 1 ] && [ "$ACTION" != uninstall ]; then
    die "--purge requires --uninstall"
  fi
  if [ "$FROM_PACKAGE" = 1 ] && [ "$ACTION" = uninstall ]; then
    die "--from-package cannot be combined with --uninstall"
  fi
  if [ -n "$FOR_USER" ]; then
    case "$FOR_USER" in
      ""|.*|..|-*|*[!A-Za-z0-9._-]*)
        die "invalid --for-user: $FOR_USER"
        ;;
    esac
  fi
}

locate_script_dir() {
  script=$0
  case "$script" in
    /*) ;;
    *) script="$(pwd)/$script" ;;
  esac
  SCRIPT_DIR=$(CDPATH= cd -P -- "$(dirname -- "$script")" && pwd) || die "cannot locate this script"
  case "$SCRIPT_DIR" in
    ""|/|*[!A-Za-z0-9/._+-]*)
      die "refusing to run from this directory: $SCRIPT_DIR"
      ;;
  esac
}

load_os_release() {
  OS_ID=
  OS_ID_LIKE=
  OS_VARIANT=
  if [ ! -f /etc/os-release ]; then
    return 0
  fi
  while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in
      ID=*|ID_LIKE=*|VARIANT_ID=*)
        key=${line%%=*}
        val=${line#*=}
        val=${val#\"}
        val=${val%\"}
        val=${val#\'}
        val=${val%\'}
        case "$key" in
          ID) OS_ID=$val ;;
          ID_LIKE) OS_ID_LIKE=$val ;;
          VARIANT_ID) OS_VARIANT=$val ;;
        esac
        ;;
    esac
  done < /etc/os-release
  if [ "$OS_ID" = steamos ]; then
    IS_STEAMOS=1
  fi
  if [ -x /usr/bin/rpm-ostree ] || command -v rpm-ostree >/dev/null 2>&1; then
    IS_OSTREE=1
  fi
  if [ "$OS_ID" = bazzite ] || [ "$OS_VARIANT" = bazzite ]; then
    IS_OSTREE=1
  fi
  if [ -e /run/ostree-booted ]; then
    IS_OSTREE=1
  fi
}

# /usr 是否掛載成唯讀。一般使用者對 /usr 沒有寫入權限不算。
usr_mount_readonly() {
  if [ ! -r /proc/mounts ]; then
    if is_root && [ ! -w /usr ]; then
      return 0
    fi
    return 1
  fi
  best_len=0
  best_opts=
  while IFS= read -r line || [ -n "$line" ]; do
    # /proc/mounts：裝置 掛載點 類型 選項。關掉 glob，避免欄位裡的 * 被展開。
    set -f
    # shellcheck disable=SC2086
    set -- $line
    set +f
    mp=${2:-}
    opts=${4:-}
    [ -n "$mp" ] || continue
    match=0
    case "$mp" in
      /|/usr) match=1 ;;
      *)
        case "/usr/" in
          "$mp"/*) match=1 ;;
        esac
        ;;
    esac
    if [ "$match" = 1 ]; then
      len=${#mp}
      if [ "$len" -gt "$best_len" ]; then
        best_len=$len
        best_opts=$opts
      fi
    fi
  done < /proc/mounts
  case ",$best_opts," in
    *,ro,*) return 0 ;;
    *) return 1 ;;
  esac
}

resolve_target_user() {
  if [ -n "$FOR_USER" ]; then
    TARGET_USER=$FOR_USER
    case "$FOR_USER" in
      *[!0-9]*) ;;
      *)
        # 數字 uid 換成帳號名：跨帳號時要用 runuser 換身分，它只認名稱（0 會變成 root，由下面擋掉）。
        TARGET_USER=$(getent passwd "$FOR_USER" 2>/dev/null | cut -d: -f1 || true)
        TARGET_USER=${TARGET_USER:-$FOR_USER}
        ;;
    esac
  elif is_root; then
    if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
      TARGET_USER=$SUDO_USER
    elif [ -n "${PKEXEC_UID:-}" ]; then
      TARGET_USER=$(getent passwd "$PKEXEC_UID" 2>/dev/null | cut -d: -f1 || true)
    else
      TARGET_USER=
    fi
  else
    TARGET_USER=$(id -un)
  fi

  if [ -n "$FOR_USER" ] && ! is_root && [ "$FOR_USER" != "$(id -un)" ]; then
    die "--for-user $FOR_USER requires root"
  fi

  TARGET_HOME=
  if [ -n "$TARGET_USER" ]; then
    case "$TARGET_USER" in
      *[!A-Za-z0-9._-]*|""|root)
        if [ "$TARGET_USER" = root ] && [ -z "$FOR_USER" ]; then
          TARGET_USER=
          TARGET_HOME=
          return 0
        fi
        die "refusing user name: $TARGET_USER"
        ;;
    esac
    TARGET_HOME=$(getent passwd "$TARGET_USER" 2>/dev/null | cut -d: -f6 || true)
    if [ -z "$TARGET_HOME" ] && [ "$(id -un)" = "$TARGET_USER" ] && [ -n "${HOME:-}" ]; then
      TARGET_HOME=$HOME
    fi
    if [ -z "$TARGET_HOME" ] || [ ! -d "$TARGET_HOME" ]; then
      die "home directory for $TARGET_USER not found"
    fi
    case "$TARGET_HOME" in
      /*) ;;
      *) die "home directory is not absolute: $TARGET_HOME" ;;
    esac
    case "$TARGET_HOME" in
      *[[:space:]]*|*[\'\"\\]*)
        die "home directory contains whitespace or quotes: $TARGET_HOME"
        ;;
    esac
    # §REVIEW-1204 U027#1：使用者自己 sudo／pkexec 替自己裝不算跨帳號（沒有跨過權限邊界），行為不變。
    if is_root && [ "$TARGET_USER" != "${SUDO_USER:-}" ] \
      && [ "$(id -u "$TARGET_USER")" != "${SUDO_UID:-${PKEXEC_UID:-}}" ]; then
      CROSS_USER=1
    fi
    if is_root; then
      HOME_AS_USER=1
    fi
  fi
}

read_version_file() {
  ver_file=$1
  if [ ! -f "$ver_file" ] || [ -L "$ver_file" ]; then
    return 1
  fi
  found=
  while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in
      ""|"#"*) continue ;;
    esac
    # 第一個欄位是版號，後面可以是 build id。關掉 glob 再拆欄。
    set -f
    # shellcheck disable=SC2086
    set -- $line
    set +f
    found=${1:-}
    break
  done < "$ver_file"
  [ -n "$found" ] || return 1
  case "$found" in
    ""|-*|.*|current|*/*|*..*|*[[:space:]]*|*[!A-Za-z0-9._+]*)
      return 1
      ;;
  esac
  VERSION=$found
  return 0
}

decide_prefix() {
  if [ "$FROM_PACKAGE" = 1 ]; then
    PREFIX=$(dirname -- "$SCRIPT_DIR")
    VERSION=$(basename -- "$SCRIPT_DIR")
    case "$VERSION" in
      ""|-*|.*|current|*/*|*[!A-Za-z0-9._+]*)
        die "--from-package must be run from a version directory, not $SCRIPT_DIR"
        ;;
    esac
    case "$PREFIX" in
      /opt/viplestream-server|/var/opt/viplestream-server) ;;
      *)
        die "--from-package expects the tree under /opt/viplestream-server or /var/opt/viplestream-server, got $PREFIX"
        ;;
    esac
    DEST=$SCRIPT_DIR
    PREFIX_NEEDS_ROOT=1
    return 0
  fi

  if ! read_version_file "$SCRIPT_DIR/VERSION"; then
    VERSION=
  fi

  if [ "$MODE" = user ]; then
    PREFIX_NEEDS_ROOT=0
    if [ -z "$TARGET_HOME" ]; then
      PREFIX=
      return 0
    fi
    PREFIX=$TARGET_HOME/.local/opt/viplestream-server
    return 0
  fi

  if [ "$IS_STEAMOS" = 1 ]; then
    PREFIX_NEEDS_ROOT=0
    if [ -z "$TARGET_HOME" ]; then
      PREFIX=
      return 0
    fi
    PREFIX=$TARGET_HOME/.local/opt/viplestream-server
    note_steamos_prefix=1
    return 0
  fi

  if [ "$IS_OSTREE" = 1 ] || [ "$USR_READONLY" = 1 ]; then
    if ! is_root && [ "$HAVE_SUDO" != 1 ] && [ "$MODE" = auto ]; then
      info "This system is immutable and sudo is not available. Using a per-user install under ~/.local/opt."
      info "KMS capture and /dev/uinput access need administrator rights. The install will continue without them."
      MODE=user
      PREFIX_NEEDS_ROOT=0
      if [ -z "$TARGET_HOME" ]; then
        PREFIX=
        return 0
      fi
      PREFIX=$TARGET_HOME/.local/opt/viplestream-server
      return 0
    fi
    PREFIX=/var/opt/viplestream-server
    PREFIX_NEEDS_ROOT=1
    return 0
  fi

  if [ "$MODE" = auto ] && ! is_root && [ "$HAVE_SUDO" != 1 ]; then
    info "sudo was not found. Using a per-user install under ~/.local/opt."
    info "KMS capture and /dev/uinput access need administrator rights. The install will continue without them."
    MODE=user
    PREFIX_NEEDS_ROOT=0
    if [ -z "$TARGET_HOME" ]; then
      PREFIX=
      return 0
    fi
    PREFIX=$TARGET_HOME/.local/opt/viplestream-server
    return 0
  fi

  PREFIX=/opt/viplestream-server
  PREFIX_NEEDS_ROOT=1
}

# 回傳 0 表示 SteamOS 上沒有可用密碼，而且現在不是 root。
steamos_password_blocked() {
  if [ "$IS_STEAMOS" != 1 ] || is_root; then
    return 1
  fi
  if [ "$HAVE_SUDO" = 1 ] && sudo -n true >/dev/null 2>&1; then
    return 1
  fi
  user=$TARGET_USER
  if [ -z "$user" ]; then
    user=$(id -un)
  fi
  status=$(passwd -S "$user" 2>/dev/null || true)
  # passwd -S 的第二欄是狀態。不用 awk：openSUSE 最小映像沒有它。
  rest=${status#* }
  code=${rest%% *}
  case "$code" in
    NP|L|LK) return 0 ;;
  esac
  return 1
}

print_steamos_steps() {
  user=$TARGET_USER
  if [ -z "$user" ]; then
    user=$(id -un)
  fi
  cat <<EOF
SteamOS user '$user' has no usable password, so sudo cannot run.
This installer will not change sudoers and will not try to bypass the password prompt.

Set a password, then run this command again:

  passwd
  $SAVED_CMD

Administrator rights are required for:
  setcap cap_sys_admin,cap_sys_nice+p on the server binary (KMS capture)
  $RULES_FILE
  $MODULES_FILE (uinput, uhid)
  loginctl enable-linger $user
EOF
}

musl_detected() {
  if [ -e /lib/ld-musl-x86_64.so.1 ] || [ -e /lib/libc.musl-x86_64.so.1 ] || [ -e /usr/lib/libc.musl-x86_64.so.1 ]; then
    return 0
  fi
  if command -v ldd >/dev/null 2>&1; then
    if ldd /bin/sh 2>&1 | grep -q musl; then
      return 0
    fi
  fi
  return 1
}

check_arch_libc() {
  arch=$(uname -m)
  case "$arch" in
    x86_64) note_ok "architecture: x86_64" ;;
    *)
      note_fail "architecture: $arch is not supported (need x86_64)"
      ;;
  esac

  if musl_detected; then
    note_fail "libc: musl detected. Alpine and other musl systems are not supported (need glibc >= 2.35)"
    return 0
  fi

  LIBC_RAW=$(getconf GNU_LIBC_VERSION 2>/dev/null || true)
  case "$LIBC_RAW" in
    "glibc "[0-9]*) ;;
    *)
      note_fail "libc: not glibc (getconf GNU_LIBC_VERSION returned '${LIBC_RAW:-nothing}'). musl and other non-glibc systems are not supported"
      return 0
      ;;
  esac
  num=${LIBC_RAW#glibc }
  GLIBC_MAJOR=${num%%.*}
  rest=${num#*.}
  GLIBC_MINOR=${rest%%[!0-9]*}
  case "$GLIBC_MAJOR$GLIBC_MINOR" in
    *[!0-9]*|"")
      note_fail "libc: cannot parse version '$LIBC_RAW'"
      return 0
      ;;
  esac
  if [ "$GLIBC_MAJOR" -gt 2 ] || { [ "$GLIBC_MAJOR" -eq 2 ] && [ "$GLIBC_MINOR" -ge "$MIN_GLIBC_MINOR" ]; }; then
    note_ok "libc: $LIBC_RAW (>= 2.35)"
  else
    note_fail "libc: $LIBC_RAW is older than 2.35. Ubuntu 20.04, Debian 11, and RHEL 8 are not supported"
  fi
}

# 安裝根解析後必須以 viplestream-server 結尾，且不是過短的系統路徑。
assert_install_root() {
  if [ -z "$PREFIX" ]; then
    printf 'error: empty install root\n' >&2
    return 1
  fi
  case "$PREFIX" in
    /opt/viplestream-server|/var/opt/viplestream-server) ;;
    *)
      if [ -z "$TARGET_HOME" ] || [ "$PREFIX" != "$TARGET_HOME/.local/opt/viplestream-server" ]; then
        printf 'error: unexpected install root: %s\n' "$PREFIX" >&2
        return 1
      fi
      ;;
  esac
  if [ -L "$PREFIX" ]; then
    printf 'error: install root is a symlink: %s\n' "$PREFIX" >&2
    return 1
  fi
  return 0
}

# 只刪安裝根本身（ALLOW_RM_ROOT=1）或它的一層子目錄（版號、.版號.partial.PID、.版號.backup.PID）。
safe_rm_install_path() {
  target=$1
  allow_root=${ALLOW_RM_ROOT:-0}
  ALLOW_RM_ROOT=0
  if [ -z "$target" ] || [ -z "$PREFIX" ]; then
    printf 'error: refusing rm -rf: empty path\n' >&2
    return 1
  fi
  case "$target" in
    /*) ;;
    *)
      printf 'error: refusing rm -rf: not absolute: %s\n' "$target" >&2
      return 1
      ;;
  esac
  if [ -L "$target" ]; then
    printf 'error: refusing rm -rf: symlink: %s\n' "$target" >&2
    return 1
  fi
  if [ ! -e "$target" ]; then
    return 0
  fi
  if [ ! -d "$target" ]; then
    printf 'error: refusing rm -rf: not a directory: %s\n' "$target" >&2
    return 1
  fi
  assert_install_root || return 1
  real_t=$(readlink -f -- "$target") || {
    printf 'error: refusing rm -rf: cannot resolve %s\n' "$target" >&2
    return 1
  }
  real_p=$(readlink -f -- "$PREFIX") || {
    printf 'error: refusing rm -rf: cannot resolve %s\n' "$PREFIX" >&2
    return 1
  }
  case "$real_p" in
    /|/opt|/var|/var/opt|/usr|/etc|/home|/root|/tmp|/viplestream-server)
      printf 'error: refusing rm -rf: install root resolved to %s\n' "$real_p" >&2
      return 1
      ;;
  esac
  case "$real_p" in
    */viplestream-server) ;;
    *)
      printf 'error: refusing rm -rf: %s does not end with viplestream-server\n' "$real_p" >&2
      return 1
      ;;
  esac
  case "$real_t" in
    "$real_p")
      if [ "$allow_root" != 1 ]; then
        printf 'error: refusing rm -rf: will not remove the install root itself\n' >&2
        return 1
      fi
      ;;
    "$real_p"/*)
      base=${real_t#"$real_p"/}
      case "$base" in
        ""|.|..|current|*/*)
          printf 'error: refusing rm -rf: unexpected name %s\n' "$base" >&2
          return 1
          ;;
        .*.partial.[0-9]*|.*.backup.[0-9]*) ;;
        .*)
          printf 'error: refusing rm -rf: hidden name %s\n' "$base" >&2
          return 1
          ;;
        *[!A-Za-z0-9._+]*)
          printf 'error: refusing rm -rf: unexpected name %s\n' "$base" >&2
          return 1
          ;;
      esac
      ;;
    *)
      printf 'error: refusing rm -rf: %s is outside %s\n' "$real_t" "$real_p" >&2
      return 1
      ;;
  esac
  # 路徑檢查在目前的使用者做完，才把已經驗證過的絕對路徑交給 root。
  if [ "$PREFIX_NEEDS_ROOT" = 1 ]; then
    as_root rm -rf -- "$real_t" || return 1
  else
    home_rm -rf -- "$real_t" || return 1
  fi
  return 0
}

# 設計點名的設定目錄。不在安裝根底下，所以不走 safe_rm_install_path，
# 只接受「這個使用者的家目錄 /.config/sunshine」這個精確路徑，而且不能是符號連結。
safe_rm_config() {
  if [ -z "$TARGET_HOME" ]; then
    warn "no target user; not removing configuration"
    return 1
  fi
  config=$TARGET_HOME/.config/sunshine
  if [ -L "$config" ]; then
    warn "refusing to remove symlinked configuration: $config"
    return 1
  fi
  if [ ! -d "$config" ]; then
    info "configuration directory not present: $config"
    return 0
  fi
  real_c=$(readlink -f -- "$config") || {
    warn "cannot resolve $config"
    return 1
  }
  real_h=$(readlink -f -- "$TARGET_HOME") || {
    warn "cannot resolve home"
    return 1
  }
  if [ "$real_c" != "$real_h/.config/sunshine" ]; then
    warn "refusing to remove $real_c (expected $real_h/.config/sunshine)"
    return 1
  fi
  case "$real_c" in
    */.config/sunshine) ;;
    *)
      warn "refusing to remove $real_c"
      return 1
      ;;
  esac
  as_home_owner rm -rf -- "$real_c" || return 1
  info "Removed $real_c."
  return 0
}

# MANIFEST 核對（verify_manifest／manifest_cleanup）在旁邊的 layout-common.sh。
# self-update helper 的可攜模式共用同一份，避免兩套規則走鐘。
# 這個檔在檔案開頭就 source 進來；EXIT trap 仍用 command -v 判斷函式在不在。

dpkg_installed() {
  if ! command -v dpkg-query >/dev/null 2>&1; then
    return 1
  fi
  status=$(dpkg-query -W -f '${Status}' "$PKG_NAME" 2>/dev/null || true)
  [ "$status" = "install ok installed" ]
}

probe_cleanup() {
  if [ -z "$PROBE_DIR" ]; then
    return 0
  fi
  # 只刪自己建的那幾個名字，不用 rm -rf。
  rm -f -- "$PROBE_DIR/src/data" "$PROBE_DIR/src/sums" "$PROBE_DIR/src/link" \
    "$PROBE_DIR/copy/data" "$PROBE_DIR/copy/sums" "$PROBE_DIR/copy/link" \
    "$PROBE_DIR/cur" "$PROBE_DIR/cur.new" "$PROBE_DIR/out" || true
  rmdir -- "$PROBE_DIR/src" "$PROBE_DIR/copy" "$PROBE_DIR/moved" "$PROBE_DIR/dir" 2>/dev/null || true
  rmdir -- "$PROBE_DIR" 2>/dev/null || true
  PROBE_DIR=
}

# 在暫存目錄實際跑一次本腳本與 layout-common.sh 會用到的非 POSIX 行為，結果放在 PROBE_*（1＝可用）。
# 不看 --version 的字樣：GNU coreutils 與 uutils（Ubuntu 25.10 起的預設）都要能過，
# 缺選項或行為不同的實作（BusyBox）則過不了。
probe_tools() {
  PROBE_SHA=0
  PROBE_MV=0
  PROBE_CP=0
  PROBE_READLINK=0
  probe_cleanup
  PROBE_DIR=$(mktemp -d 2>/dev/null) || {
    PROBE_DIR=
    return 1
  }
  mkdir -- "$PROBE_DIR/src" "$PROBE_DIR/dir" || return 1
  printf 'viple\n' > "$PROBE_DIR/src/data" || return 1

  # sha256sum -c --quiet：內容相符時回 0 而且不印任何東西；內容被改過時回非 0。
  if command -v sha256sum >/dev/null 2>&1; then
    if (CDPATH= cd -P -- "$PROBE_DIR/src" && sha256sum -- data > sums) 2>/dev/null \
      && (CDPATH= cd -P -- "$PROBE_DIR/src" && sha256sum -c --quiet sums) > "$PROBE_DIR/out" 2>&1 \
      && [ ! -s "$PROBE_DIR/out" ]; then
      printf 'changed\n' > "$PROBE_DIR/src/data"
      if ! (CDPATH= cd -P -- "$PROBE_DIR/src" && sha256sum -c --quiet sums) >/dev/null 2>&1; then
        PROBE_SHA=1
      fi
      printf 'viple\n' > "$PROBE_DIR/src/data"
    fi
  fi

  # readlink -f：解析出絕對路徑。
  if [ "$(readlink -f -- / 2>/dev/null)" = / ] \
    && ln -s data "$PROBE_DIR/src/link" 2>/dev/null \
    && probe_real_dir=$(readlink -f -- "$PROBE_DIR/src" 2>/dev/null) \
    && [ "$(readlink -f -- "$PROBE_DIR/src/link" 2>/dev/null)" = "$probe_real_dir/data" ]; then
    PROBE_READLINK=1
  fi

  # cp -a：遞迴複製，符號連結照原樣（不跟過去）。
  if mkdir -- "$PROBE_DIR/copy" 2>/dev/null \
    && cp -a -- "$PROBE_DIR/src"/. "$PROBE_DIR/copy"/ 2>/dev/null \
    && [ -f "$PROBE_DIR/copy/data" ] && [ -L "$PROBE_DIR/copy/link" ]; then
    PROBE_CP=1
  fi

  # mv -T：把符號連結本身換掉（不是搬進它指的目錄），以及目錄改名。current 的原子切換靠這個。
  if ln -s dir "$PROBE_DIR/cur" 2>/dev/null \
    && ln -s src "$PROBE_DIR/cur.new" 2>/dev/null \
    && mv -Tf -- "$PROBE_DIR/cur.new" "$PROBE_DIR/cur" 2>/dev/null \
    && [ -L "$PROBE_DIR/cur" ] && [ "$(readlink -- "$PROBE_DIR/cur" 2>/dev/null)" = src ] \
    && [ ! -e "$PROBE_DIR/dir/cur.new" ] && [ ! -L "$PROBE_DIR/dir/cur.new" ] \
    && mv -T -- "$PROBE_DIR/dir" "$PROBE_DIR/moved" 2>/dev/null \
    && [ -d "$PROBE_DIR/moved" ] && [ ! -e "$PROBE_DIR/dir" ]; then
    PROBE_MV=1
  fi
  rm -f -- "$PROBE_DIR/dir/cur.new" 2>/dev/null || true
  probe_cleanup
  return 0
}

run_checks() {
  FAILS=0
  MISSES=0
  check_arch_libc

  probe_tools || true
  if [ "$PROBE_SHA" = 1 ]; then
    note_ok "sha256sum: sha256sum -c --quiet works"
  elif command -v sha256sum >/dev/null 2>&1; then
    note_fail "sha256sum: found, but 'sha256sum -c --quiet' did not behave as expected (cannot verify MANIFEST.sha256)"
  else
    note_fail "sha256sum: not found (cannot verify MANIFEST.sha256)"
  fi

  if [ "$PROBE_MV" = 1 ] && [ "$PROBE_CP" = 1 ] && [ "$PROBE_READLINK" = 1 ]; then
    note_ok "coreutils: mv -T, cp -a, and readlink -f work"
  else
    probe_missing=
    [ "$PROBE_MV" = 1 ] || probe_missing="$probe_missing mv -T"
    [ "$PROBE_CP" = 1 ] || probe_missing="$probe_missing, cp -a"
    [ "$PROBE_READLINK" = 1 ] || probe_missing="$probe_missing, readlink -f"
    probe_missing=${probe_missing#,}
    note_fail "coreutils: these did not behave as expected:${probe_missing} (BusyBox is not supported; install coreutils)"
  fi

  if [ -n "$VERSION" ]; then
    note_ok "version: $VERSION"
  elif [ "$FROM_PACKAGE" = 1 ]; then
    note_fail "version: directory name is not a valid version"
  else
    note_fail "version: VERSION is missing or invalid in $SCRIPT_DIR"
  fi

  if [ -n "$PREFIX" ]; then
    note_ok "install root: $PREFIX"
  else
    note_fail "install root: could not choose one (pass --for-user when running as root?)"
  fi

  if [ "$MODE" = system ] && [ "$PREFIX_NEEDS_ROOT" = 1 ] && ! can_root; then
    note_fail "privileges: --system needs root or sudo"
  elif [ "$IS_STEAMOS" = 1 ] && ! is_root && [ "$HAVE_SUDO" != 1 ]; then
    note_fail "privileges: SteamOS needs sudo for setcap, udev, and linger"
  elif steamos_password_blocked; then
    note_fail "SteamOS user has no usable password, so sudo cannot run. Set one with 'passwd', then run install.sh again. This installer does not change sudoers and does not try to bypass the password prompt."
    print_steamos_steps >&2
  elif can_root; then
    note_ok "privileges: administrator rights available"
  else
    note_miss "privileges: not root and sudo is not available; KMS capture and udev rules will be skipped"
  fi

  # --check 不呼叫 sudo。setcap／udevadm 常在 /usr/sbin，一般使用者的 PATH 沒有它。
  if setcap_bin >/dev/null 2>&1; then
    note_ok "setcap: present"
  else
    note_miss "setcap: not found. KMS capture will be unavailable; other capture methods still work"
  fi

  if have_udevadm; then
    note_ok "udevadm: present"
  else
    note_miss "udevadm: not found. uinput/uhid permissions will not be reloaded"
  fi

  if command -v systemctl >/dev/null 2>&1; then
    note_ok "systemd: systemctl present"
  else
    note_miss "systemd: systemctl not found. The user unit file can still be installed, but it will not be started"
  fi

  if command -v loginctl >/dev/null 2>&1; then
    note_ok "loginctl: present"
  else
    note_miss "loginctl: not found. user lingering will not be enabled"
  fi

  if [ -f "$SCRIPT_DIR/bin/viplestream-server" ]; then
    note_ok "binary: bin/viplestream-server"
  else
    note_fail "binary: bin/viplestream-server is missing"
  fi

  if verify_manifest "$SCRIPT_DIR"; then
    note_ok "manifest: MANIFEST.sha256 matches"
  else
    note_fail "manifest: MANIFEST.sha256 missing or does not match"
  fi

  if [ "$IS_OSTREE" = 1 ]; then
    note_info "rpm-ostree/Bazzite: file capabilities will still be applied (the deb postinst skips setcap here)"
  fi
  if [ "$IS_STEAMOS" = 1 ]; then
    note_info "SteamOS: install root is ~/.local/opt/viplestream-server. Re-run --check after a system update."
  fi
  if [ "$USR_READONLY" = 1 ] && [ "$IS_STEAMOS" != 1 ] && [ "$IS_OSTREE" != 1 ]; then
    note_info "/usr is mounted read-only; using $PREFIX"
  fi

  if dpkg_installed; then
    if [ "$FROM_PACKAGE" = 1 ]; then
      note_info "dpkg package $PKG_NAME is installed; --from-package will not remove it"
    else
      note_info "dpkg package $PKG_NAME is installed; install will stop the service and run apt-get remove (configuration kept)"
    fi
  fi

  if [ -n "$PREFIX" ] && [ -e "$PREFIX/current/bin/viplestream-server" ]; then
    real_installed=$(readlink -f -- "$PREFIX/current/bin/viplestream-server" 2>/dev/null || true)
    note_info "already installed: ${real_installed:-$PREFIX/current/bin/viplestream-server}"
    getcap_path=$(getcap_bin || true)
    if [ -n "$getcap_path" ] && [ -n "$real_installed" ]; then
      # setcap／getcap 不接受 `--`，那個參數會被當成檔名。
      caps=$("$getcap_path" "$real_installed" 2>/dev/null || true)
      if [ -n "$caps" ]; then
        note_ok "file capabilities: $caps"
      else
        note_miss "file capabilities: not set on the installed binary. KMS capture will be unavailable until install.sh is run again"
      fi
    fi
    if [ -f "$RULES_FILE" ]; then
      note_ok "udev rules: $RULES_FILE"
    else
      note_miss "udev rules: $RULES_FILE is not installed"
    fi
    if [ -f "$MODULES_FILE" ]; then
      note_ok "modules-load: $MODULES_FILE"
    else
      note_miss "modules-load: $MODULES_FILE is not installed"
    fi
  else
    if [ -f "$RULES_FILE" ]; then
      note_info "udev rules: $RULES_FILE is already present"
    else
      note_info "udev rules: $RULES_FILE is not installed yet"
    fi
  fi

  if [ "$FAILS" -gt 0 ]; then
    info "result: failed ($FAILS failed, $MISSES missing)"
    return 1
  fi
  if [ "$MISSES" -gt 0 ]; then
    info "result: incomplete (0 failed, $MISSES missing)"
    return 1
  fi
  info "result: ok"
  return 0
}

stop_user_service() {
  if [ -z "$TARGET_USER" ]; then
    return 0
  fi
  if ! command -v systemctl >/dev/null 2>&1; then
    return 0
  fi
  uid=$(id -u "$TARGET_USER")
  if [ ! -d "/run/user/$uid" ]; then
    info "No running systemd session for $TARGET_USER; not stopping the user service."
    return 0
  fi
  runtime=/run/user/$uid
  if as_target_user env XDG_RUNTIME_DIR="$runtime" systemctl --user stop -- "$UNIT_NAME"; then
    info "Stopped $UNIT_NAME."
  else
    warn "could not stop $UNIT_NAME"
  fi
  as_target_user env XDG_RUNTIME_DIR="$runtime" systemctl --user stop -- "$UNIT_ALIAS" || true
}

migrate_dpkg() {
  if [ "$FROM_PACKAGE" = 1 ] || ! dpkg_installed; then
    return 0
  fi
  if ! can_root; then
    die "the dpkg package $PKG_NAME is installed, but root or sudo is required to remove it"
  fi
  info "Stopping $PKG_NAME and removing the dpkg package (configuration is kept)."
  stop_user_service || true
  if command -v apt-get >/dev/null 2>&1; then
    as_root env DEBIAN_FRONTEND=noninteractive apt-get remove -y -- "$PKG_NAME" || die "apt-get remove $PKG_NAME failed"
  else
    as_root env DEBIAN_FRONTEND=noninteractive dpkg --remove -- "$PKG_NAME" || die "dpkg --remove $PKG_NAME failed"
  fi
  info "Removed the dpkg package $PKG_NAME (configuration kept)."
}

copy_payload() {
  if [ "$SCRIPT_DIR" = "$DEST" ]; then
    info "Package directory is already $DEST; not copying."
    verify_manifest "$DEST" || die "manifest check failed"
    return 0
  fi
  case "$PREFIX" in
    "$SCRIPT_DIR"|"$SCRIPT_DIR"/*)
      die "install root $PREFIX is inside the package directory"
      ;;
  esac
  verify_manifest "$SCRIPT_DIR" || die "manifest check failed"
  assert_install_root || die "refusing to copy: bad install root"
  place mkdir -p -- "$PREFIX"
  partial=$PREFIX/.$VERSION.partial.$$
  if [ -e "$partial" ]; then
    die "partial path already exists: $partial"
  fi
  place mkdir -p -- "$partial"
  PARTIAL=$partial
  DO_ROLLBACK=1
  if [ "$PREFIX_NEEDS_ROOT" = 1 ]; then
    as_root cp -a -- "$SCRIPT_DIR"/. "$partial"/ || die "copy failed"
    as_root chown -R -- root:root "$partial" || die "chown failed"
    as_root chmod -R -- u=rwX,go=rX "$partial" || die "chmod failed"
    as_root chmod -- 755 "$partial/bin/viplestream-server" || die "chmod on the binary failed"
  else
    if [ "$HOME_AS_USER" = 1 ]; then
      # 套件目錄可能只有 root 讀得到，所以由 root 讀、目標使用者寫。漏檔或截斷由下面的 verify_manifest 擋。
      (cd "$SCRIPT_DIR" && tar -cf - .) | as_home_owner tar -C "$partial" -xpf - || die "copy failed"
    else
      cp -a -- "$SCRIPT_DIR"/. "$partial"/ || die "copy failed"
    fi
    as_home_owner chmod -- 755 "$partial/bin/viplestream-server" || die "chmod on the binary failed"
  fi
  verify_manifest "$partial" || die "copied tree failed the manifest check"
  if [ -e "$DEST" ]; then
    if [ -L "$DEST" ] || [ ! -d "$DEST" ]; then
      die "version path exists and is not a directory: $DEST"
    fi
    stop_user_service || true
    backup=$PREFIX/.$VERSION.backup.$$
    place mv -- "$DEST" "$backup" || die "cannot move the existing version aside"
    BACKUP=$backup
  fi
  place mv -- "$partial" "$DEST" || die "cannot move the new tree into place"
  PARTIAL=
}

switch_current() {
  assert_install_root || die "refusing to switch current"
  if [ -L "$PREFIX/current" ]; then
    PREVIOUS_CURRENT=$(readlink -- "$PREFIX/current") || die "cannot read current"
    PREVIOUS_SET=1
    case "$PREVIOUS_CURRENT" in
      ""|/*|-*|..|../*|*/..|*/../*)
        die "refusing to replace current; it does not point at a version name: $PREVIOUS_CURRENT"
        ;;
    esac
  elif [ -e "$PREFIX/current" ]; then
    die "$PREFIX/current exists and is not a symlink"
  else
    PREVIOUS_SET=0
    PREVIOUS_CURRENT=
  fi
  tmp=$PREFIX/.current-new.$$
  place rm -f -- "$tmp" || true
  if ! place ln -s -- "$VERSION" "$tmp"; then
    die "cannot create the temporary current symlink"
  fi
  if ! place mv -Tf -- "$tmp" "$PREFIX/current"; then
    place rm -f -- "$tmp" || true
    die "cannot switch current (mv -T failed)"
  fi
  SWITCHED=1
  DO_ROLLBACK=1
}

rollback() {
  set +e
  printf '%s\n' "rolling back to the previous version"
  if [ -n "$PARTIAL" ]; then
    safe_rm_install_path "$PARTIAL" || printf 'warning: could not remove %s\n' "$PARTIAL" >&2
    PARTIAL=
  fi
  if [ -n "$BACKUP" ]; then
    if [ -n "$DEST" ] && [ -d "$DEST" ] && [ ! -L "$DEST" ]; then
      safe_rm_install_path "$DEST" || printf 'warning: could not remove %s\n' "$DEST" >&2
    fi
    place mv -- "$BACKUP" "$DEST" || printf 'warning: could not restore %s\n' "$BACKUP" >&2
    BACKUP=
  fi
  if [ "$SWITCHED" = 1 ]; then
    if [ "$PREVIOUS_SET" = 1 ]; then
      tmp=$PREFIX/.current-rollback.$$
      place ln -s -- "$PREVIOUS_CURRENT" "$tmp"
      place mv -Tf -- "$tmp" "$PREFIX/current"
      place rm -f -- "$tmp"
    else
      place rm -f -- "$PREFIX/current"
    fi
  fi
  set -e
}

install_cli_link() {
  target=$PREFIX/current/bin/viplestream-server
  if try_cli_dir /usr/local/bin "$target"; then
    info "Command symlink: /usr/local/bin/viplestream-server"
    return 0
  fi
  if [ -z "$TARGET_HOME" ]; then
    warn "could not create a viplestream-server command symlink"
    return 0
  fi
  dest=$TARGET_HOME/.local/bin
  as_home_owner mkdir -p -- "$dest" || {
    warn "could not create $dest"
    return 0
  }
  if try_cli_dir "$dest" "$target"; then
    info "Command symlink: $dest/viplestream-server (/usr/local/bin was not writable)."
    info "Add $dest to PATH if new shells do not already include it."
    return 0
  fi
  warn "could not create a viplestream-server command symlink"
  return 0
}

try_cli_dir() {
  dir=$1
  target=$2
  link=$dir/viplestream-server
  if [ -e "$link" ] && [ ! -L "$link" ]; then
    warn "$link exists and is not a symlink; not replacing it"
    return 1
  fi
  tmp=$dir/.viplestream-server.new.$$
  # §REVIEW-1204 U027#1：跨帳號時，家目錄裡的連結、以及指向他家目錄的連結都以他的身分建。
  # 這樣 /usr/local/bin 不會出現別人會執行、內容卻由他決定的指令。
  # 自己 sudo 替自己裝時，/usr/local/bin 的連結照舊由 root 建，家目錄裡的連結以他的身分建。
  if { [ "$CROSS_USER" = 1 ] && [ "$PREFIX_NEEDS_ROOT" != 1 ]; } \
    || { [ "$HOME_AS_USER" = 1 ] && [ "$dir" != /usr/local/bin ]; }; then
    as_home_owner test -w "$dir" || return 1
    as_home_owner ln -sfn -- "$target" "$link" || return 1
    return 0
  fi
  if [ -w "$dir" ] || is_root; then
    rm -f -- "$tmp" || true
    ln -s -- "$target" "$tmp" || return 1
    mv -Tf -- "$tmp" "$link" || {
      rm -f -- "$tmp" || true
      return 1
    }
    return 0
  fi
  if [ "$HAVE_SUDO" != 1 ]; then
    return 1
  fi
  as_root mkdir -p -- "$dir" || return 1
  as_root rm -f -- "$tmp" || true
  as_root ln -s -- "$target" "$tmp" || return 1
  as_root mv -Tf -- "$tmp" "$link" || {
    as_root rm -f -- "$tmp" || true
    return 1
  }
}

# 印出可執行檔的路徑。不存在就回傳 1。不使用 sudo（--check 也會呼叫）。
tool_path() {
  name=$1
  shift
  if command -v "$name" >/dev/null 2>&1; then
    command -v "$name"
    return 0
  fi
  for tp_candidate in "$@"; do
    if [ -x "$tp_candidate" ]; then
      printf '%s\n' "$tp_candidate"
      return 0
    fi
  done
  return 1
}

setcap_bin() {
  tool_path setcap /usr/sbin/setcap /usr/bin/setcap
}

getcap_bin() {
  tool_path getcap /usr/sbin/getcap /usr/bin/getcap
}

udevadm_bin() {
  tool_path udevadm /usr/bin/udevadm /usr/sbin/udevadm /sbin/udevadm
}

have_udevadm() {
  udevadm_bin >/dev/null 2>&1
}

apply_setcap() {
  # §REVIEW-1204 U027#1：執行檔在別人的家目錄，他隨時可以換成自己的程式，這時代做 setcap 等於把 CAP_SYS_ADMIN 交給他。
  # 只印出指令，由管理員決定。
  if [ "$CROSS_USER" = 1 ] && [ "$PREFIX_NEEDS_ROOT" != 1 ]; then
    warn "not setting file capabilities: $TARGET_USER owns this install and could replace the binary. KMS capture will be unavailable; other capture methods still work."
    info "If you trust $TARGET_USER with CAP_SYS_ADMIN, run this yourself (again after every update):"
    info "  setcap cap_sys_admin,cap_sys_nice+p $DEST/bin/viplestream-server"
    return 0
  fi
  if [ "$IS_OSTREE" = 1 ]; then
    info "rpm-ostree environment detected. Setting file capabilities anyway; the deb postinst skips this."
  fi
  link=$PREFIX/current/bin/viplestream-server
  if [ ! -e "$link" ]; then
    warn "binary not found at $link. KMS capture will be unavailable."
    return 0
  fi
  real_bin=$(readlink -f -- "$link" 2>/dev/null || true)
  if [ -z "$real_bin" ] || [ ! -f "$real_bin" ]; then
    warn "cannot resolve the real binary for setcap. KMS capture will be unavailable."
    return 0
  fi
  real_root=$(readlink -f -- "$PREFIX" 2>/dev/null || true)
  case "$real_bin" in
    "$real_root"/*) ;;
    *)
      warn "binary resolves outside the install root ($real_bin). Not calling setcap."
      return 0
      ;;
  esac
  if ! can_root; then
    warn "no administrator rights, so setcap was not applied. KMS capture will be unavailable; other capture methods still work."
    return 0
  fi
  setcap_path=$(setcap_bin || true)
  if [ -z "$setcap_path" ]; then
    warn "setcap was not found. KMS capture will be unavailable; other capture methods still work."
    return 0
  fi
  info "Setting CAP_SYS_ADMIN, CAP_SYS_NICE capabilities on $real_bin."
  # libcap 的 setcap 沒有 GNU 的 `--`。寫了 `--` 會去改一個名叫 `--` 的檔案。
  if as_root "$setcap_path" cap_sys_admin,cap_sys_nice+p "$real_bin"; then
    info "CAP_SYS_ADMIN, CAP_SYS_NICE capabilities set."
    if ! as_root "$setcap_path" -v cap_sys_admin,cap_sys_nice+p "$real_bin"; then
      warn "setcap reported success but the capabilities did not verify. KMS capture may be unavailable."
    fi
  else
    warn "setcap failed. KMS capture will be unavailable; other capture methods still work."
  fi
  if [ "$PREFIX_NEEDS_ROOT" != 1 ]; then
    info "The binary is owned by the user. Run install.sh again after replacing it so setcap is applied to the new file."
  fi
}

write_root_file() {
  dest=$1
  mode=$2
  src=$3
  if ! can_root; then
    return 1
  fi
  dest_dir=$(dirname -- "$dest")
  as_root mkdir -p -- "$dest_dir" || return 1
  as_root cp -- "$src" "$dest" || return 1
  as_root chmod -- "$mode" "$dest" || return 1
}

install_udev() {
  if ! can_root; then
    warn "no administrator rights; skipping udev rules, modules-load, and modprobe. /dev/uinput and /dev/uhid may not be accessible."
    return 0
  fi
  rules_src=
  for c in \
    "$SCRIPT_DIR/share/viplestream-server/udev/rules.d/60-viplestream.rules" \
    "$SCRIPT_DIR/share/viplestream-server/udev/rules.d/60-sunshine.rules" \
    "$SCRIPT_DIR/share/viplestream-server/60-sunshine.rules"
  do
    if [ -f "$c" ] && [ ! -L "$c" ]; then
      rules_src=$c
      break
    fi
  done
  TMP_FILE=$(mktemp) || die "mktemp failed"
  if [ -n "$rules_src" ]; then
    cp -- "$rules_src" "$TMP_FILE" || die "cannot read udev rules"
  else
    # 裝置名稱必須跟伺服器建立的虛擬手把一致（Sunshine …），不能改名。
    cat > "$TMP_FILE" <<'EOF'
# Allows Sunshine to acces /dev/uinput
KERNEL=="uinput", SUBSYSTEM=="misc", OPTIONS+="static_node=uinput", GROUP="input", MODE="0660", TAG+="uaccess"

# Allows Sunshine to access /dev/uhid
KERNEL=="uhid", GROUP="input", MODE="0660", TAG+="uaccess"

# Joypads
KERNEL=="hidraw*", ATTRS{name}=="Sunshine PS5 (virtual) pad", GROUP="input", MODE="0660", TAG+="uaccess"
SUBSYSTEMS=="input", ATTRS{name}=="Sunshine X-Box One (virtual) pad", GROUP="input", MODE="0660", TAG+="uaccess"
SUBSYSTEMS=="input", ATTRS{name}=="Sunshine gamepad (virtual) motion sensors", GROUP="input", MODE="0660", TAG+="uaccess"
SUBSYSTEMS=="input", ATTRS{name}=="Sunshine Nintendo (virtual) pad", GROUP="input", MODE="0660", TAG+="uaccess"
EOF
  fi
  if write_root_file "$RULES_FILE" 644 "$TMP_FILE"; then
    info "Installed $RULES_FILE."
  else
    warn "could not install $RULES_FILE"
  fi
  rm -f -- "$TMP_FILE" || true
  TMP_FILE=

  # .deb 的 60-sunshine.conf 只有 uhid。設計要求 uinput 與 uhid 都載入
  # （udev 規則與 Arch 的 sunshine.install 都會用到 uinput）。
  TMP_FILE=$(mktemp) || die "mktemp failed"
  cat > "$TMP_FILE" <<'EOF'
# uinput: virtual gamepads (see 60-viplestream.rules)
uinput
# uhid: DualSense (DS5) emulation
uhid
EOF
  if write_root_file "$MODULES_FILE" 644 "$TMP_FILE"; then
    info "Installed $MODULES_FILE."
  else
    warn "could not install $MODULES_FILE"
  fi
  rm -f -- "$TMP_FILE" || true
  TMP_FILE=

  if as_root modprobe -- uinput; then
    info "Loaded uinput."
  else
    warn "modprobe uinput failed (it may be built in)"
  fi
  if as_root modprobe -- uhid; then
    info "Loaded uhid."
  else
    warn "modprobe uhid failed (it may be built in)"
  fi

  udev_path=$(udevadm_bin || true)
  if [ -n "$udev_path" ]; then
    info "Reloading udev rules."
    if as_root "$udev_path" control --reload-rules \
      && as_root "$udev_path" trigger --property-match=DEVNAME=/dev/uinput \
      && as_root "$udev_path" trigger --property-match=DEVNAME=/dev/uhid
    then
      info "Udev rules reloaded successfully."
    else
      warn "udevadm reload or trigger failed"
    fi
  else
    warn "udevadm not found. Reboot, or run udevadm control --reload-rules once it is installed."
  fi
}

# 由外而內建立目錄。已存在的目錄不改擁有者。以 root 執行時由目標使用者自己建（as_home_owner），
# 所以不需要事後 chown。任一路徑若是符號連結就停下，避免寫入跟著連結跑。
ensure_user_dirs() {
  for udir in "$@"; do
    if [ -L "$udir" ]; then
      die "refusing to use a symlink: $udir"
    fi
    if [ -e "$udir" ] && [ ! -d "$udir" ]; then
      die "not a directory: $udir"
    fi
  done
  for udir in "$@"; do
    if [ -d "$udir" ]; then
      continue
    fi
    as_home_owner mkdir -- "$udir" || die "cannot create $udir"
  done
}

install_unit() {
  if [ -z "$TARGET_HOME" ] || [ -z "$TARGET_USER" ]; then
    info ""
    info "Note: target user is not set (for example 'dpkg -i' or this script was run as raw root)."
    info "      To enable auto-start on boot, run as the streaming user:"
    info "        systemctl --user enable $UNIT_NAME"
    info "        sudo loginctl enable-linger \$USER"
    info ""
    return 0
  fi
  unit_dir=$TARGET_HOME/.config/systemd/user
  wants_dir=$unit_dir/graphical-session.target.wants
  unit_path=$unit_dir/$UNIT_NAME
  ensure_user_dirs \
    "$TARGET_HOME/.config" \
    "$TARGET_HOME/.config/systemd" \
    "$unit_dir" \
    "$wants_dir"
  if [ -L "$unit_path" ]; then
    die "refusing to write the unit through a symlink: $unit_path"
  fi
  if [ -e "$unit_path" ] && [ ! -f "$unit_path" ]; then
    die "unit path exists and is not a regular file: $unit_path"
  fi
  exec_path=$PREFIX/current/bin/viplestream-server
  # 內容對齊 packaging/linux/app-app.viplestream.server.service.in 套用後的 .deb unit。
  # ExecStart 改指可攜版的 current，不指 /usr/bin。ExecStop 在 .deb 裡是空的，這裡不寫。
  write_home_file "$unit_path" <<EOF || die "cannot write $unit_path"
[Unit]
Description=Self-hosted game stream host for VipleStream
# VipleStream §K.1: Wayland XDG portal session can break after client
# disconnect (libwayland EPIPE on the display socket → process exits
# with status 1).  Until upstream root-cause is patched in
# wayland.cpp / portalgrab.cpp, rely on systemd to keep the server
# resilient: 60s window with up to 30 restart attempts, 2s back-off
# between each.  In practice the server recovers within 2-4 seconds
# and remains pairable from the same client without manual restart.
StartLimitIntervalSec=60
StartLimitBurst=30
After=graphical-session.target xdg-desktop-autostart.target xdg-desktop-portal.service

[Service]
# Avoid starting Sunshine before the desktop is fully initialized.
ExecStartPre=/bin/sleep 5
ExecStart=$exec_path
Restart=always
RestartSec=2s

[Install]
WantedBy=graphical-session.target
Alias=sunshine.service
EOF
  as_home_owner chmod -- 644 "$unit_path" || die "chmod on the unit failed"
  # 別名或 wants 若已是一般檔案就不要蓋掉。符號連結用 mv -T 換掉，不跟著連結寫入。
  alias_path=$unit_dir/$UNIT_ALIAS
  if [ -e "$alias_path" ] && [ ! -L "$alias_path" ]; then
    warn "$alias_path exists and is not a symlink; not replacing it"
  else
    alias_tmp=$unit_dir/.${UNIT_ALIAS}.new.$$
    as_home_owner rm -f -- "$alias_tmp" || true
    as_home_owner ln -s -- "$unit_path" "$alias_tmp" || die "cannot enable $UNIT_ALIAS"
    as_home_owner mv -Tf -- "$alias_tmp" "$alias_path" || {
      as_home_owner rm -f -- "$alias_tmp" || true
      die "cannot enable $UNIT_ALIAS"
    }
  fi
  wants_link=$wants_dir/$UNIT_NAME
  if [ -e "$wants_link" ] && [ ! -L "$wants_link" ]; then
    warn "$wants_link exists and is not a symlink; not replacing it"
  else
    wants_tmp=$wants_dir/.wants-new.$$
    as_home_owner rm -f -- "$wants_tmp" || true
    as_home_owner ln -s -- "$unit_path" "$wants_tmp" || die "cannot enable $UNIT_NAME"
    as_home_owner mv -Tf -- "$wants_tmp" "$wants_link" || {
      as_home_owner rm -f -- "$wants_tmp" || true
      die "cannot enable $UNIT_NAME"
    }
  fi
  info "Enabling user service for $TARGET_USER (auto-start on graphical session)."
  info "  unit installed under $unit_dir/"

  uid=$(id -u "$TARGET_USER")
  if [ -d "/run/user/$uid" ] && command -v systemctl >/dev/null 2>&1; then
    if as_target_user env XDG_RUNTIME_DIR="/run/user/$uid" systemctl --user daemon-reload; then
      info "Reloaded the user systemd manager."
    else
      warn "could not reload the user systemd manager; the new unit applies at the next login"
    fi
  fi

  if command -v loginctl >/dev/null 2>&1 && can_root; then
    info "Enabling user lingering so user systemd starts at boot."
    if as_root loginctl enable-linger "$TARGET_USER"; then
      info "  Linger=yes for $TARGET_USER"
    else
      warn "could not enable lingering — run 'sudo loginctl enable-linger $TARGET_USER' manually"
    fi
  elif ! can_root; then
    warn "no administrator rights, so lingering was not enabled. Run 'sudo loginctl enable-linger $TARGET_USER' so the server can start at boot."
  else
    warn "loginctl not found. Run 'sudo loginctl enable-linger $TARGET_USER' when it is available."
  fi
}

find_first_file() {
  for c in "$@"; do
    if [ -f "$c" ] && [ ! -L "$c" ]; then
      printf '%s\n' "$c"
      return 0
    fi
  done
  return 1
}

install_desktop() {
  if [ -z "$TARGET_HOME" ]; then
    warn "no target user; skipping the desktop file and icon"
    return 0
  fi
  apps=$TARGET_HOME/.local/share/applications
  icon_dir=$TARGET_HOME/.local/share/icons/hicolor/scalable/apps
  status_dir=$TARGET_HOME/.local/share/icons/hicolor/scalable/status
  ensure_user_dirs \
    "$TARGET_HOME/.local" \
    "$TARGET_HOME/.local/share" \
    "$apps" \
    "$TARGET_HOME/.local/share/icons" \
    "$TARGET_HOME/.local/share/icons/hicolor" \
    "$TARGET_HOME/.local/share/icons/hicolor/scalable" \
    "$icon_dir" \
    "$status_dir"
  desktop=$apps/app.viplestream.server.desktop
  terminal=$apps/app.viplestream.server.terminal.desktop
  if [ -L "$desktop" ] || [ -L "$terminal" ]; then
    die "refusing to write a desktop file through a symlink"
  fi
  # 失敗只讓這個函式回傳，不觸發整次安裝回滾（呼叫端只警告）。
  write_home_file "$desktop" <<EOF || return 1
[Desktop Entry]
Actions=RunInTerminal;
Categories=RemoteAccess;Network;
Comment=Self-hosted game stream host for VipleStream
Exec=/usr/bin/env systemctl start --u app-app.viplestream.server
Icon=app.viplestream.server
StartupWMClass=app.viplestream.server
Keywords=gamestream;stream;moonlight;remote play;
Name=VipleStream-Server
Type=Application
Version=1.0

[Desktop Action RunInTerminal]
Exec=gio launch "$apps/app.viplestream.server.terminal.desktop"
Icon=application-x-executable
Name=Run in Terminal
EOF
  write_home_file "$terminal" <<EOF || return 1
[Desktop Entry]
Name=VipleStream-Server
Exec=$PREFIX/current/bin/viplestream-server
Terminal=true
Type=Application
NoDisplay=true
EOF
  as_home_owner chmod -- 644 "$desktop" "$terminal" || return 1
  info "Installed desktop files under $apps/."

  icon=$(find_first_file \
    "$SCRIPT_DIR/share/icons/hicolor/scalable/apps/app.viplestream.server.svg" \
    "$SCRIPT_DIR/share/viplestream-server/app.viplestream.server.svg" \
    "$SCRIPT_DIR/share/viplestream-server/sunshine.svg" \
    "$SCRIPT_DIR/sunshine.svg" || true)
  icon_dest=$icon_dir/app.viplestream.server.svg
  if [ -L "$icon_dest" ]; then
    warn "not replacing symlink $icon_dest"
  elif [ -n "$icon" ]; then
    if write_home_file "$icon_dest" < "$icon"; then
      as_home_owner chmod -- 644 "$icon_dest" || warn "chmod failed: $icon_dest"
      info "Installed icon $icon_dest."
    else
      warn "could not copy the icon to $icon_dest"
    fi
  else
    warn "icon file not found in the package; the desktop entry uses Icon=app.viplestream.server with no local file"
  fi

  copy_status_icon() {
    src_name=$1
    dest_name=$2
    src=$(find_first_file \
      "$SCRIPT_DIR/share/icons/hicolor/scalable/status/$dest_name" \
      "$SCRIPT_DIR/share/viplestream-server/$src_name" \
      "$SCRIPT_DIR/share/viplestream-server/$dest_name" || true)
    if [ -n "$src" ]; then
      dest_path=$status_dir/$dest_name
      if [ -L "$dest_path" ]; then
        warn "not replacing symlink $dest_path"
      elif write_home_file "$dest_path" < "$src"; then
        as_home_owner chmod -- 644 "$dest_path" || warn "chmod failed: $dest_path"
      else
        warn "could not copy $dest_name"
      fi
    fi
  }
  copy_status_icon sunshine-tray.svg app.viplestream.server-tray.svg
  copy_status_icon sunshine-playing.svg app.viplestream.server-playing.svg
  copy_status_icon sunshine-pausing.svg app.viplestream.server-pausing.svg
  copy_status_icon sunshine-locked.svg app.viplestream.server-locked.svg
}

remove_our_symlink() {
  link=$1
  if [ ! -L "$link" ]; then
    return 0
  fi
  raw=$(readlink -- "$link" || true)
  case "$raw" in
    /*) abs=$raw ;;
    *) abs=$(dirname -- "$link")/$raw ;;
  esac
  real=$(readlink -f -- "$abs" 2>/dev/null || true)
  real_root=$(readlink -f -- "$PREFIX" 2>/dev/null || true)
  case "$real" in
    "$real_root"/*)
      if [ "$HOME_AS_USER" = 1 ] && [ "$link" != /usr/local/bin/viplestream-server ]; then
        as_home_owner rm -f -- "$link" || return 1
      elif [ -w "$(dirname -- "$link")" ] || is_root; then
        rm -f -- "$link" || return 1
      elif [ "$HAVE_SUDO" = 1 ]; then
        as_root rm -f -- "$link" || return 1
      else
        warn "cannot remove $link (no write permission)"
        return 1
      fi
      info "Removed $link."
      ;;
  esac
  return 0
}

remove_user_files() {
  if [ -z "$TARGET_HOME" ]; then
    warn "no target user; skipping the user unit and desktop files"
    return 0
  fi
  unit_dir=$TARGET_HOME/.config/systemd/user
  unit_path=$unit_dir/$UNIT_NAME
  if [ -f "$unit_path" ] && [ ! -L "$unit_path" ]; then
    if grep -F -q -- "$PREFIX/current/bin/viplestream-server" "$unit_path" 2>/dev/null; then
      as_home_owner rm -f -- "$unit_path" || return 1
      info "Removed $unit_path."
    fi
  fi
  for link in \
    "$unit_dir/$UNIT_ALIAS" \
    "$unit_dir/graphical-session.target.wants/$UNIT_NAME"
  do
    if [ -L "$link" ]; then
      raw=$(readlink -- "$link" || true)
      case "$raw" in
        *app-app.viplestream.server.service)
          as_home_owner rm -f -- "$link" || return 1
          info "Removed $link."
          ;;
      esac
    fi
  done
  apps=$TARGET_HOME/.local/share/applications
  as_home_owner rm -f -- "$apps/app.viplestream.server.desktop" "$apps/app.viplestream.server.terminal.desktop" || return 1
  icon_dir=$TARGET_HOME/.local/share/icons/hicolor/scalable
  as_home_owner rm -f -- \
    "$icon_dir/apps/app.viplestream.server.svg" \
    "$icon_dir/status/app.viplestream.server-tray.svg" \
    "$icon_dir/status/app.viplestream.server-playing.svg" \
    "$icon_dir/status/app.viplestream.server-pausing.svg" \
    "$icon_dir/status/app.viplestream.server-locked.svg" || return 1
  if [ -n "$TARGET_HOME" ]; then
    remove_our_symlink "$TARGET_HOME/.local/bin/viplestream-server" || return 1
  fi
  return 0
}

prefix_has_foreign_files() {
  if [ ! -d "$PREFIX" ]; then
    return 1
  fi
  found=1
  for child in "$PREFIX"/* "$PREFIX"/.[!.]* "$PREFIX"/..?*; do
    if [ ! -e "$child" ] && [ ! -L "$child" ]; then
      continue
    fi
    base=$(basename -- "$child")
    case "$base" in
      current)
        if [ -L "$child" ]; then
          continue
        fi
        found=0
        ;;
      .*.partial.[0-9]*|.*.backup.[0-9]*)
        continue
        ;;
      .*|*[!A-Za-z0-9._+]*)
        found=0
        ;;
      *)
        if [ -d "$child" ] && [ ! -L "$child" ] && [ -f "$child/bin/viplestream-server" ]; then
          continue
        fi
        found=0
        ;;
    esac
  done
  # found=1 表示沒有陌生檔案（或目錄是空的）。回傳 0 表示「有」陌生檔案。
  [ "$found" = 0 ]
}

other_install_remains() {
  for candidate in /opt/viplestream-server /var/opt/viplestream-server; do
    if [ "$candidate" = "$PREFIX" ]; then
      continue
    fi
    if [ -e "$candidate/current/bin/viplestream-server" ]; then
      return 0
    fi
  done
  if [ -n "$TARGET_HOME" ]; then
    candidate=$TARGET_HOME/.local/opt/viplestream-server
    if [ "$candidate" != "$PREFIX" ] && [ -e "$candidate/current/bin/viplestream-server" ]; then
      return 0
    fi
  fi
  return 1
}

remove_global_rules() {
  if other_install_remains; then
    info "Another install is still present; leaving $RULES_FILE and $MODULES_FILE in place."
    return 0
  fi
  if [ ! -e "$RULES_FILE" ] && [ ! -e "$MODULES_FILE" ]; then
    return 0
  fi
  if ! can_root; then
    warn "cannot remove $RULES_FILE and $MODULES_FILE without administrator rights"
    return 1
  fi
  # 只刪這兩個固定路徑，不用 rm -rf。
  rules_failed=0
  if [ -e "$RULES_FILE" ] || [ -L "$RULES_FILE" ]; then
    if [ "$RULES_FILE" = /etc/udev/rules.d/60-viplestream.rules ]; then
      if ! as_root rm -f -- "$RULES_FILE"; then
        warn "could not remove $RULES_FILE"
        rules_failed=1
      fi
    fi
  fi
  if [ -e "$MODULES_FILE" ] || [ -L "$MODULES_FILE" ]; then
    if [ "$MODULES_FILE" = /etc/modules-load.d/60-viplestream.conf ]; then
      if ! as_root rm -f -- "$MODULES_FILE"; then
        warn "could not remove $MODULES_FILE"
        rules_failed=1
      fi
    fi
  fi
  udev_path=$(udevadm_bin || true)
  if [ -n "$udev_path" ]; then
    as_root "$udev_path" control --reload-rules || warn "udevadm reload failed"
  fi
  if [ "$rules_failed" = 1 ]; then
    return 1
  fi
  info "Removed udev rules and modules-load configuration."
  return 0
}

do_uninstall() {
  if [ -z "$PREFIX" ]; then
    die "cannot uninstall: install root is not set"
  fi
  assert_install_root || die "refusing to uninstall: bad install root"
  if steamos_password_blocked; then
    print_steamos_steps
    exit 1
  fi
  stop_user_service || true
  remove_user_files || UNINSTALL_PROBLEM=1
  remove_our_symlink /usr/local/bin/viplestream-server || UNINSTALL_PROBLEM=1
  if [ -d "$PREFIX" ]; then
    if [ -L "$PREFIX/current" ]; then
      if [ "$HOME_AS_USER" = 1 ] && [ "$PREFIX_NEEDS_ROOT" != 1 ]; then
        if ! home_rm -f -- "$PREFIX/current"; then
          warn "could not remove $PREFIX/current"
          UNINSTALL_PROBLEM=1
        fi
      elif ! rm -f -- "$PREFIX/current"; then
        if ! place rm -f -- "$PREFIX/current"; then
          warn "could not remove $PREFIX/current"
          UNINSTALL_PROBLEM=1
        fi
      fi
    elif [ -e "$PREFIX/current" ]; then
      warn "leaving $PREFIX/current because it is not a symlink"
      UNINSTALL_PROBLEM=1
    fi
    for child in "$PREFIX"/* "$PREFIX"/.[!.]* "$PREFIX"/..?*; do
      if [ ! -e "$child" ] && [ ! -L "$child" ]; then
        continue
      fi
      if [ -L "$child" ]; then
        warn "leaving symlink $child (not removing through a symlink)"
        UNINSTALL_PROBLEM=1
        continue
      fi
      base=$(basename -- "$child")
      case "$base" in
        .*.partial.[0-9]*|.*.backup.[0-9]*)
          # 單一目錄刪不掉時先警告。後面若整棵安裝根刪得掉，就不算失敗。
          if ! safe_rm_install_path "$child"; then
            warn "could not remove $child"
          fi
          ;;
        *[!A-Za-z0-9._+]*|.*)
          warn "leaving unexpected path $child"
          UNINSTALL_PROBLEM=1
          ;;
        *)
          if [ -d "$child" ] && [ -f "$child/bin/viplestream-server" ]; then
            if ! safe_rm_install_path "$child"; then
              warn "could not remove $child"
            fi
          else
            warn "leaving unexpected path $child"
            UNINSTALL_PROBLEM=1
          fi
          ;;
      esac
    done
    if prefix_has_foreign_files; then
      warn "leaving $PREFIX because it still contains unexpected files"
      UNINSTALL_PROBLEM=1
    else
      ALLOW_RM_ROOT=1
      if ! safe_rm_install_path "$PREFIX"; then
        warn "could not remove $PREFIX"
        UNINSTALL_PROBLEM=1
      fi
    fi
  else
    info "Install root is not present: $PREFIX"
  fi
  remove_global_rules || UNINSTALL_PROBLEM=1
  if [ "$PURGE" = 1 ]; then
    safe_rm_config || UNINSTALL_PROBLEM=1
  fi
  if [ "$UNINSTALL_PROBLEM" = 1 ]; then
    info "Uninstall did not fully remove $PREFIX."
    return 1
  fi
  info "Uninstall finished for $PREFIX."
  return 0
}

# 擁有者判斷、實際路徑與 chown 抽成小函式，讓非 root 單元測試以 source 覆寫，不走環境變數以免 sudo -E 注入。
repair_path_uid() {
  stat -c '%u' -- "$1" 2>/dev/null || true
}

repair_user_group() {
  id -gn "$1" 2>/dev/null || true
}

repair_chown_path() {
  chown -h -- "$1" "$2"
}

repair_realpath() {
  readlink -f -- "$1" 2>/dev/null || true
}

# 目錄必須是 root 擁有，而且 group 與 other 都不能寫：一般使用者改不了裡面的項目名稱，
# 所以可以在 cd 進去並用 pwd -P 核對後，用相對名稱 chown。
repair_root_dir_safe() {
  rds_path=$1
  if [ "$(repair_path_uid "$rds_path")" != 0 ]; then
    return 1
  fi
  rds_perms=$(stat -c '%A' -- "$rds_path" 2>/dev/null || true)
  [ -n "$rds_perms" ] || return 1
  case "$rds_perms" in
    ????w?????|????????w?) return 1 ;;
  esac
  return 0
}

# 唯讀檢查目錄底下（不跟符號連結）是否有 root 擁有的項目。
# 0＝有、1＝沒有、2＝無法檢查。
repair_tree_has_root_item() {
  rth_path=$1
  rth_list=$(mktemp 2>/dev/null || true)
  if [ -z "$rth_list" ]; then
    return 2
  fi
  if ! find "$rth_path" -mindepth 1 -print > "$rth_list" 2>/dev/null; then
    rm -f -- "$rth_list" || true
    return 2
  fi
  rth_found=1
  while IFS= read -r rth_entry || [ -n "$rth_entry" ]; do
    [ -n "$rth_entry" ] || continue
    if [ -L "$rth_entry" ]; then
      continue
    fi
    if [ "$(repair_path_uid "$rth_entry")" = 0 ]; then
      rth_found=0
      break
    fi
  done < "$rth_list"
  rm -f -- "$rth_list" || true
  return "$rth_found"
}

# 必須在子 shell 裡呼叫：用相對名稱 cd 進目標，確認實際路徑與擁有者，才在裡面做事。
repair_enter_relative() {
  rer_rel=$1
  rer_expected=$2
  if ! CDPATH= cd -P -- "$rer_rel" 2>/dev/null; then
    warn "could not enter $rer_expected; skipping ownership repair."
    return 1
  fi
  rer_actual=$(pwd -P 2>/dev/null || true)
  if [ "$rer_actual" != "$rer_expected" ]; then
    warn "refusing ownership repair in $rer_expected: it resolved to ${rer_actual:-an unknown path}."
    return 1
  fi
  if ! repair_root_dir_safe .; then
    warn "refusing ownership repair in $rer_expected: it is not a root-owned directory closed to other users."
    return 1
  fi
  return 0
}

# 在已經 cd 進去並驗證過的 root 目錄裡，由下而上修。目錄本身由呼叫端在離開後最後 chown。
# 只用相對名稱（./name），不把完整路徑交給 chown。
repair_tree_contents() {
  rtc_expected=$1
  set -- ./* ./.[!.]* ./..?*

  # 先處理子目錄（遞迴到最深處），再處理這一層的一般檔；目錄本身由呼叫端最後才 chown。
  for rtc_entry in "$@"; do
    if [ ! -e "$rtc_entry" ] && [ ! -L "$rtc_entry" ]; then
      continue
    fi
    if [ -L "$rtc_entry" ] || [ ! -d "$rtc_entry" ]; then
      continue
    fi
    rtc_name=${rtc_entry#./}
    rtc_full=$rtc_expected/$rtc_name
    if [ "$(repair_path_uid "$rtc_entry")" != 0 ]; then
      rtc_mixed=0
      repair_tree_has_root_item "$rtc_full" || rtc_mixed=$?
      if [ "$rtc_mixed" = 0 ]; then
        warn "not repairing mixed ownership under $rtc_full ($rtc_name is not owned by root but contains root-owned items). Fix it manually with: sudo find '$rtc_full' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
      elif [ "$rtc_mixed" = 2 ]; then
        warn "could not inspect $rtc_full. Fix it manually with: sudo find '$rtc_full' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
      fi
      continue
    fi
    if ! repair_root_dir_safe "$rtc_entry"; then
      warn "not entering $rtc_full: it is owned by root but writable by other users. Fix it manually with: sudo find '$rtc_full' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
      continue
    fi
    if ( repair_enter_relative "$rtc_entry" "$rtc_full" && repair_tree_contents "$rtc_full" ); then
      if repair_chown_path "$RT_OWNER" "$rtc_entry"; then
        printf 'x\n' >> "$RT_FIXED_FILE" || true
      else
        printf 'x\n' >> "$RT_FAILED_FILE" || true
        warn "could not give $rtc_full back to $TARGET_USER"
      fi
    fi
  done

  for rtc_entry in "$@"; do
    if [ ! -e "$rtc_entry" ] && [ ! -L "$rtc_entry" ]; then
      continue
    fi
    if [ -d "$rtc_entry" ] && [ ! -L "$rtc_entry" ]; then
      continue
    fi
    rtc_name=${rtc_entry#./}
    rtc_full=$rtc_expected/$rtc_name
    if [ -L "$rtc_entry" ]; then
      warn "skipping symlink inside $rtc_expected: $rtc_full"
      continue
    fi
    if [ -f "$rtc_entry" ] && [ "$(repair_path_uid "$rtc_entry")" = 0 ]; then
      if repair_chown_path "$RT_OWNER" "$rtc_entry"; then
        printf 'x\n' >> "$RT_FIXED_FILE" || true
      else
        printf 'x\n' >> "$RT_FAILED_FILE" || true
        warn "could not give $rtc_full back to $TARGET_USER"
      fi
    fi
  done
  return 0
}

# 舊版以 sudo 執行時，~/.config 與 ~/.config/sunshine 也可能留成 root 擁有，
# 導致 server 以使用者身分啟動後寫不進設定與配對資料。
# .config 本身與 .local 一樣只修目錄本身；.config/sunshine 由下而上修，只進入 root 擁有且其他人不可寫的目錄。
# 使用者擁有的目錄裡有 root 擁有的項目（混合狀態）不修，印出手動指令。
repair_config_dirs() {
  rc_real_home=$1
  rc_can_repair=$2
  rc_group=$3
  rc_owner_hint=$TARGET_USER
  if [ -n "$rc_group" ]; then
    rc_owner_hint=$TARGET_USER:$rc_group
  fi
  rc_display_cfg=$TARGET_HOME/.config
  rc_display_sun=$TARGET_HOME/.config/sunshine
  rc_real_cfg=$rc_real_home/.config
  rc_real_sun=$rc_real_home/.config/sunshine

  if [ "$rc_can_repair" != 1 ]; then
    if [ -L "$rc_display_cfg" ]; then
      warn "skipping ownership repair for $rc_display_cfg: it is a symlink."
      return 0
    fi
    if [ ! -e "$rc_display_cfg" ]; then
      return 0
    fi
    if [ ! -d "$rc_display_cfg" ]; then
      warn "skipping ownership repair for $rc_display_cfg: not a directory."
      return 0
    fi
    rc_real_cfg_check=$(repair_realpath "$rc_display_cfg")
    if [ "$rc_real_cfg_check" != "$rc_real_cfg" ]; then
      warn "skipping ownership repair for $rc_display_cfg: resolves outside $rc_real_home."
      return 0
    fi
    if [ "$(repair_path_uid "$rc_display_cfg")" = 0 ]; then
      warn "$rc_display_cfg is owned by root (left by an earlier install run with sudo). Run 'sudo ./install.sh' once from $TARGET_USER, or fix it manually with: sudo chown -h $rc_owner_hint '$rc_display_cfg'"
    fi
    if [ -L "$rc_display_sun" ]; then
      warn "skipping ownership repair for $rc_display_sun: it is a symlink."
      return 0
    fi
    if [ ! -e "$rc_display_sun" ]; then
      return 0
    fi
    if [ ! -d "$rc_display_sun" ]; then
      warn "skipping ownership repair for $rc_display_sun: not a directory."
      return 0
    fi
    rc_real_sun_check=$(repair_realpath "$rc_display_sun")
    if [ "$rc_real_sun_check" != "$rc_real_sun" ]; then
      warn "skipping ownership repair for $rc_display_sun: resolves outside $rc_real_home."
      return 0
    fi
    rc_has_root=0
    repair_tree_has_root_item "$rc_real_sun" || rc_has_root=$?
    if [ "$(repair_path_uid "$rc_display_sun")" = 0 ] || [ "$rc_has_root" = 0 ]; then
      warn "$rc_display_sun is owned by root (left by an earlier install run with sudo). Run 'sudo ./install.sh' once from $TARGET_USER, or fix it manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $rc_owner_hint -- {} +"
    fi
    return 0
  fi

  if [ -n "$rc_group" ]; then
    RT_OWNER=$TARGET_USER:$rc_group
  else
    RT_OWNER=$TARGET_USER
  fi
  RT_OWNER_HINT=$rc_owner_hint
  RT_FIXED_FILE=$(mktemp 2>/dev/null || true)
  RT_FAILED_FILE=$(mktemp 2>/dev/null || true)
  if [ -z "$RT_FIXED_FILE" ] || [ -z "$RT_FAILED_FILE" ]; then
    rm -f -- "${RT_FIXED_FILE:-}" "${RT_FAILED_FILE:-}" 2>/dev/null || true
    RT_FIXED_FILE=
    RT_FAILED_FILE=
    warn "could not inspect $rc_display_sun (mktemp failed). Fix ownership manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $rc_owner_hint -- {} +"
    return 0
  fi

  (
    if ! CDPATH= cd -P -- "$rc_real_home" 2>/dev/null; then
      warn "cannot enter $rc_real_home; skipping ownership repair for $rc_display_cfg."
      exit 0
    fi
    if [ "$(pwd -P 2>/dev/null || true)" != "$rc_real_home" ]; then
      warn "skipping ownership repair for $rc_display_cfg: cannot verify $rc_real_home."
      exit 0
    fi

    rc_cfg_path=./.config
    if [ -L "$rc_cfg_path" ]; then
      warn "skipping ownership repair for $rc_display_cfg: it is a symlink."
      exit 0
    fi
    if [ ! -e "$rc_cfg_path" ]; then
      exit 0
    fi
    if [ ! -d "$rc_cfg_path" ]; then
      warn "skipping ownership repair for $rc_display_cfg: not a directory."
      exit 0
    fi
    rc_cfg_real=$(repair_realpath "$rc_cfg_path")
    if [ "$rc_cfg_real" != "$rc_real_cfg" ]; then
      warn "skipping ownership repair for $rc_display_cfg: resolves outside $rc_real_home."
      exit 0
    fi
    rc_cfg_uid=$(repair_path_uid "$rc_cfg_path")
    rc_cfg_safe=0
    if [ "$rc_cfg_uid" = 0 ] && repair_root_dir_safe "$rc_cfg_path"; then
      rc_cfg_safe=1
    fi
    rc_sun_path=$rc_cfg_path/sunshine

    if [ "$rc_cfg_safe" = 1 ]; then
      (
        if ! repair_enter_relative "$rc_cfg_path" "$rc_real_cfg"; then
          exit 0
        fi
        rc_sun_rel=./sunshine
        if [ -L "$rc_sun_rel" ]; then
          warn "skipping ownership repair for $rc_display_sun: it is a symlink."
          exit 0
        fi
        if [ ! -e "$rc_sun_rel" ]; then
          exit 0
        fi
        if [ ! -d "$rc_sun_rel" ]; then
          warn "skipping ownership repair for $rc_display_sun: not a directory."
          exit 0
        fi
        rc_sun_real=$(repair_realpath "$rc_sun_rel")
        if [ "$rc_sun_real" != "$rc_real_sun" ]; then
          warn "skipping ownership repair for $rc_display_sun: resolves outside $rc_real_home."
          exit 0
        fi
        if [ "$(repair_path_uid "$rc_sun_rel")" != 0 ]; then
          rc_sun_mixed=0
          repair_tree_has_root_item "$rc_real_sun" || rc_sun_mixed=$?
          if [ "$rc_sun_mixed" = 0 ]; then
            warn "not repairing mixed ownership under $rc_display_sun: it is not owned by root but contains root-owned items. Fix it manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
          elif [ "$rc_sun_mixed" = 2 ]; then
            warn "could not inspect $rc_display_sun. Fix it manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
          fi
          exit 0
        fi
        if ! repair_root_dir_safe "$rc_sun_rel"; then
          warn "not entering $rc_display_sun: it is owned by root but writable by other users. Fix it manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
          exit 0
        fi
        if ( repair_enter_relative "$rc_sun_rel" "$rc_real_sun" && repair_tree_contents "$rc_real_sun" ); then
          if repair_chown_path "$RT_OWNER" "$rc_sun_rel"; then
            printf 'x\n' >> "$RT_FIXED_FILE" || true
          else
            printf 'x\n' >> "$RT_FAILED_FILE" || true
            warn "could not give $rc_display_sun back to $TARGET_USER"
          fi
        fi
        exit 0
      )
    else
      if [ "$rc_cfg_uid" = 0 ]; then
        warn "not entering $rc_display_cfg: it is owned by root but writable by other users. Fix its contents manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
      fi
      if [ -L "$rc_sun_path" ]; then
        warn "skipping ownership repair for $rc_display_sun: it is a symlink."
      elif [ ! -e "$rc_sun_path" ]; then
        :
      elif [ ! -d "$rc_sun_path" ]; then
        warn "skipping ownership repair for $rc_display_sun: not a directory."
      else
        rc_sun_real=$(repair_realpath "$rc_sun_path")
        if [ "$rc_sun_real" != "$rc_real_sun" ]; then
          warn "skipping ownership repair for $rc_display_sun: resolves outside $rc_real_home."
        else
          rc_sun_mixed=0
          if [ "$(repair_path_uid "$rc_sun_path")" = 0 ]; then
            rc_sun_mixed=1
          fi
          rc_sun_has_root=0
          repair_tree_has_root_item "$rc_real_sun" || rc_sun_has_root=$?
          if [ "$rc_sun_has_root" = 0 ]; then
            rc_sun_mixed=1
          fi
          if [ "$rc_sun_mixed" = 1 ]; then
            if [ "$rc_cfg_uid" = 0 ]; then
              warn "not repairing $rc_display_sun under $rc_display_cfg because $rc_display_cfg is writable by other users. Fix it manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
            else
              warn "not repairing mixed ownership under $rc_display_sun: $rc_display_cfg is not owned by root but contains root-owned items. Fix it manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
            fi
          elif [ "$rc_sun_has_root" = 2 ]; then
            warn "could not inspect $rc_display_sun. Fix it manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $RT_OWNER_HINT -- {} +"
          fi
        fi
      fi
    fi

    # .config 本身最後才還給使用者；從家目錄用相對名稱，-h 不跟符號連結。
    if [ "$rc_cfg_uid" = 0 ]; then
      if [ -L "$rc_cfg_path" ] || [ ! -d "$rc_cfg_path" ]; then
        warn "not giving $rc_display_cfg back to $TARGET_USER: it changed during repair."
      elif [ "$(repair_realpath "$rc_cfg_path")" != "$rc_real_cfg" ]; then
        warn "skipping ownership repair for $rc_display_cfg: resolves outside $rc_real_home."
      elif repair_chown_path "$RT_OWNER" "$rc_cfg_path"; then
        info "$rc_display_cfg was owned by root (left by an earlier install run with sudo); gave it back to $TARGET_USER."
      else
        warn "could not give $rc_display_cfg back to $TARGET_USER. Fix it manually with: sudo chown -h $rc_owner_hint '$rc_display_cfg'"
      fi
    fi
    exit 0
  )

  rc_fixed=$(wc -l < "$RT_FIXED_FILE" | tr -d ' ')
  rc_failed=$(wc -l < "$RT_FAILED_FILE" | tr -d ' ')
  rm -f -- "$RT_FIXED_FILE" "$RT_FAILED_FILE" || true
  RT_FIXED_FILE=
  RT_FAILED_FILE=
  if [ "$rc_fixed" -gt 0 ]; then
    info "Repaired root-owned configuration under $rc_display_sun ($rc_fixed item(s) given back to $TARGET_USER)."
  fi
  if [ "$rc_failed" -gt 0 ]; then
    warn "could not repair $rc_failed root-owned item(s) under $rc_display_sun. Fix ownership manually with: sudo find '$rc_display_sun' ! -type l -user root -exec chown -h $rc_owner_hint -- {} +"
  fi
  return 0
}

# 舊版以 sudo 做使用者模式安裝時，全新的家目錄裡 ~/.local 與 ~/.local/opt 也會被建成 root 擁有
# （mkdir -p 由 root 執行）。現在目錄改由使用者自己建，這兩層不修就永遠建不出安裝根，移除再裝也一樣。
# 只在他自己 sudo 替自己裝時修（沒有跨過權限邊界）；只修這兩個目錄本身，由下而上，用父目錄裡的相對名稱 chown -h。
repair_home_parents() {
  if [ -z "$TARGET_HOME" ] || [ -z "$TARGET_USER" ]; then
    return 0
  fi
  rp_real_home=$(repair_realpath "$TARGET_HOME")
  if [ -z "$rp_real_home" ] || [ "$rp_real_home" = / ]; then
    warn "cannot resolve $TARGET_HOME; skipping home directory ownership repair."
    return 0
  fi
  rp_can_repair=0
  if [ "$HOME_AS_USER" = 1 ] && [ "$CROSS_USER" != 1 ]; then
    rp_can_repair=1
  fi
  rp_group=$(repair_user_group "$TARGET_USER")
  if [ "$rp_can_repair" = 1 ] && [ -z "$rp_group" ]; then
    warn "could not determine primary group for $TARGET_USER; skipping home directory ownership repair."
    return 0
  fi
  if [ "$rp_can_repair" = 1 ] && [ "$PREFIX_NEEDS_ROOT" != 1 ] \
    && [ "$PREFIX" = "$TARGET_HOME/.local/opt/viplestream-server" ]; then
    rp_owner=$TARGET_USER:$rp_group
    (
      if ! CDPATH= cd -P -- "$rp_real_home" 2>/dev/null; then
        warn "cannot enter $rp_real_home; skipping ownership repair for $TARGET_HOME/.local."
        exit 0
      fi
      if [ "$(pwd -P 2>/dev/null || true)" != "$rp_real_home" ]; then
        warn "skipping ownership repair for $TARGET_HOME/.local: cannot verify $rp_real_home."
        exit 0
      fi
      rp_local_display=$TARGET_HOME/.local
      rp_opt_display=$TARGET_HOME/.local/opt
      rp_local_path=./.local
      if [ -L "$rp_local_path" ]; then
        warn "skipping ownership repair for $rp_local_display: it is a symlink."
        exit 0
      fi
      if [ ! -e "$rp_local_path" ]; then
        exit 0
      fi
      if [ ! -d "$rp_local_path" ]; then
        warn "skipping ownership repair for $rp_local_display: not a directory."
        exit 0
      fi
      rp_local_real=$(repair_realpath "$rp_local_path")
      if [ "$rp_local_real" != "$rp_real_home/.local" ]; then
        warn "skipping ownership repair for $rp_local_display: resolves outside $rp_real_home."
        exit 0
      fi

      # 由下而上：先修 .local/opt（在 .local 裡用相對名稱）。
      (
        if ! CDPATH= cd -P -- ./.local 2>/dev/null; then
          warn "could not enter $rp_local_display; skipping ownership repair for $rp_opt_display."
          exit 0
        fi
        if [ "$(pwd -P 2>/dev/null || true)" != "$rp_real_home/.local" ]; then
          warn "skipping ownership repair for $rp_opt_display: cannot verify $rp_real_home/.local."
          exit 0
        fi
        rp_opt_path=./opt
        if [ -L "$rp_opt_path" ]; then
          warn "skipping ownership repair for $rp_opt_display: it is a symlink."
          exit 0
        fi
        if [ ! -e "$rp_opt_path" ]; then
          exit 0
        fi
        if [ ! -d "$rp_opt_path" ]; then
          warn "skipping ownership repair for $rp_opt_display: not a directory."
          exit 0
        fi
        rp_opt_real=$(repair_realpath "$rp_opt_path")
        if [ "$rp_opt_real" != "$rp_real_home/.local/opt" ]; then
          warn "skipping ownership repair for $rp_opt_display: resolves outside $rp_real_home."
          exit 0
        fi
        if [ "$(repair_path_uid "$rp_opt_path")" != 0 ]; then
          exit 0
        fi
        if repair_chown_path "$rp_owner" "$rp_opt_path"; then
          info "$rp_opt_display was owned by root (left by an earlier install run with sudo); gave it back to $TARGET_USER."
        else
          warn "could not give $rp_opt_display back to $TARGET_USER. Fix it manually with: sudo chown -h $rp_owner '$rp_opt_display'"
        fi
        exit 0
      ) || true

      # .local 本身最後才還給使用者。
      if [ -L "$rp_local_path" ] || [ ! -d "$rp_local_path" ]; then
        warn "not giving $rp_local_display back to $TARGET_USER: it changed during repair."
      elif [ "$(repair_realpath "$rp_local_path")" != "$rp_real_home/.local" ]; then
        warn "skipping ownership repair for $rp_local_display: resolves outside $rp_real_home."
      elif [ "$(repair_path_uid "$rp_local_path")" = 0 ]; then
        if repair_chown_path "$rp_owner" "$rp_local_path"; then
          info "$rp_local_display was owned by root (left by an earlier install run with sudo); gave it back to $TARGET_USER."
        else
          warn "could not give $rp_local_display back to $TARGET_USER. Fix it manually with: sudo chown -h $rp_owner '$rp_local_display'"
        fi
      fi
      exit 0
    )
  fi
  repair_config_dirs "$rp_real_home" "$rp_can_repair" "$rp_group"
  return 0
}

# dpkg 套件的檔案有沒有放在這次的安裝根裡
dpkg_owns_prefix() {
  [ -n "$PREFIX" ] || return 1
  dpkg-query -L "$PKG_NAME" 2>/dev/null | grep -qF -- "$PREFIX/"
}

# 使用者的服務現在是不是在跑
user_service_active() {
  if [ -z "$TARGET_USER" ] || ! command -v systemctl >/dev/null 2>&1; then
    return 1
  fi
  usa_uid=$(id -u "$TARGET_USER") || return 1
  [ -d "/run/user/$usa_uid" ] || return 1
  as_target_user env XDG_RUNTIME_DIR="/run/user/$usa_uid" systemctl --user is-active --quiet -- "$UNIT_NAME" 2>/dev/null
}

do_install() {
  # §REVIEW-1223 R9-L6：.deb 要等新檔案都放好、核對過才移除。以前一開始就移除，之後複製失敗（例如空間不足）時主機上
  # 就沒有 server 了。沒有權限移除的情況仍然在動任何檔案之前就停。
  # 套件的檔案本來就在同一個安裝根裡時維持先移除：晚一點移除會把剛放好的檔案一起刪掉。
  dpkg_later=0
  if [ "$FROM_PACKAGE" != 1 ] && dpkg_installed; then
    if ! can_root; then
      die "the dpkg package $PKG_NAME is installed, but root or sudo is required to remove it"
    fi
    if dpkg_owns_prefix; then
      migrate_dpkg
    else
      dpkg_later=1
    fi
  fi
  if [ -z "$PREFIX" ] || [ -z "$VERSION" ]; then
    die "install root or version is not set"
  fi
  assert_install_root || die "refusing to install: bad install root"
  if [ "$FROM_PACKAGE" = 1 ]; then
    info "Package mode: not copying files."
    verify_manifest "$SCRIPT_DIR" || die "manifest check failed"
    DEST=$SCRIPT_DIR
    repair_home_parents
  else
    DEST=$PREFIX/$VERSION
    repair_home_parents
    if ! place mkdir -p -- "$PREFIX"; then
      if [ "$PREFIX_NEEDS_ROOT" != 1 ]; then
        die "cannot create $PREFIX. If an earlier install was run with sudo, ~/.local or ~/.local/opt may be owned by root: run 'sudo ./install.sh --user' once from this account to repair them, or fix the ownership yourself."
      fi
      die "cannot create $PREFIX"
    fi
    if [ "$HOME_AS_USER" = 1 ] && [ "$PREFIX_NEEDS_ROOT" != 1 ] && ! as_home_owner test -w "$PREFIX"; then
      # 靜態審查 #30：舊版以 root 做使用者模式安裝時，這個目錄會留成 root 擁有。這裡不代為 chown -R
      # （那是 root 在他能動手腳的目錄裡遞迴改擁有者），請管理員自己移除後重跑。
      die "$TARGET_USER cannot write to $PREFIX (an earlier install run as root may have left it owned by root). Remove that directory as root ('sudo ./install.sh --user --uninstall' from that account does it), then run install.sh again."
    fi
    copy_payload
    if [ "$dpkg_later" = 1 ]; then
      migrate_dpkg
    fi
  fi
  switch_current
  if [ "$FROM_PACKAGE" != 1 ]; then
    install_cli_link || true
  fi
  apply_setcap || true
  install_udev || true
  install_unit || die "could not install the systemd user unit"
  if [ "$FROM_PACKAGE" != 1 ]; then
    install_desktop || warn "desktop file install failed"
  fi
  if [ -n "$BACKUP" ]; then
    safe_rm_install_path "$BACKUP" || warn "previous copy left at $BACKUP"
    BACKUP=
  fi
  SUCCESS=1
  info "VipleStream Server $VERSION installed at $DEST."
  info "current -> $VERSION"
  if user_service_active; then
    # §REVIEW-1223 R9-L7：服務還在跑舊版，start 沒有作用。不代為重啟：可能正在串流。
    info "The previous version is still running. Switch to $VERSION with: systemctl --user restart $UNIT_NAME"
    info "(this ends a stream that is in progress)"
  elif command -v systemctl >/dev/null 2>&1; then
    info "Start it with: systemctl --user start $UNIT_NAME"
  else
    info "systemd is not available. Run: $PREFIX/current/bin/viplestream-server"
  fi
}

# 把這次的命令組成一行，SteamOS 沒密碼時印出來讓使用者設完密碼再跑。
# 每個參數都用單引號包起來；參數裡的單引號寫成 '\'' 。
shell_quote_word() {
  sq_in=$1
  sq_out="'"
  while [ -n "$sq_in" ]; do
    case "$sq_in" in
      *\'*)
        sq_head=${sq_in%%\'*}
        sq_out="$sq_out$sq_head'\\''"
        sq_in=${sq_in#*\'}
        ;;
      *)
        sq_out="$sq_out$sq_in"
        sq_in=
        ;;
    esac
  done
  sq_out="$sq_out'"
  printf '%s' "$sq_out"
}

save_invocation() {
  SAVED_CMD=$(shell_quote_word "$1")
  shift
  for sq_arg in "$@"; do
    SAVED_CMD="$SAVED_CMD $(shell_quote_word "$sq_arg")"
  done
}

main() {
  save_invocation "$0" "$@"
  parse_args "$@"
  locate_script_dir
  load_os_release
  if usr_mount_readonly; then
    USR_READONLY=1
  else
    USR_READONLY=0
  fi
  if is_root; then
    HAVE_SUDO=0
  elif command -v sudo >/dev/null 2>&1; then
    HAVE_SUDO=1
  else
    HAVE_SUDO=0
  fi
  resolve_target_user
  decide_prefix
  if [ -n "${note_steamos_prefix:-}" ]; then
    info "SteamOS: using $PREFIX."
  fi

  if [ "$ACTION" = check ]; then
    # --check 不改任何東西。strict：有 FAIL 或 MISS 都是 exit 1。
    # install 只在 FAIL 時停下；MISS（例如沒有 setcap）會警告後繼續。
    run_checks || true
    if [ "$FAILS" -gt 0 ] || [ "$MISSES" -gt 0 ]; then
      exit 1
    fi
    exit 0
  fi

  if [ "$ACTION" = uninstall ]; then
    if ! readlink -f -- / >/dev/null 2>&1; then
      die "readlink -f is required"
    fi
    if do_uninstall; then
      SUCCESS=1
      exit 0
    fi
    exit 1
  fi

  run_checks || true
  if [ "$FAILS" -gt 0 ]; then
    exit 1
  fi
  do_install
}

if [ "${VIPLE_INSTALL_LIB_ONLY:-0}" != 1 ]; then
  main "$@"
fi
