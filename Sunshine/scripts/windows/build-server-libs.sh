#!/bin/bash
# 從官方原始碼編 Windows 主機靜態連結的三個程式庫：OpenSSL、curl、miniupnpc。
# 以前直接用 MSYS2 滾動更新的套件：沒有固定版本，也說不出某一版 release 用了哪個。主機以 SYSTEM 執行又對外，要說得出來。
#   bash build-server-libs.sh <安裝目錄> <工作目錄> [平行數]
# 在 MSYS2 UCRT64 執行（gcc、cmake、ninja、perl、make、curl、git）。版本與這支腳本都沒變時直接略過。
# 換版時改下面的版本與 SHA256（GitHub release 的 asset digest），並同步 docs/third_party/inventory.json。
set -euo pipefail

# 3.5 是長期支援版（到 2030-04-08）；3.6 在 2026-11-01 停止安全修正
OPENSSL_VER=3.5.10
OPENSSL_SHA=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
CURL_VER=8.24.0
CURL_SHA=fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
MINIUPNPC_TAG=miniupnpc_2_3_5
MINIUPNPC_COMMIT=e1db7c47295d38b2b416c892779dae9afa434016

OSSL_DIR="C:/Program Files/VipleStream-Server/ssl"

[ $# -ge 2 ] || { echo "usage: build-server-libs.sh <prefix> <work dir> [jobs]" >&2; exit 2; }
SELF=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
mkdir -p "$1" "$2"
PREFIX=$(cd "$1" && pwd); WORK=$(cd "$2" && pwd); JOBS=${3:-6}
export MSYSTEM=UCRT64 PATH=/ucrt64/bin:/usr/bin TMP=/tmp TEMP=/tmp TMPDIR=/tmp

STAMP="$(sha256sum "$SELF" | cut -d' ' -f1) $(gcc -dumpfullversion)"
if [ "$(cat "$PREFIX/.viple-stamp" 2>/dev/null || true)" = "$STAMP" ]; then
  echo "[server-libs] up to date: OpenSSL $OPENSSL_VER, curl $CURL_VER, $MINIUPNPC_TAG"
  exit 0
fi
rm -rf "$PREFIX"; mkdir -p "$PREFIX"

fetch() {  # <網址> <檔名> <sha256>
  if ! echo "$3 *$WORK/$2" | sha256sum -c --status 2>/dev/null; then
    curl -fsSL --retry 3 ${VIPLE_DL_RATE:+--limit-rate "$VIPLE_DL_RATE"} -o "$WORK/$2" "$1"
    echo "$3 *$WORK/$2" | sha256sum -c --status || { echo "[server-libs] checksum mismatch: $2" >&2; rm -f "$WORK/$2"; exit 1; }
  fi
}

echo "[server-libs] OpenSSL $OPENSSL_VER"
fetch "https://github.com/openssl/openssl/releases/download/openssl-$OPENSSL_VER/openssl-$OPENSSL_VER.tar.gz" "openssl-$OPENSSL_VER.tar.gz" "$OPENSSL_SHA"
rm -rf "$WORK/openssl-$OPENSSL_VER"; tar -xzf "$WORK/openssl-$OPENSSL_VER.tar.gz" -C "$WORK"
# 接 || 的子殼裡 set -e 不生效，所以每一步都用 && 串起來
( cd "$WORK/openssl-$OPENSSL_VER" &&
  # 設定檔、engine 與模組的目錄會寫死進程式庫。全部指到主機的安裝目錄（一般使用者不能寫），不可以是建置機的路徑；
  # 也關掉自動載入設定檔與動態模組。所以不用 make install，下面自己複製
  perl Configure mingw64 --prefix="$OSSL_DIR" --libdir=lib --openssldir="$OSSL_DIR" \
    no-shared no-module no-autoload-config no-apps no-tests no-docs enable-ec_nistp_64_gcc_128 &&
  make -j"$JOBS" build_libs &&
  mkdir -p "$PREFIX/lib/pkgconfig" "$PREFIX/include" &&
  cp -p libssl.a libcrypto.a "$PREFIX/lib/" &&
  cp -rp include/openssl "$PREFIX/include/" && rm -f "$PREFIX"/include/openssl/*.in ) > "$WORK/openssl.log" 2>&1 || { tail -30 "$WORK/openssl.log" >&2; exit 1; }

cat > "$PREFIX/lib/pkgconfig/openssl.pc" <<EOF
prefix=$(cygpath -m "$PREFIX")
Name: OpenSSL
Description: OpenSSL (static, built by build-server-libs.sh)
Version: $OPENSSL_VER
Libs: -L\${prefix}/lib -lssl -lcrypto -lws2_32 -lgdi32 -lcrypt32
Cflags: -I\${prefix}/include
EOF
if grep -aqF "$(cygpath -m "$PREFIX")" "$PREFIX/lib/libcrypto.a" || grep -aqF "$PREFIX" "$PREFIX/lib/libcrypto.a"; then
  echo "[server-libs] build path is baked into libcrypto.a" >&2; exit 1
fi

echo "[server-libs] curl $CURL_VER"
fetch "https://github.com/curl/curl/releases/download/curl-${CURL_VER//./_}/curl-$CURL_VER.tar.xz" "curl-$CURL_VER.tar.xz" "$CURL_SHA"
rm -rf "$WORK/curl-$CURL_VER" "$WORK/curl-build"; tar -xJf "$WORK/curl-$CURL_VER.tar.xz" -C "$WORK"
# 主機只用 HTTP／HTTPS（憑證用 Windows 的存放區，見 CURLSSLOPT_NATIVE_CA）；其他協定與壓縮都不編進來。
# curl 8.24 沒有 HTTP_ONLY 總開關，要逐項關；下面會核對結果，換版多了新協定就會停下來
CURL_OFF=(); for x in DICT FILE FTP GOPHER IMAP IPFS LDAP LDAPS MQTT POP3 RTSP SMTP TELNET TFTP WEBSOCKETS; do CURL_OFF+=("-DCURL_DISABLE_$x=ON"); done
( cmake -S "$WORK/curl-$CURL_VER" -B "$WORK/curl-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF \
    -DENABLE_CURL_MANUAL=OFF "${CURL_OFF[@]}" -DCURL_USE_OPENSSL=ON -DOPENSSL_ROOT_DIR="$PREFIX" -DOPENSSL_USE_STATIC_LIBS=ON \
    -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF -DUSE_LIBIDN2=OFF -DCURL_USE_LIBPSL=OFF \
    -DCURL_USE_LIBSSH2=OFF -DCURL_CA_BUNDLE=none -DCURL_CA_PATH=none &&
  cmake --build "$WORK/curl-build" --parallel "$JOBS" --target install ) > "$WORK/curl.log" 2>&1 || { tail -30 "$WORK/curl.log" >&2; exit 1; }

CURL_PROTO=$(sed -n 's/^-- Protocols: *//p' "$WORK/curl.log" | tr -d '\r')
[ "$CURL_PROTO" = "http https" ] || { echo "[server-libs] unexpected curl protocols: $CURL_PROTO" >&2; exit 1; }

echo "[server-libs] $MINIUPNPC_TAG"
if [ "$(git -C "$WORK/miniupnp" rev-parse HEAD 2>/dev/null || true)" != "$MINIUPNPC_COMMIT" ]; then
  rm -rf "$WORK/miniupnp"; git init -q "$WORK/miniupnp"
  git -C "$WORK/miniupnp" fetch -q --depth 1 https://github.com/miniupnp/miniupnp.git "$MINIUPNPC_COMMIT"
  git -C "$WORK/miniupnp" -c core.autocrlf=false checkout -q FETCH_HEAD
fi
rm -rf "$WORK/miniupnpc-build"
( cmake -S "$WORK/miniupnp/miniupnpc" -B "$WORK/miniupnpc-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DUPNPC_BUILD_STATIC=ON -DUPNPC_BUILD_SHARED=OFF -DUPNPC_BUILD_TESTS=OFF -DUPNPC_BUILD_SAMPLE=OFF &&
  cmake --build "$WORK/miniupnpc-build" --parallel "$JOBS" --target install ) > "$WORK/miniupnpc.log" 2>&1 || { tail -30 "$WORK/miniupnpc.log" >&2; exit 1; }

for f in lib/libssl.a lib/libcrypto.a lib/libcurl.a lib/libminiupnpc.a lib/pkgconfig/libcurl.pc lib/pkgconfig/miniupnpc.pc include/openssl/ssl.h; do
  [ -f "$PREFIX/$f" ] || { echo "[server-libs] missing $f" >&2; exit 1; }
done
echo "$STAMP" > "$PREFIX/.viple-stamp"
echo "[server-libs] done: $PREFIX"
