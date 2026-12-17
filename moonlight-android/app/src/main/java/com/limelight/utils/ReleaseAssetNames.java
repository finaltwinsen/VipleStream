package com.limelight.utils;

import java.util.List;

/**
 * Android 發行 apk 的檔名。
 * 比對是整串相等，多一段字（-debug、-evil）或大小寫不同都對不上，也不看名單順序。
 * §RELEASE-NAMES：舊短檔名 VipleStream-Android-X.Y.Z.apk 2.1.28 起不再比對。這裡只會選比自己新的 release，
 * 2.1.1 起只有現在的檔名；已安裝的舊版用的是它自己那一版的規則（docs/building.md §3.1）。
 */
public final class ReleaseAssetNames {
    private ReleaseAssetNames() {}

    public static String canonicalApk(String version) {
        return "VipleStream-Android-" + version + "-android-arm.apk";
    }

    /** @return 選到的檔名；沒有符合的回傳 null */
    public static String chooseApk(String version, List<String> names) {
        final String canonical = canonicalApk(version);
        return names != null && names.contains(canonical) ? canonical : null;
    }
}
