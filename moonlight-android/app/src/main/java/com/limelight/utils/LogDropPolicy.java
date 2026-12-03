package com.limelight.utils;

import java.util.ArrayList;

/**
 * §LOGDROP：要不要即時送、退避、spool 淘汰、哪些錯誤是永久性。不碰 Android、不碰檔案、不碰網路。
 *
 * 規則與 Sunshine/src/logdrop_policy.h 相同。Sunshine 的單元測試鎖住行為；這裡是 Java 複本，改一邊要一起改。
 * crash 不受間隔與每日上限，也不佔用那份額度。10 分鐘內第 4 次起改放進補送佇列，每一份最後都會送出。
 */
final class LogDropPolicy {
    static final int CRASH_BURST_IMMEDIATE = 3;
    static final long CRASH_BURST_WINDOW_MS = 10L * 60L * 1000L;
    static final int SPOOL_MAX_COUNT = 20;
    static final long SPOOL_MAX_BYTES = 40L * 1024L * 1024L;
    static final long SPOOL_MAX_AGE_MS = 14L * 24L * 60L * 60L * 1000L;
    static final int RETRY_BATCH = 3;
    static final long RETRY_GAP_MS = 5L * 1000L;
    static final long RETRY_STARTUP_DELAY_MS = 60L * 1000L;
    static final long RETRY_PERIOD_MS = 30L * 60L * 1000L;
    static final long BACKOFF_CAP_MS = 6L * 60L * 60L * 1000L;

    private LogDropPolicy() {
    }

    // crashesInWindow 不含這一次。回傳 send、defer、interval、daily。
    static String admitAuto(String trigger, long nowMs, long lastSameMs, long gapMs,
                             int dayCount, int dayLimit, int crashesInWindow) {
        if ("crash".equals(trigger)) {
            if (crashesInWindow >= CRASH_BURST_IMMEDIATE) {
                return "defer";
            }
            return "send";
        }
        if (lastSameMs > 0L && nowMs >= lastSameMs && gapMs > 0L && nowMs - lastSameMs < gapMs) {
            return "interval";
        }
        if (dayLimit > 0 && dayCount >= dayLimit) {
            return "daily";
        }
        return "send";
    }

    static ArrayList<Long> noteCrash(ArrayList<Long> stamps, long nowMs) {
        ArrayList<Long> kept = new ArrayList<Long>();
        if (stamps != null) {
            for (int i = 0; i < stamps.size(); i++) {
                long t = stamps.get(i).longValue();
                long delta = t > nowMs ? t - nowMs : nowMs - t;
                if (delta < CRASH_BURST_WINDOW_MS) {
                    kept.add(Long.valueOf(t));
                }
            }
        }
        kept.add(Long.valueOf(nowMs));
        return kept;
    }

    static int crashesInWindow(ArrayList<Long> stamps, long nowMs) {
        int n = 0;
        if (stamps == null) {
            return 0;
        }
        for (int i = 0; i < stamps.size(); i++) {
            long t = stamps.get(i).longValue();
            long delta = t > nowMs ? t - nowMs : nowMs - t;
            if (delta < CRASH_BURST_WINDOW_MS) {
                n++;
            }
        }
        return n;
    }

    // 第 n 次失敗之後至少再等這麼久。n>=9 直接用 6 小時，避免位移溢位。
    static long backoffMs(int failures) {
        if (failures < 1) {
            failures = 1;
        }
        if (failures >= 9) {
            return BACKOFF_CAP_MS;
        }
        long minutes = 1L << failures;
        long ms = minutes * 60L * 1000L;
        return ms > BACKOFF_CAP_MS ? BACKOFF_CAP_MS : ms;
    }

    // Code.gs doPost 裡重送同一份也不會成功的錯誤。配額與連線失敗要留著。
    static boolean permanentError(String error) {
        return "empty".equals(error)
                || "too_large".equals(error)
                || "bad_install_id".equals(error)
                || "bad_trigger".equals(error)
                || "bad_version".equals(error)
                || "bad_source".equals(error)
                || "bad_payload".equals(error)
                || "bad_request".equals(error);
    }

