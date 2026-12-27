package com.limelight.utils;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * §LOGDROP：純 Java，讓 JVM 單元測試不用帶 Android。
 */
public final class LogRedactor {
    private static final Pattern EMAIL = Pattern.compile(
            "(?i)(?<![A-Z0-9._%+-])[A-Z0-9._%+-]+@[A-Z0-9-]+(?:\\.[A-Z0-9-]+)*\\.[A-Z]{2,}(?![A-Z0-9])");

    // 前面不是識別字（basalt= 不動），或是百分號編碼的 & 與 ?
    private static final String FIELD_START = "(?:(?<![A-Za-z0-9_])|(?<=%26)|(?<=%3F))";
    // 欄位名稱後面可以是 "、=、:、%3D 與值的開頭引號（含跳脫過的 \"）；空白只認同一行的
    private static final String FIELD_SEP = "(?:\\\\?\")?[ \\t]*(?:=|:|%3D)[ \\t]*(?:\\\\?[\"'])?";
    private static final String FIELD_VALUE = "[^\\s&\"'<>\\\\]+";

    private static final Pattern KEY_FIELD = Pattern.compile("(?i)" + FIELD_START
            + "((?:rikeyid|rikey|salt|clientcert|clientchallenge|serverchallengeresp|clientpairingsecret|viplerelay_tunnels)"
            + FIELD_SEP + ")" + FIELD_VALUE);
    private static final Pattern AUTH_HEADER = Pattern.compile("(?i)(?<![A-Za-z0-9_])(authorization"
            + "(?:\\\\?\")?[ \\t]*(?:=|:)[ \\t]*(?:\\\\?[\"'])?(?:(?:bearer|basic|token)[ \\t]+)?+)[^\\s\"'<>]+");
    private static final Pattern BEARER = Pattern.compile("(?i)(?<![A-Za-z0-9_])(bearer[ \\t]+)[A-Za-z0-9._~+/=-]{8,}");
    private static final Pattern FULL_FIELD = Pattern.compile("(?i)" + FIELD_START
            + "((?:access_token|refresh_token|id_token|auth_token|api_key|apikey)" + FIELD_SEP + ")" + FIELD_VALUE);
    // 前 8 碼後面直接是刪節號（… 或 ...）的是截過的，不動
    private static final Pattern PREFIX_FIELD = Pattern.compile("(?i)" + FIELD_START
            + "((?:token|query_id)" + FIELD_SEP + "[^\\s&\"'<>\\\\]{8})(?!\u2026|\\.\\.\\.(?:[\\s&\"'<>\\\\]|$))" + FIELD_VALUE);
    private static final Pattern WINDOWS_HOME = Pattern.compile("(?i)([\\\\/]Users[\\\\/])"
            + "[^\\\\/\\s\"<>:|*?]+(?:[ \\t]+(?![A-Za-z_][A-Za-z0-9_]*=)[^\\\\/\\s\"<>:|*?]+)*");
    private static final Pattern UNIX_HOME = Pattern.compile("(?i)([\\\\/]home[\\\\/])[^\\\\/\\s\"<>:|*?]+");
    // 選檔的 content:// 網址可能帶檔名（例外訊息會印出來），只留提供者
    // §LOG-OWNER：主機拒絕時會說場次是「哪一台裝置」開的。那是別人取的裝置名稱，不在自己的名稱清單裡，只能照句子遮；
    // 例外堆疊也會帶著這一句，所以在這裡遮，不靠每個寫 log 的地方記得
    private static final Pattern SESSION_OWNER = Pattern.compile(
            "(?m)(session owned by |Server in use by )(?!<)[^\\r\\n\"\\\\]+?(?=\\. Confirm| \\(Error code|[\"\\\\\\r\\n]|$)");
    private static final Pattern CONTENT_URI = Pattern.compile("(?i)(content://[A-Za-z0-9._-]+/)[^\\s\"'<>]+");

    private LogRedactor() {
    }

