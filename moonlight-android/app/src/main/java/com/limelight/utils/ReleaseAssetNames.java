package com.limelight.utils;

import java.util.ArrayList;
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

    /**
     * §UPDATE-SUMS（2.1.29）：GitHub API 不能用時（未登入每個對外 IP 每小時 60 次，VPN 共用 IP 常被用光而回 403）的
     * digest 來源。每個 release 附這個檔（sha256sum 格式），走 github.com 的下載網址，不吃 API 配額。
     */
    public static String sha256SumsName(String version) {
        return "VipleStream-" + version + "-SHA256SUMS.txt";
    }

    /** 一行：檔名與小寫十六進位 sha256 */
    public static final class SumEntry {
        public final String name;
        public final String sha256;

        SumEntry(String name, String sha256) {
            this.name = name;
            this.sha256 = sha256;
        }
    }

    /**
     * 解析「<64 個小寫十六進位>  <檔名>」（檔名前可有 '*'）。只收 VipleStream- 開頭、只含 [A-Za-z0-9._+-]、不含 ".." 的檔名；
     * 不合格式的行略過；同一個檔名出現兩次整份不收（回空清單）。
     */
    public static List<SumEntry> parseSha256Sums(String text) {
        final List<SumEntry> out = new ArrayList<>();
        if (text == null || text.length() > 64 * 1024) {
            return out;
        }
        for (String line : text.split("\n", -1)) {
            if (line.endsWith("\r")) {
                line = line.substring(0, line.length() - 1);
            }
            if (!line.matches("[0-9a-f]{64} [ *]VipleStream-[A-Za-z0-9._+-]+")) {
                continue;
            }
            final String name = line.substring(66);
            if (name.contains("..")) {
                continue;
            }
            for (SumEntry e : out) {
                if (e.name.equals(name)) {
                    return new ArrayList<>();
                }
            }
            out.add(new SumEntry(name, line.substring(0, 64)));
        }
        return out;
    }
}