    // 配額類錯誤：留在 spool，這個行程不再重試，下次啟動再送。與兩份 C++ logdrop_policy.h 相同。
    static boolean holdUntilRestart(String error) {
        return "rate_limit".equals(error)
                || "daily_limit".equals(error)
                || "install_limit".equals(error)
                || "source_limit".equals(error)
                || "global_limit".equals(error)
                || "quota".equals(error);
    }

    static final class Entry {
        int id;
        long createdMs;
        long bytes;
        boolean crash;
    }

    static final class Drop {
        int id;
        String reason;

        Drop(int id, String reason) {
            this.id = id;
            this.reason = reason;
        }
    }

    // 先丟超過保存天數的（含異常報告）。再超過數量或位元組時，先丟最舊的一般報告。
    static ArrayList<Drop> planDrops(ArrayList<Entry> entries, long nowMs, int maxCount, long maxBytes, long maxAgeMs) {
        if (maxCount < 0) {
            maxCount = 0;
        }
        if (maxBytes < 0L) {
            maxBytes = 0L;
        }
        if (maxAgeMs < 0L) {
            maxAgeMs = 0L;
        }
        ArrayList<Drop> drops = new ArrayList<Drop>();
        ArrayList<Entry> live = new ArrayList<Entry>();
        if (entries != null) {
            for (int i = 0; i < entries.size(); i++) {
                Entry entry = entries.get(i);
                boolean aged = entry.createdMs > 0L && nowMs >= entry.createdMs && nowMs - entry.createdMs >= maxAgeMs;
                if (aged) {
                    drops.add(new Drop(entry.id, "age"));
                } else {
                    Entry kept = entry;
                    if (kept.bytes < 0L) {
                        kept.bytes = 0L;
                    }
                    live.add(kept);
                }
            }
        }
        while (!live.isEmpty() && (live.size() > maxCount || totalBytes(live) > maxBytes)) {
            int worst = 0;
            for (int i = 1; i < live.size(); i++) {
                if (worse(live.get(i), live.get(worst))) {
                    worst = i;
                }
            }
            boolean overCount = live.size() > maxCount;
            Entry victim = live.remove(worst);
            drops.add(new Drop(victim.id, overCount ? "count" : "bytes"));
        }
        return drops;
    }

    private static long totalBytes(ArrayList<Entry> live) {
        long sum = 0L;
        for (int i = 0; i < live.size(); i++) {
            sum += live.get(i).bytes;
        }
        return sum;
    }

    // true 表示 a 比 b 更該先被丟掉：一般報告先於異常，再來較舊，最後 id 較小。
    private static boolean worse(Entry a, Entry b) {
        if (a.crash != b.crash) {
            return !a.crash;
        }
        if (a.createdMs != b.createdMs) {
            return a.createdMs < b.createdMs;
        }
        return a.id < b.id;
    }

    static final class Parsed {
        boolean ok;
        long createdMs;
        boolean crash;
        boolean claim;
        boolean tmp;
        long pid;
        String stem = "";
    }

    static String spoolStem(long createdMs, int salt, boolean crash) {
        if (createdMs < 0L) {
            createdMs = 0L;
        }
        char[] digits = new char[16];
        long value = createdMs;
        for (int i = 15; i >= 0; i--) {
            digits[i] = (char) ('0' + (value % 10L));
            value /= 10L;
        }
        StringBuilder out = new StringBuilder(32);
        out.append(digits);
        out.append('_');
        char[] hex = "0123456789abcdef".toCharArray();
        int bits = salt;
        char[] hexChars = new char[8];
        for (int i = 7; i >= 0; i--) {
            hexChars[i] = hex[bits & 0xF];
            bits >>>= 4;
        }
        out.append(hexChars);
        out.append('_');
        out.append(crash ? "crash" : "normal");
        return out.toString();
    }