    public static String redact(String text, Collection<String> extraSecrets) {
        if (text == null) {
            return null;
        }
        // §REVIEW-1224 S4-4：跟桌面 client（logredactor.cpp）同樣的三組規則與順序。金鑰欄位與 token 要在名稱之前：
        // 名稱剛好是值的一小段時會把值切開，後面就只遮得到前半段
        String masked = redactKeyFields(text);
        masked = redactTokenFields(masked);
        // §LOGDROP：名稱先遮。電腦名稱若剛好是一組公開 IP，要整段換成 <redacted>。
        masked = redactSecrets(masked, extraSecrets);
        masked = redactHomeDirNames(masked);
        masked = SESSION_OWNER.matcher(masked).replaceAll("$1<device>");
        masked = CONTENT_URI.matcher(masked).replaceAll("$1<redacted>");
        masked = redactStructured(masked);
        return redactEmails(masked);
    }

    /**
     * 一個檔名寫進 log 的樣子，例如 {@code ext=.mp4 name_len=12}（跟主機的 loggable::file() 同樣的格式；長度是 UTF-8 位元組數）。
     */
    public static String describeFile(String name) {
        if (name == null) {
            return "ext=other name_len=0";
        }
        String base = name.substring(Math.max(name.lastIndexOf('/'), name.lastIndexOf('\\')) + 1);
        int dot = base.lastIndexOf('.');
        String ext = dot > 0 ? base.substring(dot + 1).toLowerCase(Locale.ROOT) : "";
        return "ext=" + (ext.matches("[a-z0-9]{1,5}") ? "." + ext : "other")
                + " name_len=" + base.getBytes(StandardCharsets.UTF_8).length;
    }

    // §LOG-KEYFIELD：請求網址裡的金鑰欄位與配對的握手資料。清單跟桌面 client、主機端 print_req() 一樣，要一起改。
    private static String redactKeyFields(String text) {
        return KEY_FIELD.matcher(text).replaceAll("$1<redacted>");
    }

    // §REPORT-TOKEN：token／query_id 超過 8 個字元的截成前 8 碼加「…」，其餘（Authorization、Bearer、api_key…）整個值換掉。
    private static String redactTokenFields(String text) {
        String out = AUTH_HEADER.matcher(text).replaceAll("$1<redacted>");
        out = BEARER.matcher(out).replaceAll("$1<redacted>");
        out = FULL_FIELD.matcher(out).replaceAll("$1<redacted>");
        return PREFIX_FIELD.matcher(out).replaceAll("$1\u2026");
    }

    // 使用者目錄的名稱（C:/Users/<名稱>、/home/<名稱>）。Windows 的名稱可以有空白，/home/ 的不會
    private static String redactHomeDirNames(String text) {
        String out = WINDOWS_HOME.matcher(text).replaceAll("$1<redacted>");
        return UNIX_HOME.matcher(out).replaceAll("$1<redacted>");
    }

    // §LOGDROP：MAC 也是多組十六進位加冒號。先遮 MAC，否則會整段變成 <ipv6>，前三組就留不住。
    private static String redactStructured(String text) {
        StringBuilder out = new StringBuilder(text.length());
        int i = 0;
        int n = text.length();
        while (i < n) {
            char c = text.charAt(i);
            if (isHex(c)) {
                int mac = macEnd(text, i);
                if (mac > i) {
                    out.append(maskMac(text.substring(i, mac)));
                    i = mac;
                    continue;
                }
                int v6 = ipv6End(text, i);
                if (v6 > i) {
                    out.append(ipv6Replacement(text.substring(i, v6)));
                    i = v6;
                    continue;
                }
                if (isDigit(c)) {
                    int v4 = matchIpv4(text, i, true);
                    if (v4 > i) {
                        out.append(maskIpv4(text.substring(i, v4)));
                        i = v4;
                        continue;
                    }
                }
            } else if (c == ':') {
                int v6 = ipv6End(text, i);
                if (v6 > i) {
                    out.append(ipv6Replacement(text.substring(i, v6)));
                    i = v6;
                    continue;
                }
            }
            out.append(c);
            i++;
        }
        return out.toString();
    }

