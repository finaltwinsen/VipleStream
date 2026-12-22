/**
 * VipleStream: 中繼隧道 peer UUID 宣告（純 Java，不需要 Android）。
 *
 * client 在 /launch、/resume 的 query string 多帶 `viplerelay_tunnels=<tcp peer uuid>`，宣告這一場
 * 實際開 TCP 中繼隧道用的 peer UUID。Android 只有 TCP 隧道，所以只宣告那一個。UUID 在送出開場
 * 請求前先產生，之後 RelayTcpTunnel 整場沿用（重連訊息也一樣）；每次新的 /launch、/resume 嘗試
 * （換路備援、resume 改 launch 重試、下一場）都重新產生並在新請求裡重新宣告。
 */
package com.limelight.relay;

import java.security.SecureRandom;

public final class RelayTunnelPeers {
    public static final String PARAM_NAME = "viplerelay_tunnels";
    /** 隨機碼長度（十六進位字元）。主機只憑這個值認人，要長到猜不中。 */
    public static final int RANDOM_CHARS = 16;
    public static final int MAX_PEERS = 4;
    public static final int MAX_PEER_LEN = 64;
    public static final int MAX_PARAM_LEN = 256;

    private RelayTunnelPeers() {}

    public static boolean validId(String id) {
        if (id == null || id.isEmpty() || id.length() > MAX_PEER_LEN) {
            return false;
        }
        for (int i = 0; i < id.length(); i++) {
            char c = id.charAt(i);
            boolean ok = (c >= '0' && c <= '9')
                    || (c >= 'a' && c <= 'z')
                    || (c >= 'A' && c <= 'Z')
                    || c == '.' || c == '_' || c == '-';
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    /** <prefix>-<server uuid 前 8 碼>-<16 個十六進位隨機碼>；字元集與主機端解析一致。 */
    public static String makeUuid(String prefix, String serverUuid, String randomHex) {
        StringBuilder server = new StringBuilder();
        if (serverUuid != null) {
            for (int i = 0; i < serverUuid.length() && server.length() < 8; i++) {
                char c = serverUuid.charAt(i);
                boolean ok = (c >= '0' && c <= '9')
                        || (c >= 'a' && c <= 'z')
                        || (c >= 'A' && c <= 'Z')
                        || c == '.' || c == '_' || c == '-';
                if (ok) {
                    server.append(c);
                }
            }
        }
        StringBuilder rnd = new StringBuilder();
        if (randomHex != null) {
            for (int i = 0; i < randomHex.length() && rnd.length() < RANDOM_CHARS; i++) {
                char c = randomHex.charAt(i);
                if (c >= 'A' && c <= 'F') {
                    c = (char) (c - 'A' + 'a');
                }
                if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
                    rnd.append(c);
                }
            }
        }
        while (rnd.length() < RANDOM_CHARS) {
            rnd.append('0');
        }
        return prefix + "-" + server + "-" + rnd;
    }

    public static String makeTcpUuid(String serverUuid, String randomHex) {
        return makeUuid("tunnel", serverUuid, randomHex);
    }

    /** 逗號分隔的宣告值；不合法的 peer 省略，全部不合回空字串。 */
    public static String declarationValue(String... peers) {
        if (peers == null) {
            return "";
        }
        StringBuilder out = new StringBuilder();
        int count = 0;
        for (String p : peers) {
            if (!validId(p) || count >= MAX_PEERS) {
                continue;
            }
            if (out.length() > 0) {
                out.append(',');
            }
            out.append(p);
            count++;
        }
        String value = out.toString();
        return value.length() <= MAX_PARAM_LEN ? value : "";
    }

    /** 把 viplerelay_tunnels=... 接在完整路徑（可能已有 '?'）後面。 */
    public static String appendToPath(String path, String... peers) {
        String value = declarationValue(peers);
        if (value.isEmpty()) {
            return path;
        }
        return path + (path.indexOf('?') >= 0 ? "&" : "?") + PARAM_NAME + "=" + value;
    }

    /** 給 query 片段用（原本已是 query string）：回傳不含開頭 '&' 的 `viplerelay_tunnels=...`，沒有時回空字串。 */
    public static String queryParam(String... peers) {
        String value = declarationValue(peers);
        return value.isEmpty() ? "" : PARAM_NAME + "=" + value;
    }

    public static String randomHex(int chars) {
        byte[] bytes = new byte[(chars + 1) / 2];
        new SecureRandom().nextBytes(bytes);
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) {
            sb.append(String.format("%02x", b & 0xFF));
        }
        return sb.substring(0, chars);
    }

    public static String logId(String id) {
        if (id == null || id.isEmpty()) {
            return "-";
        }
        if (id.length() <= 8) {
            return id;
        }
        int dash = id.indexOf('-');
        // 前綴加隨機碼最後 4 碼：前 8 碼對每一條隧道都一樣、看不出是誰
        return id.substring(0, dash < 0 ? 6 : Math.min(dash, 6)) + "~" + id.substring(id.length() - 4);
    }
}
