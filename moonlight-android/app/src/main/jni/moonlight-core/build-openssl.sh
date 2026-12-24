#!/usr/bin/env bash
# 重建 Android app 靜態連結的 OpenSSL（openssl/<ABI>/lib{crypto,ssl}.a 與 openssl/include）。
#   build-openssl.sh <工作目錄> [平行數]
# 在 Linux 或 MSYS2 執行（要 perl、make、curl）；ANDROID_NDK_HOME 指到 NDK r30。
# 換版時改下面的版本與 SHA256，建完接著重建 picoquic/（picoquic/build_picoquic_android.sh），
# 並同步 docs/third_party/inventory.json 的 android-openssl。
set -euo pipefail

VER=3.5.10   # 長期支援版，支援到 2030-04-08
SHA=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
API=21       # 跟 picoquic 的預建程式庫同一個下限；app 自己的 minSdk 更高

[ $# -ge 1 ] || { echo "usage: build-openssl.sh <work dir> [jobs]" >&2; exit 2; }
OUT="$(cd "$(dirname "$0")" && pwd)/openssl"
mkdir -p "$1"; WORK="$(cd "$1" && pwd)"; JOBS=${2:-4}
NDK="$(cd "${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME to NDK r30}" && pwd)"
LLVM="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)"
export ANDROID_NDK_ROOT="$NDK" PATH="$LLVM:$PATH"
# Windows 版 clang 要看得懂的暫存目錄
if command -v cygpath >/dev/null 2>&1; then TMP=$(cygpath -m "$WORK"); export TMP TEMP="$TMP" TMPDIR="$TMP"; fi

cd "$WORK"
if ! echo "$SHA *openssl-$VER.tar.gz" | sha256sum -c --status 2>/dev/null; then
  curl -fsSL --retry 3 -o "openssl-$VER.tar.gz" "https://github.com/openssl/openssl/releases/download/openssl-$VER/openssl-$VER.tar.gz"
  echo "$SHA *openssl-$VER.tar.gz" | sha256sum -c --status || { echo "checksum mismatch" >&2; exit 1; }
fi

# app 只用 AES、雜湊、憑證與 QUIC 需要的 TLS 1.3 元件：設定檔、動態模組、命令列與老舊演算法都不要
OPTS="no-shared no-module no-autoload-config no-apps no-tests no-docs no-stdio no-ui-console no-engine
  no-ssl3 no-dtls no-quic no-ct no-cmp no-cms no-ts no-srp no-legacy
  no-camellia no-idea no-seed no-rc2 no-rc4 no-md4 no-mdc2 no-whirlpool no-bf no-cast no-aria no-sm2 no-sm3 no-sm4"

build() {  # <ABI> <OpenSSL target>
  local d="$WORK/$1"
  echo "== $1"
  rm -rf "$d"; mkdir "$d"; tar -xzf "openssl-$VER.tar.gz" -C "$d" --strip-components=1
  ( cd "$d" &&
    perl Configure "$2" $OPTS -D__ANDROID_API__=$API --prefix=/viplestream --openssldir=/viplestream/ssl &&
    make -j"$JOBS" build_libs ) > "$WORK/$1.log" 2>&1 || { tail -30 "$WORK/$1.log" >&2; exit 1; }
  llvm-ranlib "$d/libcrypto.a" 2>/dev/null || true
}
build arm64-v8a android-arm64
build armeabi-v7a android-arm

for abi in arm64-v8a armeabi-v7a; do
  mkdir -p "$OUT/$abi"; cp "$WORK/$abi/libcrypto.a" "$WORK/$abi/libssl.a" "$OUT/$abi/"
done
rm -rf "$OUT/include/openssl"; mkdir -p "$OUT/include"
cp -r "$WORK/arm64-v8a/include/openssl" "$OUT/include/"; rm -f "$OUT"/include/openssl/*.in
# configuration.h 依字長不同，其他標頭兩個 ABI 必須一樣
for f in "$OUT"/include/openssl/*.h; do
  n=$(basename "$f")
  [ "$n" = configuration.h ] || cmp -s "$f" "$WORK/armeabi-v7a/include/openssl/$n" || { echo "header differs between ABIs: $n" >&2; exit 1; }
done
cp "$WORK/arm64-v8a/include/openssl/configuration.h" "$OUT/include/openssl/configuration_64.h"
cp "$WORK/armeabi-v7a/include/openssl/configuration.h" "$OUT/include/openssl/configuration_32.h"
cat > "$OUT/include/openssl/configuration.h" <<'H'
/* Written by build-openssl.sh: the generated configuration differs between 64-bit and 32-bit ABIs. */
#if defined(__LP64__)
#include <openssl/configuration_64.h>
#else
#include <openssl/configuration_32.h>
#endif
H
ls -l "$OUT"/*/*.a