    private static String ipv6Replacement(String token) {
        int scope = token.indexOf('%');
        String address = scope < 0 ? token : token.substring(0, scope);
        // §LOGDROP：::1 是本機迴圈，不是外洩位址。scope 只標介面，一樣留著。
        if ("::1".equals(address)) {
            return token;
        }
        return "<ipv6>";
    }

    private static int macEnd(String text, int start) {
        int n = text.length();
        if (start + 17 > n || !isHex(text.charAt(start))) {
            return -1;
        }
        char sep = text.charAt(start + 2);
        if (sep != ':' && sep != '-') {
            return -1;
        }
        if (start > 0) {
            char prev = text.charAt(start - 1);
            if (isHex(prev)) {
                return -1;
            }
            // §REVIEW-1215 R042：前一個字元是同一種分隔符時，只有「它前面還有一組完整位址」
            // （例如 aa:bb:cc 的中段）才算同一串。原本一律拒絕，連 `mac:aa:bb:...`、`x-aa-bb-...`
            // 這種標籤／前綴緊接位址的寫法都遮不到，後三組位址就原樣留在 log 裡。
            if (prev == sep && start >= 4 && text.charAt(start - 4) == sep
                    && isHex(text.charAt(start - 3)) && isHex(text.charAt(start - 2))) {
                return -1;
            }
        }
        for (int group = 0; group < 6; group++) {
            int at = start + group * 3;
            if (!isHex(text.charAt(at)) || !isHex(text.charAt(at + 1))) {
                return -1;
            }
            if (group < 5 && text.charAt(at + 2) != sep) {
                return -1;
            }
        }
        int end = start + 17;
        if (end < n) {
            char next = text.charAt(end);
            if (isHex(next) || next == sep) {
                return -1;
            }
        }
        return end;
    }

    private static String maskMac(String token) {
        char sep = token.charAt(2);
        return token.substring(0, 8) + sep + "xx" + sep + "xx" + sep + "xx";
    }

