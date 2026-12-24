#!/usr/bin/env bash
# VipleStream §Q: Cross-compile picoquic + picotls for Android NDK.
#
# Produces prebuilt static libraries (.a) for arm64-v8a and armeabi-v7a
# that Android.mk picks up as PREBUILT_STATIC_LIBRARY modules.
#
# Prerequisites:
#   - Android NDK r30 installed (ANDROID_NDK_HOME set or detected)
#   - CMake 3.20+ on PATH, plus Ninja or make (set CMAKE_GENERATOR=Ninja on Windows)
#   - pkg-config (picotls looks for it; set PKG_CONFIG to its path if it is not on PATH)
#   - The matching ../openssl prebuilt (../build-openssl.sh)
#   - Git (to clone picotls)
#   - Internet access (first run clones picotls)
#
# Usage:
#   cd moonlight-android/app/src/main/jni/moonlight-core/picoquic
#   bash build_picoquic_android.sh
#
# After success: arm64-v8a/ and armeabi-v7a/ contain .a files,
# include/ has headers.  Commit these prebuilt files.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
# picoquic/ → moonlight-core → jni → main → src → app → moonlight-android → repo 根目錄（七層）
PICOQUIC_SRC="${SCRIPT_DIR}/../../../../../../../Sunshine/third-party/picoquic"
PICOTLS_SRC="${SCRIPT_DIR}/picotls-src"
BUILD_ROOT="${SCRIPT_DIR}/build-tmp"
OUTPUT_DIR="${SCRIPT_DIR}"

# ── Detect NDK ───────────────────────────────────────────────
if [ -z "${ANDROID_NDK_HOME:-}" ]; then
    # Try common locations
    for candidate in \
        "$HOME/Android/Sdk/ndk/30.0.14904198" \
        "$HOME/Library/Android/sdk/ndk/30.0.14904198" \
        "/opt/android-ndk" \
        "${ANDROID_SDK_ROOT:-/nonexistent}/ndk/30.0.14904198"; do
        if [ -d "$candidate" ]; then
            ANDROID_NDK_HOME="$candidate"
            break
        fi
    done
fi

if [ -z "${ANDROID_NDK_HOME:-}" ] || [ ! -d "$ANDROID_NDK_HOME" ]; then
    echo "ERROR: ANDROID_NDK_HOME not set or not found."
    echo "Set ANDROID_NDK_HOME to your NDK r30 installation path."
    exit 1
fi
echo "Using NDK: $ANDROID_NDK_HOME"

TOOLCHAIN="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake"
if [ ! -f "$TOOLCHAIN" ]; then
    echo "ERROR: CMake toolchain not found at $TOOLCHAIN"
    exit 1
fi

# ── Clone picotls if needed ──────────────────────────────────
# 用 picoquic 自己固定的那個 commit，跟其他平台同一份；以前抓的是當天的最新版
PICOTLS_PIN=$(sed -n 's/^set(PICOQUIC_FETCH_PTLS_DEFAULT_TAG "\([0-9a-f]*\)")/\1/p' "$PICOQUIC_SRC/CMakeLists.txt")
[ "${#PICOTLS_PIN}" = 40 ] || { echo "ERROR: picotls commit not found in picoquic's CMakeLists.txt"; exit 1; }
if [ "$(git -C "$PICOTLS_SRC" rev-parse HEAD 2>/dev/null || true)" != "$PICOTLS_PIN" ]; then
    echo "Fetching picotls $PICOTLS_PIN..."
    rm -rf "$PICOTLS_SRC"
    git init -q "$PICOTLS_SRC"
    git -C "$PICOTLS_SRC" fetch -q --depth 1 https://github.com/h2o/picotls.git "$PICOTLS_PIN"
    git -C "$PICOTLS_SRC" -c core.autocrlf=false checkout -q FETCH_HEAD
    git -C "$PICOTLS_SRC" submodule update -q --init --depth 1 deps/micro-ecc deps/cifra deps/picotest
fi

# ── Verify picoquic source ───────────────────────────────────
if [ ! -f "$PICOQUIC_SRC/CMakeLists.txt" ]; then
    echo "ERROR: picoquic source not found at $PICOQUIC_SRC"
    echo "Ensure Sunshine/third-party/picoquic submodule is checked out."
    exit 1
