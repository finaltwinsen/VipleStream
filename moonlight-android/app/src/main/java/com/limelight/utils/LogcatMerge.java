package com.limelight.utils;

/**
 * §LOGDROP-REC（2026-12-19）：長場次結束時，系統 logcat 緩衝區（小米平板只夠約 6 分鐘）早把開場蓋掉，
 * 上傳的 log 看不到開場的更新率、版面、補幀協商。§LOGDROP-REC 把整場錄進檔案，結束時用這裡接上結束當下的 logcat。
 * 純邏輯，單元測試在 LogcatMergeTest。
 */
public final class LogcatMerge {
    public static final String GAP_MARKER =
            "[VIPLE-LOGDROP] logcat gap: system buffer rotated between the session-start recording and session end\n";

    private LogcatMerge() {
    }

    /**
     * 把開場快照接在結束時讀到的 logcat 前面。
     * 結束的第一行在快照裡找得到＝兩段有重疊，只補快照在那一行之前的部分；找不到＝中間有缺口，整份快照加缺口標記。
     * 結束的 logcat 已經從快照的第一行開始（緩衝區沒被蓋掉），就原樣回傳。
     */
    public static String merge(String snapshot, String end) {
        String tail = end == null ? "" : end;
        if (snapshot == null || snapshot.length() == 0) {
            return tail;
        }
        String first = firstLine(tail);
        if (first.length() == 0) {
            return withNewline(snapshot) + tail;
        }
        int at = lineStartIndexOf(snapshot, first);
        if (at == 0) {
            return tail;
        }
        if (at > 0) {
            return snapshot.substring(0, at) + tail;
        }
        return withNewline(snapshot) + GAP_MARKER + tail;
    }

    private static String firstLine(String text) {
        int pos = 0;
        while (pos < text.length()) {
            int nl = text.indexOf('\n', pos);
            int end = nl < 0 ? text.length() : nl;
            String line = text.substring(pos, end);
            if (line.trim().length() > 0) {
                return line;
            }
            if (nl < 0) {
                break;
            }
            pos = nl + 1;
        }
        return "";
    }

    /** 只認整行開頭的位置，避免對到別行中間的同樣字串。 */
    private static int lineStartIndexOf(String text, String line) {
        int from = 0;
        while (true) {
            int at = text.indexOf(line, from);
            if (at < 0) {
                return -1;
            }
            int after = at + line.length();
            boolean startOk = at == 0 || text.charAt(at - 1) == '\n';
            boolean endOk = after == text.length() || text.charAt(after) == '\n';
            if (startOk && endOk) {
                return at;
            }
            from = at + 1;
        }
    }

    private static String withNewline(String text) {
        return text.endsWith("\n") ? text : text + "\n";
    }
}