    private static int ipv6End(String text, int start) {
        int n = text.length();
        if (start >= n) {
            return -1;
        }
        // §LOGDROP：Class::method 這種堆疊也有兩個冒號。緊貼識別字時不是 IPv6。
        if (start > 0) {
            char prev = text.charAt(start - 1);
            if (isIdent(prev) || prev == ':') {
                return -1;
            }
        }
        int i = start;
        int colons = 0;
        int groups = 0;
        boolean compressed = false;
        boolean hexLetter = false;
        char first = text.charAt(i);
        if (first == ':') {
            if (i + 1 >= n || text.charAt(i + 1) != ':') {
                return -1;
            }
            compressed = true;
            colons = 2;
            i += 2;
            if (i < n && text.charAt(i) == ':') {
                return -1;
            }
        } else if (!isHex(first)) {
            return -1;
        }

        if (i < n && text.charAt(i) != '%') {
            while (i < n) {
                if (isDigit(text.charAt(i)) && colons > 0 && i > start && text.charAt(i - 1) == ':') {
                    int v4 = matchIpv4(text, i, false);
                    if (v4 > i && ipv6TailBoundary(text, v4)) {
                        // IPv4 尾是 32 位元，算兩組。
                        groups += 2;
                        i = v4;
                        break;
                    }
                }
                int digits = 0;
                boolean letter = false;
                while (i < n && digits < 4 && isHex(text.charAt(i))) {
                    if (isHexLetter(text.charAt(i))) {
                        letter = true;
                    }
                    digits++;
                    i++;
                }
                if (digits == 0) {
                    if (compressed && i > start && text.charAt(i - 1) == ':') {
                        break;
                    }
                    return -1;
                }
                if (i < n && isHex(text.charAt(i))) {
                    return -1;
                }
                if (letter) {
                    hexLetter = true;
                }
                groups++;
                if (i < n && text.charAt(i) == ':') {
                    if (i + 1 < n && text.charAt(i + 1) == ':') {
                        if (compressed) {
                            return -1;
                        }
                        compressed = true;
                        colons += 2;
                        i += 2;
                        if (i < n && text.charAt(i) == ':') {
                            return -1;
                        }
                        if (i >= n) {
                            break;
                        }
                        continue;
                    }
                    if (i + 1 >= n) {
                        return -1;
                    }
                    colons++;
                    i++;
                    continue;
                }
                break;
            }
        }

        if (colons < 2) {
            return -1;
        }
        // §LOGDROP：不滿八組、又沒有 :: 的十六進位不是 IPv6。八組但全是數字也不是要遮的位址。
        if (!compressed) {
            if (groups != 8 || !hexLetter) {
                return -1;
            }
        } else if (groups > 7) {
            return -1;
        }
        // §LOGDROP：logcat 的 12:34:56 沒有 a–f、也沒有 ::。再擋一次純時間，避免以後放寬時誤傷。
        if (isClockTime(text.substring(start, i))) {
            return -1;
        }
        if (i < n && text.charAt(i) == '%') {
            int scope = i + 1;
            int j = scope;
            while (j < n && isScopeChar(text.charAt(j))) {
                j++;
            }
            if (j == scope) {
                return -1;
            }
            i = j;
        }
        if (i < n) {
            char next = text.charAt(i);
            if (isHex(next) || next == ':') {
                return -1;
            }
            // §LOGDROP：句點可以當結尾。點後面還有數字就是更長的點分字串，不要從中間切。
            if (next == '.' && i + 1 < n && isDigit(text.charAt(i + 1))) {
                return -1;
            }
        }
        if (i <= start) {
            return -1;
        }
        return i;
    }

    private static boolean ipv6TailBoundary(String text, int end) {
        if (end >= text.length()) {
            return true;
        }
        char after = text.charAt(end);
        if (after == '%') {
            return true;
        }
        if (after == '.') {
            return end + 1 >= text.length() || !isDigit(text.charAt(end + 1));
        }
        return !isHex(after) && after != ':';
    }

    private static boolean isClockTime(String token) {
        return token.matches("\\d{1,2}:\\d{2}:\\d{2}");
    }

    // §LOGDROP：前後若還黏著數字或點，多半是版號或更長的數字，不是一組 IP。
    private static int matchIpv4(String text, int start, boolean checkBefore) {
        int n = text.length();
        if (start >= n || !isDigit(text.charAt(start))) {
            return -1;
        }
        if (checkBefore && start > 0) {
            char prev = text.charAt(start - 1);
            if (isDigit(prev) || prev == '.') {
                return -1;
            }
        }
        int i = start;
        for (int group = 0; group < 4; group++) {
            if (i >= n || !isDigit(text.charAt(i))) {
                return -1;
            }
            int value = 0;
            int digits = 0;
            while (i < n && isDigit(text.charAt(i))) {
                if (digits == 3) {
                    return -1;
                }
                value = value * 10 + (text.charAt(i) - '0');
                digits++;
                i++;
            }
            if (digits == 0 || value > 255) {
                return -1;
            }
            if (group < 3) {
                if (i >= n || text.charAt(i) != '.') {
                    return -1;
                }
                i++;
            }
        }
        if (i < n) {
            char next = text.charAt(i);
            if (isDigit(next)) {
                return -1;
            }
            // §REVIEW-1213 M10：句尾的句點（「連 192.168.1.5. 失敗」）原本讓整段不遮。
            // 只有「點後面接數字」（像第五組數字、版本號）才不算 IPv4。
            if (next == '.' && i + 1 < n && isDigit(text.charAt(i + 1))) {
                return -1;
            }
        }
        return i;
    }

