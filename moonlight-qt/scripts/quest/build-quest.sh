#!/usr/bin/env bash
# ==============================================================================
# VipleStream Quest 3 (Android arm64-v8a) 建置腳本（P0）
#
# 環境需求（Windows Git Bash）：
#   - Qt 6.10.3: C:/Qt/6.10.3/android_arm64_v8a 與 C:/Qt/6.10.3/mingw_64
#   - JDK 21:    C:/Program Files/Java/jdk-21（可用 JAVA_HOME 覆寫）
#   - Android SDK: %LOCALAPPDATA%/Android/Sdk（可用 ANDROID_SDK_ROOT 覆寫）
#   - Android NDK: 27.2.12479018（可用 ANDROID_NDK_ROOT 覆寫）
#   - 相依套件:   temp/quest_port/deps/install/arm64-v8a（可用 QUEST_DEPS_PREFIX 覆寫）
#   - OpenXR loader: 從本機 Gradle 快取取得 openxr_loader_for_android-1.1.36 prefab
#
# 用法：
#   bash moonlight-qt/scripts/quest/build-quest.sh [--clean] [--no-openxr] [--vr-manifest|--2d-manifest]
#   （OpenXR 預設開啟；換開關時要加 --clean，否則新舊目的檔混在一起會連結失敗）
#
# 輸出：
#   - 建置目錄：temp/quest_port/p0_app/build/（不污染 moonlight-qt 原始碼目錄）
#   - APK 輸出：temp/quest_port/p0_app/out/VipleStream-Quest-debug.apk
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
REPO_WIN="$(cygpath -m "$REPO_ROOT")"
QT_PRO_WIN="${REPO_WIN}/moonlight-qt/moonlight-qt.pro"

P0_DIR="$REPO_ROOT/temp/quest_port/p0_app"
BUILD_DIR="$P0_DIR/build"
OUT_DIR="$P0_DIR/out"
BUILD_WIN="$(cygpath -m "$BUILD_DIR")"
OUT_WIN="$(cygpath -m "$OUT_DIR")"
LOG_FILE="$P0_DIR/build.log"

CLEAN_BUILD=0
ENABLE_OPENXR=1  # Quest 版是 VR app，預設開；--no-openxr 只給偵錯平面主畫面用
VR_MANIFEST=""
for arg in "$@"; do
    case "$arg" in
        --clean)       CLEAN_BUILD=1 ;;
        --openxr)      ENABLE_OPENXR=1 ;;
        --no-openxr)   ENABLE_OPENXR=0 ;;
        --vr-manifest) VR_MANIFEST=1 ;;
        --2d-manifest) VR_MANIFEST=0 ;;
        -h|--help)
            sed -n '2,22p' "$0"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

if [ "$CLEAN_BUILD" -eq 1 ]; then
    rm -rf "$BUILD_DIR"
fi

mkdir -p "$BUILD_DIR" "$OUT_DIR"
exec > >(tee "$LOG_FILE") 2>&1

echo "=== [build-quest.sh] Configuring environment ==="
export JAVA_HOME="${JAVA_HOME:-C:/Program Files/Java/jdk-21}"
export ANDROID_SDK_ROOT="${ANDROID_SDK_ROOT:-$(cygpath -m "${LOCALAPPDATA}/Android/Sdk")}"
export ANDROID_NDK_ROOT="${ANDROID_NDK_ROOT:-${ANDROID_SDK_ROOT}/ndk/27.2.12479018}"
export ANDROID_NDK_HOST="${ANDROID_NDK_HOST:-windows-x86_64}"
export ANDROID_NDK_PLATFORM="${ANDROID_NDK_PLATFORM:-android-29}"
export ANDROID_API_VERSION="${ANDROID_API_VERSION:-android-36}"
export ANDROID_BUILD_TOOLS_REVISION="${ANDROID_BUILD_TOOLS_REVISION:-36.0.0}"

QT_ANDROID_DIR="${QT_ANDROID_DIR:-C:/Qt/6.10.3/android_arm64_v8a}"
QT_HOST_DIR="${QT_HOST_DIR:-C:/Qt/6.10.3/mingw_64}"
MAKE_EXE="${ANDROID_NDK_ROOT}/prebuilt/windows-x86_64/bin/make.exe"
QMAKE_EXE="${QT_HOST_DIR}/bin/qmake6.exe"
QMAKE_CONF="${QT_ANDROID_DIR}/bin/target_qt.conf"
ANDROIDDEPLOYQT_EXE="${QT_HOST_DIR}/bin/androiddeployqt.exe"

QUEST_DEPS_PREFIX="${QUEST_DEPS_PREFIX:-${REPO_WIN}/temp/quest_port/deps/install/arm64-v8a}"

for tool in "$QMAKE_EXE" "$QMAKE_CONF" "$MAKE_EXE" "$ANDROIDDEPLOYQT_EXE"; do
    if [ ! -f "$tool" ]; then
        echo "[ERROR] Missing required tool/file: $tool"
        exit 1
    fi
done
if [ ! -d "$(cygpath -u "$QUEST_DEPS_PREFIX")" ]; then
    echo "[ERROR] Missing Quest deps prefix: $QUEST_DEPS_PREFIX"
    exit 1
fi

