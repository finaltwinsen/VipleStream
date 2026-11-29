#!/usr/bin/env bash
# VipleStream § LINUX-PORTABLE §4.2 — 可攜 server 產物的動態相依檢查。
#
# 有 file capability（setcap cap_sys_admin）時，glibc 會進入 AT_SECURE：
# RUNPATH／RPATH 裡的 $ORIGIN 與 LD_LIBRARY_PATH 都會被忽略。因此主程式不能
# 靠「lib/ + $ORIGIN」帶函式庫，只能靜態連結，或使用系統裡 ABI 穩定、且跟
# 驅動或常駐服務綁在一起的函式庫。
#
# 本腳本對「主程式」做三件事，任一失敗就 exit 1（用法或工具問題是 exit 2）：
#   1. readelf -d 的 NEEDED 必須落在允許清單（設計文件 §4.2「用系統的」那一列，
#      加上呼叫端點名的 libudev／libsystemd／libdbus）。libstdc++ 與 libgcc_s
#      不可出現（必須 -static-libstdc++ -static-libgcc）。
#   2. objdump -T 與 readelf --dyn-syms -W 看到的 GLIBC_x.y，最大值必須 ≤ 2.35。
#      超過就列出是哪些符號。
#   3. RUNPATH／RPATH 不可含 $ORIGIN，也不可含 /usr/local/lib（建置機的自建
#      curl 路徑；有 file capability 時 $ORIGIN 不會生效，/usr/local/lib 則
#      在別台機器上根本不存在）。
#
# 允許清單刻意比「還沒靜態連結的二進位」窄。托盤（libayatana／
# libappindicator）、libnotify、libgtk、libcap、libevdev、curl、openssl、
# boost、libicu 若還在 NEEDED，檢查就該失敗。NVIDIA cuda／nvenc 必須維持
# dlopen，所以 libcuda、libnvidia-* 也不在清單裡。
#
# GIO／GLib 不是托盤：portal 擷取與 RTKit（misc.cpp）直接呼叫 g_dbus，
# SONAME（libgio-2.0.so.0、libgobject-2.0.so.0、libglib-2.0.so.0）長期穩定，
# 而且跟使用者工作階段的 dbus／xdg-desktop-portal 綁在一起，所以放行。
# libmvec 是 glibc 的 libm 連結腳本用 GROUP 拉進來的，跟 libm 同一套基準。
#
# libX11／libxcb「家族」在這裡包含 X11 用戶端擴充函式庫（libXext、libXfixes、
# libXrandr、libXi、libXtst…）與 libxcb-*。libxkbcommon 不在內：它不是
# libX11／libxcb，若產物直接連結，要先決定是改 dlopen 還是把清單補上。
# libGLX、libGLdispatch 同樣不在內（只放行 libGL／libEGL／libOpenGL 本體）。
# glibc 家族放行 libc、libm、libmvec、libdl、libpthread、librt、ld-linux*。
# libresolv、libnss_*、libcrypt、libanl、libutil 不在清單裡。

set -euo pipefail

usage() {
  printf '%s\n' "usage: check-portable-deps.sh <path-to-viplestream-server>" >&2
}

