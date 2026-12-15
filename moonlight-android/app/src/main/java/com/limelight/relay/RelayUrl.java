package com.limelight.relay;

/**
 * §REVIEW-1213 M7：relay 位址解析與明文政策（RelayClient 兩處、RelayTcpTunnel 一處原本各寫一份）。
 *
 * <p>relay 的 /launch 路徑把 rikey／rikeyid 放在 query string，註冊訊息帶 psk_hash；走 ws://
 * （或沒寫 scheme）時這些都是明文。所以明文只允許連到本機、私有網段、link-local、
 * CGNAT（100.64.0.0/10，Tailscale 用這段）與 IPv6 ULA／link-local 的字面位址；公網位址與主機名稱
 * （localhost 除外）一律要 wss://。
 *
 * <p>另外修掉 URL 帶結尾斜線或路徑（例如 {@code wss://relay.example.com/ws}）時，路徑被當成主機名稱的問題。
 */
public final class RelayUrl {
    public final boolean useTls;
    public final String host;
    public final int port;

    private RelayUrl(boolean useTls, String host, int port) {
        this.useTls = useTls;
        this.host = host;
        this.port = port;
    }

    /** 解析 relay 設定字串；格式不對回 null。 */
    public static RelayUrl parse(String relayUrl) {
        if (relayUrl == null) {
            return null;
        }
        String raw = relayUrl.trim();
        boolean useTls;
        String lower = raw.toLowerCase(java.util.Locale.ROOT);
        if (lower.startsWith("wss://")) {
            useTls = true;
            raw = raw.substring(6);
        } else if (lower.startsWith("ws://")) {
            useTls = false;
            raw = raw.substring(5);
        } else {
            useTls = false;
        }

        // 去掉路徑、query、fragment（host 之後第一個 / ? #）
        int cut = raw.length();
        for (char c : new char[]{'/', '?', '#'}) {
            int idx = raw.indexOf(c);
            if (idx >= 0 && idx < cut) {
                cut = idx;
            }
        }
        raw = raw.substring(0, cut);
        if (raw.isEmpty()) {
            return null;
        }

        int defaultPort = useTls ? 443 : 9999;
        String host;
        int port = defaultPort;
        if (raw.startsWith("[")) {
            // IPv6 字面值：[addr] 或 [addr]:port
            int end = raw.indexOf(']');
            if (end < 0) {
                return null;
            }
            host = raw.substring(1, end);
            String rest = raw.substring(end + 1);
            if (rest.startsWith(":")) {
                port = parsePort(rest.substring(1), defaultPort);
            } else if (!rest.isEmpty()) {
                return null;
            }
        } else {
            int colonIdx = raw.lastIndexOf(':');
            if (colonIdx > 0 && raw.indexOf(':') == colonIdx) {
                host = raw.substring(0, colonIdx);
                port = parsePort(raw.substring(colonIdx + 1), defaultPort);
            } else if (colonIdx > 0) {
                // 多個冒號又沒有中括號：當成 IPv6 字面值、沒有埠
                host = raw;
            } else {
                host = raw;
            }
        }
        if (host.isEmpty() || port <= 0 || port > 65535) {
            return null;
        }
        return new RelayUrl(useTls, host, port);
    }

    private static int parsePort(String s, int fallback) {
        try {
            return Integer.parseInt(s);
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    /**
     * 明文（ws://）可不可以連這個主機。只看字面值、不做 DNS：解析一次判斷、連線時再解析一次，
     * 中間結果可以被換掉（DNS rebinding），而且要跟 Qt 端 RelayWs::plainWsAllowed（relaywsframe.h）
     * 的政策一致。主機名稱只認 localhost，其他名稱一律要 wss://。
     */
    public boolean plaintextAllowed() {
        return useTls || plainWsAllowed(host);
    }

    /** 本機、私有網段、link-local、CGNAT（Tailscale）、IPv6 ULA／link-local 的字面位址。 */
    public static boolean plainWsAllowed(String hostIn) {
        if (hostIn == null) {
            return false;
        }
        String host = hostIn.toLowerCase(java.util.Locale.ROOT);
        if (host.length() >= 2 && host.startsWith("[") && host.endsWith("]")) {
            host = host.substring(1, host.length() - 1);
        }
        if (host.equals("localhost") || host.equals("::1")) {
            return true;
        }
        if (host.indexOf(':') >= 0) {
            // fe80::/10（link-local）與 fc00::/7（ULA）
            if (host.length() >= 4 && host.startsWith("fe")) {
                char c = host.charAt(2);
                if (c == '8' || c == '9' || c == 'a' || c == 'b') {
                    return true;
                }
            }
            return host.startsWith("fc") || host.startsWith("fd");
        }
        int[] parts = new int[4];
        int idx = 0;
        int digits = 0;
        for (int i = 0; i <= host.length(); i++) {
            if (i == host.length() || host.charAt(i) == '.') {
                if (digits == 0 || idx >= 4) {
                    return false;
                }
                idx++;
                digits = 0;
                continue;
            }
            char ch = host.charAt(i);
            if (idx >= 4 || ch < '0' || ch > '9' || digits == 3) {
                return false;
            }
            // §REVIEW-1215 R092：拒收前導零（"010.0.0.1"），和 Qt 端 relaywsframe.h 的規則一致：有的解析器把前導零當八進位，
            // 放行的與實際連到的可能不是同一個位址
            if (digits >= 1 && parts[idx] == 0) {
                return false;
            }
            parts[idx] = parts[idx] * 10 + (ch - '0');
            if (parts[idx] > 255) {
                return false;
            }
            digits++;
        }
        if (idx != 4) {
            return false;
        }
        return parts[0] == 127 || parts[0] == 10
                || (parts[0] == 172 && parts[1] >= 16 && parts[1] <= 31)
                || (parts[0] == 192 && parts[1] == 168)
                || (parts[0] == 169 && parts[1] == 254)
                || (parts[0] == 100 && parts[1] >= 64 && parts[1] <= 127);  // CGNAT／Tailscale
    }

    /** 給錯誤訊息用的 scheme 字串。 */
    public String scheme() {
        return useTls ? "wss" : "ws";
    }
}
