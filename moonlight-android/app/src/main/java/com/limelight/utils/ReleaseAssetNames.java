package com.limelight.utils;

import java.util.List;

/**
 * Android 發行 apk 的檔名。先正規名，名單裡沒有才用舊名。
 * 比對是整串相等，多一段字（-debug、-evil）或大小寫不同都對不上，也不看名單順序。
 * 舊名要留著：已發佈的 v2.0.338 只認舊名，而這一版兩個名字都會上傳。
 * 何時可以刪舊名見 docs/building.md §3.1。
 */
public final class ReleaseAssetNames {
    private ReleaseAssetNames() {}

    public static String canonicalApk(String version) {
        return "VipleStream-Android-" + version + "-android-arm.apk";
    }

    public static String legacyApk(String version) {
        return "VipleStream-Android-" + version + ".apk";
    }

    /** @return 選到的檔名；沒有符合的回傳 null */
    public static String chooseApk(String version, List<String> names) {
        final String canonical = canonicalApk(version);
        final String legacy = legacyApk(version);
        boolean haveCanonical = false;
        boolean haveLegacy = false;
        if (names != null) {
            for (String name : names) {
                if (canonical.equals(name)) {
                    haveCanonical = true;
                } else if (legacy.equals(name)) {
                    haveLegacy = true;
                }
            }
        }
        if (haveCanonical) {
            return canonical;
        }
        if (haveLegacy) {
            return legacy;
        }
        return null;
    }
}