    private static String maskIpv4(String token) {
        String[] parts = token.split("\\.", -1);
        if (parts.length != 4) {
            return "<ip>";
        }
        int[] value = new int[4];
        try {
            for (int i = 0; i < 4; i++) {
                value[i] = Integer.parseInt(parts[i]);
            }
        } catch (NumberFormatException error) {
            return "<ip>";
        }
        if (value[0] == 127 || (value[0] == 0 && value[1] == 0 && value[2] == 0 && value[3] == 0)) {
            return token;
        }
        boolean local = value[0] == 10
                || (value[0] == 172 && value[1] >= 16 && value[1] <= 31)
                || (value[0] == 192 && value[1] == 168)
                || (value[0] == 100 && value[1] >= 64 && value[1] <= 127)
                || (value[0] == 169 && value[1] == 254);
        if (local) {
            return parts[0] + "." + parts[1] + ".x.x";
        }
        return "<ip>";
    }

    // §LOGDROP：minSdk 26 的 Matcher.appendReplacement 只吃 StringBuffer，StringBuilder 要 API 34。
    private static String redactEmails(String text) {
        Matcher matcher = EMAIL.matcher(text);
        StringBuffer buffer = new StringBuffer(text.length());
        while (matcher.find()) {
            matcher.appendReplacement(buffer, Matcher.quoteReplacement("<email>"));
        }
        matcher.appendTail(buffer);
        return buffer.toString();
    }

    // §STREAM-ID：32 字元集（不含 0／O／1／I）。電腦名稱當子字串時會把編號遮掉，這兩個位置要跳過。
    private static boolean streamIdChar(char c) {
        if (c >= '2' && c <= '9') {
            return true;
        }
        return c >= 'A' && c <= 'Z' && c != 'I' && c != 'O';
    }

    private static boolean streamIdAt(String text, int at) {
        if (at < 0 || at + 12 > text.length()) {
            return false;
        }
        for (int k = 0; k < 12; k++) {
            if (!streamIdChar(text.charAt(at + k))) {
                return false;
            }
        }
        return at + 12 == text.length() || !streamIdChar(text.charAt(at + 12));
    }

    private static final class StreamSpan {
        final int begin;
        final int end;

        StreamSpan(int begin, int end) {
            this.begin = begin;
            this.end = end;
        }
    }

    private static ArrayList<StreamSpan> streamIdSpans(String text) {
        ArrayList<StreamSpan> spans = new ArrayList<StreamSpan>();
        for (int i = 0; i < text.length();) {
            int eol = text.indexOf('\n', i);
            int lineEnd = eol < 0 ? text.length() : eol;
            String line = text.substring(i, lineEnd);
            if (line.indexOf("[VIPLE-STREAM-ID]") >= 0) {
                int p = 0;
                while (p < line.length()) {
                    int at = line.indexOf("id=", p);
                    if (at < 0) {
                        break;
                    }
                    if (streamIdAt(text, i + at + 3)) {
                        spans.add(new StreamSpan(i + at + 3, i + at + 3 + 12));
                    }
                    p = at + 3;
                }
            } else if (line.startsWith("# streams:")) {
                int j = line.indexOf(':');
                if (j >= 0) {
                    j++;
                    while (j < line.length()) {
                        while (j < line.length() && (line.charAt(j) == ' ' || line.charAt(j) == ',')) {
                            j++;
                        }
                        if (streamIdAt(text, i + j)) {
                            spans.add(new StreamSpan(i + j, i + j + 12));
                        }
                        while (j < line.length() && line.charAt(j) != ',' && line.charAt(j) != ' ') {
                            j++;
                        }
                    }
                }
            }
            if (eol < 0) {
                break;
            }
            i = eol + 1;
        }
        return spans;
    }

    private static boolean spanOverlaps(ArrayList<StreamSpan> spans, int begin, int end) {
        for (int i = 0; i < spans.size(); i++) {
            StreamSpan sp = spans.get(i);
            if (begin < sp.end && end > sp.begin) {
                return true;
            }
        }
        return false;
    }