fi

# ── OpenSSL headers from the Android prebuilt ────────────────
OPENSSL_INCLUDE="${SCRIPT_DIR}/../openssl/include"
if [ ! -f "$OPENSSL_INCLUDE/openssl/ssl.h" ]; then
    echo "ERROR: OpenSSL headers not found at $OPENSSL_INCLUDE"
    exit 1
fi

# ── Build function ───────────────────────────────────────────
# 2026-12-18：程式庫裡的除錯資訊與 __FILE__ 不要帶建置機的絕對路徑（repo 位置、NDK 安裝位置含使用者名稱）
REPO_ROOT_NATIVE="$(cd "${SCRIPT_DIR}/../../../../../../.." && (pwd -W 2>/dev/null || pwd))"
NDK_NATIVE="$(cd "$ANDROID_NDK_HOME" && (pwd -W 2>/dev/null || pwd))"
PREFIX_MAP_FLAGS="-ffile-prefix-map=${REPO_ROOT_NATIVE}=. -ffile-prefix-map=${NDK_NATIVE}=ndk"

build_abi() {
    local ABI=$1
    local API=$2
    local BUILD_DIR="${BUILD_ROOT}/${ABI}"

    echo "═══ Building for $ABI (API $API) ═══"
    rm -rf "$BUILD_DIR"
    mkdir -p "$BUILD_DIR"

    # Build picotls first
    echo "  Building picotls..."
    cmake -S "$PICOTLS_SRC" -B "$BUILD_DIR/picotls" \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
        -DCMAKE_C_FLAGS="$PREFIX_MAP_FLAGS" \
        -DANDROID_ABI="$ABI" \
        -DANDROID_PLATFORM="android-$API" \
        -DCMAKE_BUILD_TYPE=Release \
        -DOPENSSL_ROOT_DIR="$OPENSSL_INCLUDE/.." \
        -DOPENSSL_INCLUDE_DIR="$OPENSSL_INCLUDE" \
        -DOPENSSL_CRYPTO_LIBRARY="$OPENSSL_INCLUDE/../$ABI/libcrypto.a" \
        -DOPENSSL_SSL_LIBRARY="$OPENSSL_INCLUDE/../$ABI/libssl.a" \
        -DWITH_AEGIS=OFF \
        -DWITH_BROTLI=OFF \
        -DWITH_FUSION=OFF \
        -DWITH_MBEDTLS=OFF \
        -DBUILD_TESTING=OFF \
        2>&1 | tail -5

    # 只建程式庫：picotls 的 cli／測試程式用到 Android 版 OpenSSL 沒有的 PEM 函式，會讓整個建置失敗
    cmake --build "$BUILD_DIR/picotls" --target picotls-core picotls-openssl picotls-minicrypto --parallel 2>&1 | tail -3

    # Build picoquic
    # NDK 的 toolchain 把 find_library／find_path 限制在 sysroot 裡，FindPTLS 找不到剛建好的 picotls：直接給路徑
    echo "  Building picoquic..."
    cmake -S "$PICOQUIC_SRC" -B "$BUILD_DIR/picoquic" \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
        -DCMAKE_C_FLAGS="$PREFIX_MAP_FLAGS" \
        -DANDROID_ABI="$ABI" \
        -DANDROID_PLATFORM="android-$API" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH="$BUILD_DIR/picotls" \
        -DPTLS_INCLUDE_DIRS="$PICOTLS_SRC/include" \
        -DPTLS_LIBRARIES="$BUILD_DIR/picotls" \
        -DPTLS_INCLUDE_DIR="$PICOTLS_SRC/include" \
        -DPTLS_CORE_LIBRARY="$(find "$BUILD_DIR/picotls" -name libpicotls-core.a | head -1)" \
        -DPTLS_OPENSSL_LIBRARY="$(find "$BUILD_DIR/picotls" -name libpicotls-openssl.a | head -1)" \
        -DPTLS_MINICRYPTO_LIBRARY="$(find "$BUILD_DIR/picotls" -name libpicotls-minicrypto.a | head -1)" \
        -DOPENSSL_ROOT_DIR="$OPENSSL_INCLUDE/.." \
        -DOPENSSL_INCLUDE_DIR="$OPENSSL_INCLUDE" \
        -DOPENSSL_CRYPTO_LIBRARY="$OPENSSL_INCLUDE/../$ABI/libcrypto.a" \
        -DOPENSSL_SSL_LIBRARY="$OPENSSL_INCLUDE/../$ABI/libssl.a" \
        -DPICOQUIC_FETCH_PTLS=OFF \
        -DWITH_OPENSSL=ON \
        -DWITH_AEGIS=OFF \
        -DBUILD_TESTING=OFF \
        2>&1 | tail -5

    cmake --build "$BUILD_DIR/picoquic" --target picoquic-core --parallel 2>&1 | tail -3

    # Copy artifacts
    echo "  Copying artifacts for $ABI..."
    local OUT="${OUTPUT_DIR}/${ABI}"
    mkdir -p "$OUT"

    # picoquic-core
    find "$BUILD_DIR/picoquic" -name "libpicoquic-core.a" | head -1 | while read f; do
        cp "$f" "$OUT/"
        echo "    → libpicoquic-core.a"
    done

    # picotls libraries
    for lib in picotls-openssl picotls-core picotls-minicrypto; do
        find "$BUILD_DIR/picotls" -name "lib${lib}.a" | head -1 | while read f; do
            cp "$f" "$OUT/"
            echo "    → lib${lib}.a"
        done
    done

    echo "  Done: $ABI"
}