if [[ $# -eq 1 && ( $1 == -h || $1 == --help ) ]]; then
  usage
  exit 0
fi
if [[ $# -ne 1 || -z ${1:-} ]]; then
  usage
  exit 2
fi

bin=$1
if [[ ! -e $bin ]]; then
  printf 'error: not found: %s\n' "$bin" >&2
  exit 2
fi
if [[ ! -f $bin ]]; then
  printf 'error: not a regular file: %s\n' "$bin" >&2
  exit 2
fi

for tool in readelf objdump awk grep sed; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    printf 'error: required tool not found: %s\n' "$tool" >&2
    exit 2
  fi
done

work=$(mktemp -d)
cleanup() {
  # mktemp -d 的目錄只會在 /tmp 或 /var/tmp。空字串、根目錄、其他路徑都不刪。
  case ${work:-} in
    /tmp/*|/var/tmp/*)
      if [[ -n $work && -d $work && ! -L $work ]]; then
        rm -rf -- "$work"
      fi
      ;;
  esac
}
trap cleanup EXIT

if ! readelf -h -- "$bin" >"$work/header" 2>"$work/header.err"; then
  printf 'error: readelf -h failed (not an ELF file?): %s\n' "$bin" >&2
  cat "$work/header.err" >&2 || true
  exit 2
fi
if ! readelf -d -- "$bin" >"$work/dyn" 2>"$work/dyn.err"; then
  printf 'error: readelf -d failed: %s\n' "$bin" >&2
  cat "$work/dyn.err" >&2 || true
  exit 2
fi
if ! readelf --dyn-syms -W -- "$bin" >"$work/dynsym" 2>"$work/dynsym.err"; then
  printf 'error: readelf --dyn-syms failed: %s\n' "$bin" >&2
  cat "$work/dynsym.err" >&2 || true
  exit 2
fi
if ! objdump -T -- "$bin" >"$work/objdump" 2>"$work/objdump.err"; then
  printf 'error: objdump -T failed: %s\n' "$bin" >&2
  cat "$work/objdump.err" >&2 || true
  exit 2
fi

fail=0
printf 'check-portable-deps: %s\n' "$bin"

# --- ELF 類別與架構（可攜包只出 x86-64）---
header=$(cat "$work/header")
if [[ $header == *ELF64* && $header == *X86-64* ]]; then
  printf 'OK   ELF: ELF64 x86-64\n'
else
  printf 'FAIL ELF: need ELF64 x86-64\n'
  fail=1
fi

# soname 是否在「用系統的」允許清單。比對的是 basename，不看路徑。
needed_ok() {
  local base=$1
  case $base in
    libc.so.*|libm.so.*|libmvec.so.*|libdl.so.*|libpthread.so.*|librt.so.*)
      return 0
      ;;
    ld-linux*.so.*)
      return 0
      ;;
    libdrm.so.*|libgbm.so.*)
      return 0
      ;;
    libEGL.so.*|libGL.so.*|libOpenGL.so.*)
      return 0
      ;;
    libva.so.*|libva-*.so.*)
      return 0
      ;;
    libvulkan.so.*)
      return 0
      ;;
    libX11.so.*|libX11-xcb.so.*|libXext.so.*|libXfixes.so.*|libXrender.so.*|libXrandr.so.*|libXi.so.*|libXcursor.so.*|libXtst.so.*|libXss.so.*|libXcomposite.so.*|libXdamage.so.*|libXinerama.so.*|libXxf86vm.so.*|libXau.so.*|libXdmcp.so.*)
      return 0
      ;;
    libxcb.so.*|libxcb-*.so.*)
      return 0
      ;;
    libwayland-*.so.*)
      return 0
      ;;
    libpulse.so.*|libpulse-*.so.*)
      return 0
      ;;
    libpipewire*.so.*)
      return 0
      ;;
    libudev.so.*|libsystemd.so.*|libdbus-1.so.*)
      return 0
      ;;
    # portal 與 RTKit。不含 libgtk、libnotify、libayatana。
    libgio-2.0.so.*|libgobject-2.0.so.*|libglib-2.0.so.*|libgmodule-2.0.so.*)
      return 0
      ;;
    *)
      return 1
      ;;
  esac
}

needed_count=0
libc_seen=0
while IFS= read -r soname; do
  [[ -n $soname ]] || continue
  needed_count=$((needed_count + 1))
  base=${soname##*/}
  if [[ $base == libc.so.* ]]; then
    libc_seen=1
  fi
  if needed_ok "$base"; then
    printf 'OK   NEEDED %s\n' "$base"
    continue
  fi
  fail=1
  case $base in
    libstdc++.so.*|libgcc_s.so.*)
      printf 'FAIL NEEDED %s must be linked statically (-static-libstdc++ -static-libgcc)\n' "$base"
      ;;
    *)
      printf 'FAIL NEEDED %s is not in the system allowlist\n' "$base"
      ;;
  esac
done < <(sed -n 's/.*Shared library: \[\([^]]*\)\].*/\1/p' "$work/dyn")

if [[ $needed_count -eq 0 ]]; then
  printf 'FAIL NEEDED: no DT_NEEDED entries (glibc must stay dynamically linked)\n'
  fail=1
elif [[ $libc_seen -ne 1 ]]; then
  printf 'FAIL NEEDED: libc.so.* is missing (glibc must be the system libc, not bundled)\n'
  fail=1
fi

# GLIBC_x.y[.z] 是否比 2.35 新。GLIBC_PRIVATE 另計，不算公開基準。
# 回傳 0 表示「太新」。
glibc_newer_than_235() {
  local raw=$1 rest maj min patch
  raw=${raw#GLIBC_}
  maj=${raw%%.*}
  rest=${raw#*.}
  if [[ $rest == "$raw" ]]; then
    return 1
  fi
  min=${rest%%.*}
  if [[ $rest == "$min" ]]; then
    patch=0
  else
    patch=${rest#*.}
    patch=${patch%%.*}
  fi
  if [[ ! $maj =~ ^[0-9]+$ || ! $min =~ ^[0-9]+$ || ! $patch =~ ^[0-9]+$ ]]; then
    return 1
  fi
  if (( maj > 2 )); then
    return 0
  fi
  if (( maj < 2 )); then
    return 1
  fi
  if (( min > 35 )); then
    return 0
  fi
  if (( min < 35 )); then
    return 1
  fi
  if (( patch > 0 )); then
    return 0
  fi
  return 1
}

# 兩個工具的符號版本聯集。版本不一定在最後一欄：readelf 有時在
# name@GLIBC_x.y 後面再印 (N)，objdump -T 則常把 GLIBC_x.y 跟符號拆開。
# 每個欄位都看，聯集後 sort -u。
awk '
  function emit(sym,    name, ver) {
    name = sym
    sub(/@@?GLIBC_.*/, "", name)
    ver = sym
    sub(/.*@/, "", ver)
    sub(/[^A-Za-z0-9._].*/, "", ver)
    if (name != "" && ver ~ /^GLIBC_/) print name, ver
  }
  {
    hit = 0
    for (i = 1; i <= NF; i++) {
      if ($i ~ /@GLIBC_/) {
        emit($i)
        hit = 1
      }
    }
    if (hit) next
    ver = ""
    for (i = 1; i <= NF; i++) {
      if ($i ~ /^GLIBC_[0-9]/ || $i == "GLIBC_PRIVATE") ver = $i
    }
    if (ver != "") print $NF, ver
  }
' "$work/dynsym" >"$work/syms"

awk '
  function emit(sym,    name, ver) {
    name = sym
    sub(/@@?GLIBC_.*/, "", name)
    ver = sym
    sub(/.*@/, "", ver)
    sub(/[^A-Za-z0-9._].*/, "", ver)
    if (name != "" && ver ~ /^GLIBC_/) print name, ver
  }
  {
    hit = 0
    for (i = 1; i <= NF; i++) {
      if ($i ~ /@GLIBC_/) {
        emit($i)
        hit = 1
      }
    }
    if (hit) next
    ver = ""
    for (i = 1; i <= NF; i++) {
      if ($i ~ /^GLIBC_[0-9]/ || $i == "GLIBC_PRIVATE") ver = $i
    }
    if (ver != "") print $NF, ver
  }
' "$work/objdump" >>"$work/syms"

sort -u "$work/syms" >"$work/syms.uniq"

if grep -F -q 'GLIBC_PRIVATE' "$work/syms.uniq"; then
  printf 'FAIL GLIBC_PRIVATE symbols are present (not a public glibc baseline):\n'
  grep -F 'GLIBC_PRIVATE' "$work/syms.uniq" | sed 's/^/  /'
  fail=1
fi

max_score=-1
max_label=
too_new=$work/too-new
: >"$too_new"
glibc_sym_count=0
while read -r name ver; do
  [[ -n ${name:-} && -n ${ver:-} ]] || continue
  [[ $ver == GLIBC_PRIVATE ]] && continue
  [[ $ver == GLIBC_* ]] || continue
  glibc_sym_count=$((glibc_sym_count + 1))
  num=${ver#GLIBC_}
  maj=${num%%.*}
  rest=${num#*.}
  min=${rest%%.*}
  if [[ $rest == "$min" ]]; then
    patch=0
  else
    patch=${rest#*.}
    patch=${patch%%.*}
  fi
  if [[ $maj =~ ^[0-9]+$ && $min =~ ^[0-9]+$ && $patch =~ ^[0-9]+$ ]]; then
    score=$((maj * 1000000 + min * 1000 + patch))
    if (( score > max_score )); then
      max_score=$score
      max_label=$num
    fi
  fi
  if glibc_newer_than_235 "$ver"; then
    printf '%s %s\n' "$name" "$ver" >>"$too_new"
  fi
done <"$work/syms.uniq"

if [[ $glibc_sym_count -eq 0 ]]; then
  printf 'FAIL GLIBC: no GLIBC_x.y symbol versions found\n'
  fail=1
elif [[ -s $too_new ]]; then
  printf 'FAIL GLIBC symbol version is newer than 2.35'
  if [[ -n $max_label ]]; then
    printf ' (maximum %s)' "$max_label"
  fi
  printf ':\n'
  sed 's/^/  /' "$too_new"
  fail=1
else
  printf 'OK   GLIBC: maximum symbol version %s (<= 2.35)\n' "${max_label:-unknown}"
fi

# $ORIGIN 在 AT_SECURE 下會被動態連結器忽略。${ORIGIN} 一併拒絕。
# /usr/local/lib 是建置機路徑，可攜產物不能依賴它。
rpath_bad=0
rpath_seen=0
while IFS= read -r line; do
  case $line in
    *'(RPATH)'*|*' (RUNPATH)'*|*\(RPATH\)*|*\(RUNPATH\)*)
      rpath_seen=1
      case $line in
        *'$ORIGIN'*|*'${ORIGIN}'*)
          printf 'FAIL RPATH/RUNPATH contains $ORIGIN (ignored when the file has capabilities): %s\n' "$line"
          rpath_bad=1
          fail=1
          ;;
      esac
      case $line in
        */usr/local/lib*)
          printf 'FAIL RPATH/RUNPATH contains /usr/local/lib (build-machine path): %s\n' "$line"
          rpath_bad=1
          fail=1
          ;;
      esac
      if [[ $rpath_bad -eq 0 ]]; then
        printf 'OK   RPATH/RUNPATH: %s\n' "$line"
      fi
      ;;
  esac
done <"$work/dyn"
if [[ $rpath_seen -eq 0 ]]; then
  printf 'OK   RPATH/RUNPATH: none\n'
fi

if [[ $fail -ne 0 ]]; then
  printf 'result: failed\n'
  exit 1
fi
printf 'result: ok\n'
exit 0