    private static String redactSecrets(String text, Collection<String> extraSecrets) {
        if (extraSecrets == null || extraSecrets.isEmpty() || text.isEmpty()) {
            return text;
        }
        ArrayList<String> secrets = new ArrayList<String>();
        for (String secret : extraSecrets) {
            // §LOGDROP：短於 3 的字會把內文打散，不遮。
            if (secret != null && secret.length() >= 3) {
                secrets.add(secret);
            }
        }
        if (secrets.isEmpty()) {
            return text;
        }
        // §LOGDROP：短名稱先換的話，長名稱會被切碎，電腦名稱就留在 log 裡。
        secrets.sort((left, right) -> Integer.compare(right.length(), left.length()));
        ArrayList<StreamSpan> protectedSpans = streamIdSpans(text);
        int n = text.length();
        boolean[] taken = new boolean[n];
        int[] endAt = new int[n];
        Arrays.fill(endAt, -1);
        ArrayList<Integer> starts = new ArrayList<Integer>();
        for (int s = 0; s < secrets.size(); s++) {
            String secret = secrets.get(s);
            int from = 0;
            while (from <= n - secret.length()) {
                int idx = indexOfIgnoreCase(text, secret, from);
                if (idx < 0) {
                    break;
                }
                int end = idx + secret.length();
                // §STREAM-ID：名稱若是編號的一段，這一段留著，編號才對得起來。
                if (spanOverlaps(protectedSpans, idx, end)) {
                    from = idx + 1;
                    continue;
                }
                // §LOG-SHORT-NAME：短名稱只遮整詞，不然一般單字會從中間被挖掉，還能反推出名稱
                if (secret.length() < 6 && !wordBounded(text, idx, end)) {
                    from = idx + 1;
                    continue;
                }
                if (!rangeTaken(taken, idx, end)) {
                    for (int k = idx; k < end; k++) {
                        taken[k] = true;
                    }
                    endAt[idx] = end;
                    starts.add(idx);
                    from = end;
                } else {
                    from = idx + 1;
                }
            }
        }
        if (starts.isEmpty()) {
            return text;
        }
        Collections.sort(starts);
        StringBuilder out = new StringBuilder(n);
        int cursor = 0;
        for (int s = 0; s < starts.size(); s++) {
            int at = starts.get(s);
            if (at < cursor) {
                continue;
            }
            out.append(text, cursor, at);
            out.append("<redacted>");
            cursor = endAt[at];
        }
        out.append(text, cursor, n);
        return out.toString();
    }

    // 只看 ASCII 英數：中文、底線、標點都算詞界，寧可多遮
    private static boolean wordBounded(String text, int begin, int end) {
        return (begin == 0 || !isAsciiAlnum(text.charAt(begin - 1)) || !isAsciiAlnum(text.charAt(begin)))
                && (end >= text.length() || !isAsciiAlnum(text.charAt(end)) || !isAsciiAlnum(text.charAt(end - 1)));
    }

    private static boolean isAsciiAlnum(char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    }

    private static boolean rangeTaken(boolean[] taken, int start, int end) {
        for (int i = start; i < end; i++) {
            if (taken[i]) {
                return true;
            }
        }
        return false;
    }

    private static int indexOfIgnoreCase(String text, String needle, int from) {
        int last = text.length() - needle.length();
        for (int i = from; i <= last; i++) {
            if (text.regionMatches(true, i, needle, 0, needle.length())) {
                return i;
            }
        }
        return -1;
    }

    private static boolean isDigit(char c) {
        return c >= '0' && c <= '9';
    }

    private static boolean isHexLetter(char c) {
        return (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    private static boolean isHex(char c) {
        return isDigit(c) || isHexLetter(c);
    }

    private static boolean isIdent(char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || isDigit(c) || c == '_';
    }

    private static boolean isScopeChar(char c) {
        return isIdent(c) || c == '.' || c == '-' || c == '~';
    }
}