# ── Build both ABIs ──────────────────────────────────────────
build_abi "arm64-v8a"   21
build_abi "armeabi-v7a"  21

# ── Headers ──────────────────────────────────────────────────
# include/ 的標頭一定要跟 .a 同一份原始碼：QuicTransport.c 直接讀 picoquic_cnx_t 的欄位（picoquic_internal.h），
# 結構對不上會讀到錯的位置。只更新 include/ 裡原本就有、而 picoquic 原始碼也有的那幾個檔。
for h in "${OUTPUT_DIR}/include/"*.h; do
    n=$(basename "$h")
    if [ -f "$PICOQUIC_SRC/picoquic/$n" ]; then
        cp "$PICOQUIC_SRC/picoquic/$n" "$h"
        echo "    → include/$n"
    fi
done
# 上游新增、被這些標頭引用的檔也要帶進來，不然 ndk-build 找不到
while :; do
    added=0
    for n in $(sed -n 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*"\([A-Za-z0-9_]*\.h\)".*/\1/p' "${OUTPUT_DIR}/include/"*.h | sort -u); do
        if [ ! -f "${OUTPUT_DIR}/include/$n" ] && [ -f "$PICOQUIC_SRC/picoquic/$n" ]; then
            cp "$PICOQUIC_SRC/picoquic/$n" "${OUTPUT_DIR}/include/$n"
            echo "    → include/$n (new)"
            added=1
        fi
    done
    [ "$added" = 1 ] || break
done
# picotls 的標頭也一樣要跟上
while IFS= read -r h; do
    n=${h#"${OUTPUT_DIR}/include/"}
    if [ -f "$PICOTLS_SRC/include/$n" ]; then
        cp "$PICOTLS_SRC/include/$n" "$h"
        echo "    → include/$n"
    fi
done < <(find "${OUTPUT_DIR}/include" -name '*.h' \( -path '*/picotls/*' -o -name 'picotls.h' \))

# ── Verify ───────────────────────────────────────────────────
echo ""
echo "═══ Build complete ═══"
for abi in arm64-v8a armeabi-v7a; do
    echo "  $abi:"
    for lib in libpicoquic-core.a libpicotls-openssl.a libpicotls-core.a libpicotls-minicrypto.a; do
        if [ -f "${OUTPUT_DIR}/${abi}/${lib}" ]; then
            size=$(du -h "${OUTPUT_DIR}/${abi}/${lib}" | cut -f1)
            echo "    ✓ $lib ($size)"
        else
            echo "    ✗ $lib MISSING"
        fi
    done
done

# ── Cleanup ──────────────────────────────────────────────────
echo ""
echo "Cleaning up build temp..."
rm -rf "$BUILD_ROOT"
echo "Done. Prebuilt libraries are ready for ndk-build."
