package com.limelight.nvstream.http;

import java.util.regex.Pattern;

/**
 * §HOST-OUTDATED：主機版號的顯示與「主機比這個 app 舊」的判斷。桌面有同一套規則，改的時候兩邊一起改。
 * 版號來自網路（還沒配對的主機也會給），畫面與 log 一律用 display() 的結果，不要直接放原字串。
 */
public final class HostVersion {
    /** 主機沒有給版號，或給的不是版號 */
    public static final String UNKNOWN = "?";

    // 每段最多 9 位數，一定放得進 int
    private static final Pattern FORMAT = Pattern.compile("[0-9]{1,9}([.][0-9]{1,9}){1,3}");

    private HostVersion() {
    }

    /** 去掉前後空白與開頭的 v。剩下的不是「數字.數字[.數字[.數字]]」就回 null。 */
    static String normalize(String version) {
        if (version == null) {
            return null;
        }
        String v = version.trim();
        if (v.startsWith("v") || v.startsWith("V")) {
            v = v.substring(1);
        }
        return FORMAT.matcher(v).matches() ? v : null;
    }

    /** 可以放上畫面的版號（不含 v），認不得就是 UNKNOWN。 */
    public static String display(String version) {
        String v = normalize(version);
        return v != null ? v : UNKNOWN;
    }

    /**
     * 只看現在在線上的 VipleStream 主機：離線的可能已經更新了。
     * 完全沒有給版號的是還不會回報版號的舊版，也算較舊；給了但認不得的不算，不要誤報。
     */
    public static boolean isOutdated(boolean viplePeer, boolean online, String hostVersion, String appVersion) {
        String app = normalize(appVersion);
        if (!viplePeer || !online || app == null) {
            return false;
        }
        if (hostVersion == null || hostVersion.trim().isEmpty()) {
            return true;
        }
        String host = normalize(hostVersion);
        return host != null && compare(host, app) < 0;
    }

    // 兩個都要先通過 normalize()。逐段比數字，少的段當 0。
    private static int compare(String a, String b) {
        String[] as = a.split("[.]");
        String[] bs = b.split("[.]");
        for (int i = 0; i < Math.max(as.length, bs.length); i++) {
            int an = i < as.length ? Integer.parseInt(as[i]) : 0;
            int bn = i < bs.length ? Integer.parseInt(bs[i]) : 0;
            if (an != bn) {
                return Integer.compare(an, bn);
            }
        }
        return 0;
    }
}
