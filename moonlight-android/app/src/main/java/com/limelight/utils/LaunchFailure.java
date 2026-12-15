package com.limelight.utils;

/**
 * §LOGFIX-1215 LD-010：啟動被 host 用 HTTP 拒絕時，把 host 的 status_message 清理後顯示給使用者，並決定要附哪一句說明。
 * 純 Java，不依賴 Android API，方便在 JVM 單元測試直接驗證。
 */
public final class LaunchFailure {
    public static final int MAX_REASON_CHARS = 300;
    public static final int MAX_LOG_REASON_CHARS = 200;

    public enum Hint {
        NONE,
        FORBIDDEN,
        UNAVAILABLE,
        NEEDS_VR_CLIENT
    }

    private LaunchFailure() {
    }

    /**
     * 用預設上限清理 host 訊息。
     */
    public static String cleanReason(String raw) {
        return cleanReason(raw, MAX_REASON_CHARS);
    }

    /**
     * 把控制字元、格式字元、落單 surrogate、私用區、未指定字元與各種分隔／空白
     * 一律視為單一空白，收合連續空白並去掉頭尾空白；超過上限時以 code point
     * 為單位截斷（不切開 surrogate pair），去尾端空白後接「…」。
     */
    public static String cleanReason(String raw, int maxCodePoints) {
        if (raw == null || maxCodePoints <= 0) {
            return "";
        }

        StringBuilder out = new StringBuilder();
        boolean pendingSpace = false;
        for (int i = 0; i < raw.length(); ) {
            int cp = raw.codePointAt(i);
            i += Character.charCount(cp);

            if (isBlankLike(cp)) {
                if (out.length() > 0) {
                    pendingSpace = true;
                }
                continue;
            }

            if (pendingSpace) {
                out.append(' ');
                pendingSpace = false;
            }
            out.appendCodePoint(cp);
        }

        String cleaned = out.toString();
        int count = cleaned.codePointCount(0, cleaned.length());
        if (count <= maxCodePoints) {
            return cleaned;
        }

        int end = cleaned.offsetByCodePoints(0, maxCodePoints);
        int trimmedEnd = end;
        while (trimmedEnd > 0) {
            int cp = cleaned.codePointBefore(trimmedEnd);
            if (!isBlankLike(cp)) {
                break;
            }
            trimmedEnd -= Character.charCount(cp);
        }
        return cleaned.substring(0, trimmedEnd) + "\u2026";
    }

    private static boolean isBlankLike(int cp) {
        if (Character.isWhitespace(cp) || Character.isSpaceChar(cp)) {
            return true;
        }
        int type = Character.getType(cp);
        return type == Character.CONTROL
                || type == Character.FORMAT
                || type == Character.SURROGATE
                || type == Character.PRIVATE_USE
                || type == Character.UNASSIGNED
                || type == Character.LINE_SEPARATOR
                || type == Character.PARAGRAPH_SEPARATOR;
    }

    /**
     * 依 host 訊息與 HTTP 狀態碼決定要附哪一句說明。
     */
    public static Hint hintFor(int httpCode, String hostMessage) {
        if (hostMessage != null) {
            int start = 0;
            while (start < hostMessage.length()) {
                char c = hostMessage.charAt(start);
                if (c != ' ' && c != '\t' && !Character.isWhitespace(c)) {
                    break;
                }
                start++;
            }
            String prefix = "VR_NEEDS_VR_CLIENT";
            if (hostMessage.startsWith(prefix, start)) {
                int next = start + prefix.length();
                if (next == hostMessage.length()) {
                    return Hint.NEEDS_VR_CLIENT;
                }
                char c = hostMessage.charAt(next);
                if (c == ':' || c == ' ') {
                    return Hint.NEEDS_VR_CLIENT;
                }
            }
            // 其他 VR_ 開頭的代碼（VR_DISABLED、VR_BUSY、VR_VRLINK_ACTIVE…）host 的說明已經講了原因，
            // 而 403／503 的一般說明（別台裝置的 session、沒螢幕／編碼器）對它們是錯的，所以不附。
            if (hostMessage.startsWith("VR_", start)) {
                return Hint.NONE;
            }
        }

        if (httpCode == 403) {
            return Hint.FORBIDDEN;
        }
        if (httpCode == 503) {
            return Hint.UNAVAILABLE;
        }
        return Hint.NONE;
    }

    /**
     * 產生單行 log 用字串；原因先清理、限制在 log 上限並遮掉裝置名稱與 uuid。
     */
    public static String logLine(int httpCode, String hostMessage) {
        String reason = redactOwner(cleanReason(hostMessage, MAX_LOG_REASON_CHARS));
        if (reason.isEmpty()) {
            reason = "<none>";
        }
        return "[VIPLE-LAUNCH-FAIL] code=" + httpCode + " reason=" + reason;
    }

    /**
     * 把 host 訊息中可能出現的裝置名稱與 caller uuid 遮掉。
     */
    static String redactOwner(String cleaned) {
        if (cleaned == null) {
            return "";
        }
        String s = cleaned;

        String ownedBy = "owned by ";
        int ownedIdx = s.indexOf(ownedBy);
        if (ownedIdx >= 0) {
            s = s.substring(0, ownedIdx + ownedBy.length()) + "<device>";
        }

        String inUseBy = "in use by ";
        int inUseIdx = s.indexOf(inUseBy);
        if (inUseIdx >= 0) {
            int afterMarker = inUseIdx + inUseBy.length();
            int confirmIdx = s.indexOf(". Confirm", afterMarker);
            if (confirmIdx >= 0) {
                s = s.substring(0, afterMarker) + "<device>" + s.substring(confirmIdx);
            }
            else {
                s = s.substring(0, afterMarker) + "<device>";
            }
        }

        String uuidMarker = "uuid=";
        int searchFrom = 0;
        while (true) {
            int uuidIdx = s.indexOf(uuidMarker, searchFrom);
            if (uuidIdx < 0) {
                break;
            }
            int valueStart = uuidIdx + uuidMarker.length();
            int valueEnd = valueStart;
            while (valueEnd < s.length()) {
                int cp = s.codePointAt(valueEnd);
                if (Character.isWhitespace(cp) || cp == ')') {
                    break;
                }
                valueEnd += Character.charCount(cp);
            }
            s = s.substring(0, valueStart) + "<id>" + s.substring(valueEnd);
            searchFrom = valueStart + "<id>".length();
        }

        return s;
    }
}