    static long parseU64(String text) {
        if (text == null) {
            return -1L;
        }
        long value = 0L;
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            if (c < '0' || c > '9') {
                return -1L;
            }
            if (value > (Long.MAX_VALUE - 9L) / 10L) {
                return -1L;
            }
            value = value * 10L + (c - '0');
        }
        return value;
    }

    private static boolean allDigits(String text) {
        if (text == null || text.length() == 0) {
            return false;
        }
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            if (c < '0' || c > '9') {
                return false;
            }
        }
        return true;
    }

    static Parsed parseSpoolFilename(String name) {
        Parsed out = new Parsed();
        if (name == null || name.length() < 37 || name.charAt(16) != '_' || name.charAt(25) != '_') {
            return out;
        }
        for (int i = 0; i < 16; i++) {
            char c = name.charAt(i);
            if (c < '0' || c > '9') {
                return out;
            }
        }
        for (int i = 17; i < 25; i++) {
            char c = name.charAt(i);
            boolean hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            if (!hex) {
                return out;
            }
        }
        long created = parseU64(name.substring(0, 16));
        if (created < 0L) {
            return out;
        }
        String rest = name.substring(26);
        String tail;
        if (rest.startsWith("crash.spool")) {
            out.crash = true;
            tail = rest.substring("crash.spool".length());
        } else if (rest.startsWith("normal.spool")) {
            out.crash = false;
            tail = rest.substring("normal.spool".length());
        } else {
            return out;
        }
        if (tail.length() > 0) {
            String pidText;
            if (tail.startsWith(".claim.")) {
                out.claim = true;
                pidText = tail.substring(".claim.".length());
            } else if (tail.startsWith(".tmp.")) {
                out.tmp = true;
                pidText = tail.substring(".tmp.".length());
            } else {
                return out;
            }
            if (pidText.length() > 18 || !allDigits(pidText)) {
                return out;
            }
            long pid = parseU64(pidText);
            if (pid <= 0L) {
                return out;
            }
            out.pid = pid;
        }
        out.createdMs = created;
        out.stem = name.substring(0, 26 + (out.crash ? 5 : 6));
        out.ok = true;
        return out;
    }

    // 補送註解放在 # summary:／# exit:／# streams: 旁邊。已有的 # retry: 換掉，不疊兩行。收件端不解析。
    static String withRetryLine(String text, int attempts, String firstAttemptIso) {
        if (text == null) {
            text = "";
        }
        if (attempts < 1) {
            attempts = 1;
        }
        String iso = sanitizeIso(firstAttemptIso);
        String line = "# retry: " + attempts + " first_attempt=" + iso;
        boolean trailingNl = text.length() == 0 || text.charAt(text.length() - 1) == '\n';
        ArrayList<String> rows = new ArrayList<String>();
        int i = 0;
        while (i < text.length()) {
            int eol = text.indexOf('\n', i);
            int end = eol < 0 ? text.length() : eol;
            String raw = text.substring(i, end);
            if (raw.length() > 0 && raw.charAt(raw.length() - 1) == '\r') {
                raw = raw.substring(0, raw.length() - 1);
            }
            rows.add(raw);
            if (eol < 0) {
                break;
            }
            i = eol + 1;
            if (i == text.length()) {
                break;
            }
        }
        ArrayList<String> kept = new ArrayList<String>();
        int headerEnd = 0;
        boolean inHeader = true;
        for (int n = 0; n < rows.size(); n++) {
            String row = rows.get(n);
            if (inHeader && row.startsWith("# retry:")) {
                continue;
            }
            if (inHeader && (row.startsWith("# summary:") || row.startsWith("# exit:") || row.startsWith("# streams:"))) {
                kept.add(row);
                headerEnd = kept.size();
                continue;
            }
            inHeader = false;
            kept.add(row);
        }
        kept.add(headerEnd, line);
        StringBuilder out = new StringBuilder();
        for (int n = 0; n < kept.size(); n++) {
            if (n != 0) {
                out.append('\n');
            }
            out.append(kept.get(n));
        }
        if (trailingNl) {
            out.append('\n');
        }
        return out.toString();
    }

    private static String sanitizeIso(String iso) {
        if (iso == null) {
            return "";
        }
        StringBuilder out = new StringBuilder(iso.length());
        for (int i = 0; i < iso.length() && out.length() < 40; i++) {
            char c = iso.charAt(i);
            boolean ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                    || c == '-' || c == ':' || c == '+' || c == '.' || c == 'T' || c == 'Z';
            if (ok) {
                out.append(c);
            }
        }
        return out.toString();
    }
}
