#!/usr/bin/env bash
# app 過濾規則與 <AliasName> 解析的桌面驗證：不呼叫 gradlew，用 javac 直接編相關類別與測試後跑 JUnit。
# 編譯：AppListFilter、AppFilterT2s（產生檔）、NvApp、NvHTTP（含其相依，靠 sourcepath 拉）與兩個測試。
# AppGridAdapter 不在這次編譯範圍：它依賴 gradle 產生的 R 與 AppView 閉包，留待完整建置驗證。
# 需要的 jar（Android SDK 的 android.jar、JUnit、kxml2 的真 XmlPullParser、OkHttp 等）預設從
# 本機 Gradle 快取與 SDK 找，路徑不合時可用環境變數 ANDROID_JAR、JUNIT_JAR、HAMCREST_JAR、
# KXML2_JAR、OKHTTP_JAR、OKIO_JAR、KOTLIN_JAR、BCPROV_JAR 指定。產物放 repo 的 temp（不入 git）。
# 用法：bash moonlight-android/app/src/test/java/com/limelight/grid/run.sh [輸出目錄]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE
while [ "$ROOT" != "/" ] && [ ! -d "$ROOT/docs/specs" ]; do
  ROOT=$(dirname "$ROOT")
done
OUT=${1:-$ROOT/temp/app_filter_android_test}
mkdir -p "$OUT/classes" "$OUT/stubsrc/com/limelight"

find_cache_jar() {
  # 第一個參數是快取裡的相對目錄，第二個是 jar 檔名 glob
  find "$HOME/.gradle/caches/modules-2/files-2.1/$1" -name "$2" 2>/dev/null | sort | tail -1
}

if [ -z "${ANDROID_JAR:-}" ]; then
  for base in "${ANDROID_HOME:-}" "$HOME/Android/Sdk" "$HOME/AppData/Local/Android/Sdk"; do
    [ -n "$base" ] || continue
    ANDROID_JAR=$(ls "$base"/platforms/*/android.jar 2>/dev/null | sort | tail -1 || true)
    [ -n "$ANDROID_JAR" ] && break
  done
fi
JUNIT_JAR=${JUNIT_JAR:-$(find_cache_jar junit/junit junit-*.jar)}
HAMCREST_JAR=${HAMCREST_JAR:-$(find_cache_jar org.hamcrest/hamcrest-core hamcrest-core-*.jar)}
KXML2_JAR=${KXML2_JAR:-$(find_cache_jar net.sf.kxml/kxml2 kxml2-*.jar)}
if [ -z "${OKHTTP_JAR:-}" ]; then
  # 現行相依是 okhttp-android 5.5.1（aar），快取裡沒有 okhttp-5 的 jar；抽出 aar 裡的 classes.jar 用（只供編譯）
  OKHTTP_AAR=$(find "$HOME/.gradle/caches/modules-2/files-2.1/com.squareup.okhttp3/okhttp-android" -name 'okhttp.aar' 2>/dev/null | sort | tail -1)
  if [ -n "$OKHTTP_AAR" ]; then
    PY=$(command -v python || true)
    if [ -z "$PY" ] || ! "$PY" -c 'pass' >/dev/null 2>&1; then
      PY=$(command -v python3)
    fi
    "$PY" -c 'import sys,zipfile; zipfile.ZipFile(sys.argv[1]).extract("classes.jar", sys.argv[2])' "$OKHTTP_AAR" "$OUT"
    OKHTTP_JAR="$OUT/classes.jar"
  else
    OKHTTP_JAR=$(find_cache_jar com.squareup.okhttp3/okhttp 'okhttp-*.jar')
  fi
fi
OKIO_JAR=${OKIO_JAR:-$(find_cache_jar com.squareup.okio/okio-jvm okio-jvm-*.jar)}
KOTLIN_JAR=${KOTLIN_JAR:-$(find_cache_jar org.jetbrains.kotlin/kotlin-stdlib kotlin-stdlib-*.jar)}
BCPROV_JAR=${BCPROV_JAR:-$(find_cache_jar org.bouncycastle/bcprov-jdk18on bcprov-*.jar)}
for jar in "$ANDROID_JAR" "$JUNIT_JAR" "$HAMCREST_JAR" "$KXML2_JAR" "$OKHTTP_JAR" "$OKIO_JAR" "$KOTLIN_JAR" "$BCPROV_JAR"; do
  if [ -z "$jar" ] || [ ! -f "$jar" ]; then
    echo "找不到需要的 jar（$jar），可用對應環境變數指定路徑" >&2
    exit 1
  fi
done

# gradle 建置時產生的 BuildConfig 在桌面沒有，這裡補一份只有 javac 需要的替身（不入 git）
cat > "$OUT/stubsrc/com/limelight/BuildConfig.java" <<'EOF'
package com.limelight;

// 桌面 javac 驗證專用的替身（gradle 建置時會產生真的）
public final class BuildConfig {
    public static final boolean DEBUG = false;
    public static final String APPLICATION_ID = "com.limelight";
    public static final String BUILD_TYPE = "debug";
    public static final String FLAVOR = "";
    public static final int VERSION_CODE = 1;
    public static final String VERSION_NAME = "test";
}
EOF

MAIN=$ROOT/moonlight-android/app/src/main/java
TEST=$ROOT/moonlight-android/app/src/test/java
CP="$ANDROID_JAR:$OKHTTP_JAR:$OKIO_JAR:$KOTLIN_JAR:$BCPROV_JAR:$JUNIT_JAR:$HAMCREST_JAR:$KXML2_JAR"
javac -encoding UTF-8 -cp "$CP" -sourcepath "$MAIN:$OUT/stubsrc" -d "$OUT/classes" \
  "$MAIN/com/limelight/grid/AppListFilter.java" \
  "$MAIN/com/limelight/grid/AppFilterT2s.java" \
  "$MAIN/com/limelight/nvstream/http/NvApp.java" \
  "$MAIN/com/limelight/nvstream/http/NvHTTP.java" \
  "$MAIN/com/limelight/LimeLog.java" \
  "$TEST/com/limelight/grid/AppListFilterTest.java" \
  "$TEST/com/limelight/nvstream/http/AppListAliasParseTest.java"

# kxml2 放最前面：它的 XmlPullParserFactory 是真的實作，android.jar 的是 stub
cd "$ROOT"
java -cp "$OUT/classes:$KXML2_JAR:$JUNIT_JAR:$HAMCREST_JAR:$OKHTTP_JAR:$OKIO_JAR:$KOTLIN_JAR:$BCPROV_JAR:$ANDROID_JAR" \
  org.junit.runner.JUnitCore \
  com.limelight.grid.AppListFilterTest \
  com.limelight.nvstream.http.AppListAliasParseTest
