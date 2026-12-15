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
#   bash moonlight-qt/scripts/quest/build-quest.sh --release [--clean] [其他選項]
#   （OpenXR 預設開啟；換開關時要加 --clean，否則新舊目的檔混在一起會連結失敗）
#
# --release：用 release 設定建置（不可 debuggable），並以手機版同一把 release
#   keystore 簽章。keystore 的路徑與密碼在 gitignored 的
#   moonlight-android/keystore.properties（gradle 的 storeFile／storePassword／
#   keyAlias／keyPassword）。腳本只在執行時讀取，透過環境變數傳給
#   androiddeployqt；不會印出內容。缺檔直接失敗，不產出未簽章的 release APK。
#
# 輸出：
#   - 建置目錄：temp/quest_port/p0_app/build/（不污染 moonlight-qt 原始碼目錄）
#   - debug APK：temp/quest_port/p0_app/out/VipleStream-Quest-debug.apk
#   - release APK：release/VipleStream-Quest-<版號>-android-arm64.apk
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
REPO_WIN="$(cygpath -m "$REPO_ROOT")"
QT_PRO_WIN="${REPO_WIN}/moonlight-qt/moonlight-qt.pro"

P0_DIR="$REPO_ROOT/temp/quest_port/p0_app"
BUILD_DIR="$P0_DIR/build"
OUT_DIR="$P0_DIR/out"
RELEASE_DIR="$REPO_ROOT/release"
BUILD_WIN="$(cygpath -m "$BUILD_DIR")"
OUT_WIN="$(cygpath -m "$OUT_DIR")"
LOG_FILE="$P0_DIR/build.log"

CLEAN_BUILD=0
RELEASE_BUILD=0
ENABLE_OPENXR=1  # Quest 版是 VR app，預設開；--no-openxr 只給偵錯平面主畫面用
VR_MANIFEST=""
for arg in "$@"; do
    case "$arg" in
        --clean)       CLEAN_BUILD=1 ;;
        --release)     RELEASE_BUILD=1 ;;
        --openxr)      ENABLE_OPENXR=1 ;;
        --no-openxr)   ENABLE_OPENXR=0 ;;
        --vr-manifest) VR_MANIFEST=1 ;;
        --2d-manifest) VR_MANIFEST=0 ;;
        -h|--help)
            sed -n '2,28p' "$0"
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