export PATH="$(cygpath -u "$JAVA_HOME")/bin:$(cygpath -u "$QT_HOST_DIR")/bin:$(cygpath -u "$ANDROID_NDK_ROOT")/prebuilt/windows-x86_64/bin:${PATH}"

# 從 version.txt 計算 Android versionCode（major*10000 + minor*1000 + patch）
VERSION_TXT="$REPO_ROOT/moonlight-qt/app/version.txt"
VERSION_STR="$(tr -d '\r\n' < "$VERSION_TXT")"
IFS='.' read -r V_MAJ V_MIN V_PAT <<< "$VERSION_STR"
ANDROID_VER_CODE=$(( V_MAJ * 10000 + V_MIN * 1000 + V_PAT ))
echo "Version: $VERSION_STR (versionCode=$ANDROID_VER_CODE)"

# 準備 OpenXR loader 與標頭（優先從本機 Gradle 快取取得 Khronos 1.1.36 prefab）
OPENXR_STAGE="$BUILD_DIR/openxr"
mkdir -p "$OPENXR_STAGE/include" "$OPENXR_STAGE/lib"

GRADLE_CACHE_UNIX="$(cygpath -u "$USERPROFILE")/.gradle/caches"
PREFAB_DIR=""
if [ -d "$GRADLE_CACHE_UNIX" ]; then
    PREFAB_DIR="$(find "$GRADLE_CACHE_UNIX" -type d -name "openxr_loader_for_android-1.1.36" 2>/dev/null | head -n 1 || true)"
fi

if [ -n "$PREFAB_DIR" ] && [ -f "$PREFAB_DIR/prefab/modules/openxr_loader/libs/android.arm64-v8a/libopenxr_loader.so" ]; then
    echo "=== [build-quest.sh] Using OpenXR prefab from Gradle cache: $PREFAB_DIR ==="
    rm -rf "$OPENXR_STAGE/include/openxr"
    cp -r "$PREFAB_DIR/prefab/modules/headers/include/openxr" "$OPENXR_STAGE/include/"
    cp -f "$PREFAB_DIR/prefab/modules/openxr_loader/libs/android.arm64-v8a/libopenxr_loader.so" "$OPENXR_STAGE/lib/"
elif [ ! -f "$OPENXR_STAGE/lib/libopenxr_loader.so" ] || [ ! -f "$OPENXR_STAGE/include/openxr/openxr.h" ]; then
    SPIKE_OPENXR="$REPO_ROOT/temp/quest_port/spike/build/openxr"
    if [ -f "$SPIKE_OPENXR/lib/libopenxr_loader.so" ] && [ -f "$SPIKE_OPENXR/include/openxr/openxr.h" ]; then
        echo "=== [build-quest.sh] Using OpenXR staged from spike ==="
        rm -rf "$OPENXR_STAGE/include/openxr"
        cp -r "$SPIKE_OPENXR/include/openxr" "$OPENXR_STAGE/include/"
        cp -f "$SPIKE_OPENXR/lib/libopenxr_loader.so" "$OPENXR_STAGE/lib/"
    else
        echo "[ERROR] Cannot find Khronos OpenXR loader/headers in Gradle cache or spike"
        exit 1
    fi
fi

cd "$BUILD_DIR"

QMAKE_ARGS=(
    "-qtconf" "$QMAKE_CONF"
    "$QT_PRO_WIN"
    "CONFIG+=debug"
    "QUEST_DEPS_PREFIX=${QUEST_DEPS_PREFIX}"
    "OPENXR_INC=${BUILD_WIN}/openxr/include"
    "OPENXR_LIB=${BUILD_WIN}/openxr/lib"
    "ANDROID_VERSION_CODE=${ANDROID_VER_CODE}"
)
if [ "$ENABLE_OPENXR" -eq 1 ]; then
    QMAKE_ARGS+=("CONFIG+=openxr")
fi
if [ -n "$VR_MANIFEST" ]; then
    QMAKE_ARGS+=("QT_ANDROID_VR_MANIFEST=${VR_MANIFEST}")
fi

echo "=== [build-quest.sh] Running qmake ==="
rm -f "$BUILD_DIR/app/Makefile"*
"$QMAKE_EXE" "${QMAKE_ARGS[@]}"

echo "=== [build-quest.sh] Running make ==="
"$MAKE_EXE" -j"$(nproc)"

echo "=== [build-quest.sh] Running make install ==="
rm -rf "$BUILD_DIR/android-build"
"$MAKE_EXE" INSTALL_ROOT="${BUILD_WIN}/android-build" install

DEPLOY_JSON="${BUILD_WIN}/app/android-viplestream-deployment-settings.json"
if [ ! -f "$(cygpath -u "$DEPLOY_JSON")" ]; then
    echo "[ERROR] Deployment settings json not found: $DEPLOY_JSON"
    exit 1
fi

echo "=== [build-quest.sh] Running androiddeployqt ==="
"$ANDROIDDEPLOYQT_EXE" \
    --input "$DEPLOY_JSON" \
    --output "${BUILD_WIN}/android-build" \
    --apk "${OUT_WIN}/VipleStream-Quest-debug.apk" \
    --android-platform "$ANDROID_API_VERSION"

echo "=== [build-quest.sh] Done ==="
ls -lh "$OUT_DIR/VipleStream-Quest-debug.apk"