# ------------------------------------------------------------------------------
# --release：執行時讀 gradle 慣例的 keystore.properties（gitignored）。只在這裡
# 解析成 shell 變數，透過 QT_ANDROID_KEYSTORE_* 環境變數交給 androiddeployqt；
# 不印出、不寫進 log。缺檔或欄位不齊就立刻停止，不會產出未簽章的「release」。
# ------------------------------------------------------------------------------
if [ "$RELEASE_BUILD" -eq 1 ]; then
    KEYSTORE_PROPS="$REPO_ROOT/moonlight-android/keystore.properties"
    if [ ! -f "$KEYSTORE_PROPS" ]; then
        echo "[ERROR] --release needs moonlight-android/keystore.properties (gitignored); not building an unsigned APK" >&2
        exit 1
    fi

    KS_FILE=""
    KS_STORE_PASS=""
    KS_ALIAS=""
    KS_KEY_PASS=""
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%$'\r'}"
        case "$line" in
            ''|\#*) continue ;;
        esac
        if [[ "$line" =~ ^[[:space:]]*([A-Za-z0-9_.-]+)[[:space:]]*[=:][[:space:]]*(.*)$ ]]; then
            key="${BASH_REMATCH[1]}"
            value="${BASH_REMATCH[2]}"
            # 去掉值尾端多餘的空白；密碼若真的以空白結尾，請用引號包起來（gradle 也一樣）
            value="${value%"${value##*[![:space:]]}"}"
            if [ "${#value}" -ge 2 ] && { [[ "$value" == \"*\" ]] || [[ "$value" == \'*\' ]]; }; then
                value="${value:1:${#value}-2}"
            fi
            case "$key" in
                storeFile)     KS_FILE="$value" ;;
                storePassword) KS_STORE_PASS="$value" ;;
                keyAlias)      KS_ALIAS="$value" ;;
                keyPassword)   KS_KEY_PASS="$value" ;;
            esac
        fi
    done < "$KEYSTORE_PROPS"

    if [ -z "$KS_FILE" ] || [ -z "$KS_STORE_PASS" ] || [ -z "$KS_ALIAS" ] || [ -z "$KS_KEY_PASS" ]; then
        echo "[ERROR] keystore.properties is missing storeFile/storePassword/keyAlias/keyPassword" >&2
        exit 1
    fi

    # 相對路徑照 gradle app/build.gradle 的慣例（相對於 moonlight-android/app）。
    KS_FILE_ABS="$KS_FILE"
    if [[ "$KS_FILE_ABS" != /* && ! "$KS_FILE_ABS" =~ ^[A-Za-z]: ]]; then
        if [ -f "$REPO_ROOT/moonlight-android/app/$KS_FILE_ABS" ]; then
            KS_FILE_ABS="$REPO_ROOT/moonlight-android/app/$KS_FILE_ABS"
        else
            KS_FILE_ABS="$REPO_ROOT/moonlight-android/$KS_FILE_ABS"
        fi
    elif [[ "$KS_FILE_ABS" =~ ^[A-Za-z]: ]]; then
        KS_FILE_ABS="$(cygpath -u "$KS_FILE_ABS" 2>/dev/null || printf '%s' "$KS_FILE_ABS")"
    fi
    if [ ! -f "$KS_FILE_ABS" ]; then
        echo "[ERROR] keystore file from keystore.properties does not exist" >&2
        exit 1
    fi

    export QT_ANDROID_KEYSTORE_PATH="$KS_FILE_ABS"
    export QT_ANDROID_KEYSTORE_ALIAS="$KS_ALIAS"
    export QT_ANDROID_KEYSTORE_STORE_PASS="$KS_STORE_PASS"
    export QT_ANDROID_KEYSTORE_KEY_PASS="$KS_KEY_PASS"
    unset KS_FILE KS_STORE_PASS KS_ALIAS KS_KEY_PASS KS_FILE_ABS
    echo "=== [build-quest.sh] Release signing: keystore.properties loaded ==="
fi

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

# 版號一律從 repo 根目錄的 version.json 取得（唯一事實來源），
# Android versionCode 照既有公式（major*10000 + minor*1000 + patch）。
VERSION_STR="$(pwsh -NoProfile -Command "& '$(cygpath -w "$REPO_ROOT/build-tools/version.ps1")' get" 2>/dev/null | tr -d '\r\n')"
if [ -z "$VERSION_STR" ]; then
    # 真的沒有 pwsh 時才退回同步後的 version.txt
    # §REVIEW-1215 R084：不修——set -euo pipefail 下 pwsh 不存在或 version.ps1 失敗時，上面那一行就中止了，走不到這裡。
    # 讓它真的退回，APK 檔名與 versionCode 會改用可能沒同步的 version.txt（版號漂移）；中止比較安全，要不要退回由主線決定。
    VERSION_STR="$(tr -d '\r\n' < "$REPO_ROOT/moonlight-qt/app/version.txt")"
fi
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
    "QUEST_DEPS_PREFIX=${QUEST_DEPS_PREFIX}"
    "OPENXR_INC=${BUILD_WIN}/openxr/include"
    "OPENXR_LIB=${BUILD_WIN}/openxr/lib"
    "ANDROID_VERSION_CODE=${ANDROID_VER_CODE}"
)
if [ "$RELEASE_BUILD" -eq 1 ]; then
    QMAKE_ARGS+=("CONFIG+=release" "CONFIG-=debug")
    # 原始碼目錄若有 Windows in-source 建置留下的 app/release（.moc、rcc），
    # qmake 會把 #include "x.moc" 的依賴指到那裡，Android 的 release 編譯就找不到。
    # 把 MOC_DIR／RCC_DIR 指到本建置目錄的絕對路徑，兩邊就不會混在一起。
    QMAKE_ARGS+=("MOC_DIR=${BUILD_WIN}/app/moc-release" "RCC_DIR=${BUILD_WIN}/app/rcc-release")
else
    QMAKE_ARGS+=("CONFIG+=debug")
    QMAKE_ARGS+=("MOC_DIR=${BUILD_WIN}/app/moc-debug" "RCC_DIR=${BUILD_WIN}/app/rcc-debug")
fi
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
if [ "$RELEASE_BUILD" -eq 1 ]; then
    mkdir -p "$RELEASE_DIR"
    RELEASE_APK="$RELEASE_DIR/VipleStream-Quest-${VERSION_STR}-android-arm64.apk"
    # 先寫在建置目錄，驗簽成功才移到 release/：中途失敗不會留下看似可發佈的 APK。
    RELEASE_TMP="$OUT_DIR/VipleStream-Quest-${VERSION_STR}-release-check.apk"
    rm -f "$RELEASE_TMP"
    # --sign 不帶參數：keystore 路徑、別名與密碼全部走上面 export 的
    # QT_ANDROID_KEYSTORE_*，不會出現在命令列或 log。
    "$ANDROIDDEPLOYQT_EXE" \
        --input "$DEPLOY_JSON" \
        --output "${BUILD_WIN}/android-build" \
        --apk "$(cygpath -m "$RELEASE_TMP")" \
        --android-platform "$ANDROID_API_VERSION" \
        --release \
        --sign

    APKSIGNER="${ANDROID_SDK_ROOT}/build-tools/${ANDROID_BUILD_TOOLS_REVISION}/apksigner.bat"
    # §REVIEW-1215 R084：不修——找不到 apksigner.bat 時下面的驗簽會整段跳過，APK 照樣移到 release/。改成缺檔就失敗屬於
    # 簽章與發佈流程的變更，要在建置機確認這個路徑（build-tools 版本目錄）真的存在、跑過一次 release 建置才能改。
    if [ -f "$(cygpath -u "$APKSIGNER")" ]; then
        if ! "$APKSIGNER" verify "$RELEASE_TMP" >/dev/null 2>&1; then
            rm -f "$RELEASE_TMP"
            echo "[ERROR] release APK is not signed correctly" >&2
            exit 1
        fi
    fi
    mv -f "$RELEASE_TMP" "$RELEASE_APK"
    echo "=== [build-quest.sh] Done (release) ==="
    ls -lh "$RELEASE_APK"
else
    "$ANDROIDDEPLOYQT_EXE" \
        --input "$DEPLOY_JSON" \
        --output "${BUILD_WIN}/android-build" \
        --apk "${OUT_WIN}/VipleStream-Quest-debug.apk" \
        --android-platform "$ANDROID_API_VERSION"

    echo "=== [build-quest.sh] Done (debug) ==="
    ls -lh "$OUT_DIR/VipleStream-Quest-debug.apk"
fi
