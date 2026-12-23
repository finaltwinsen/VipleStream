/**
 * VipleStream: Relay Client
 * Synchronous WebSocket client for querying the signaling relay server.
 * Provides lookup (STUN endpoint discovery) and HTTP proxy (relay-forwarded GET).
 * Ported from the PC/Qt version (relaylookup.cpp).
 */
package com.limelight.relay;

import android.util.Log;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.security.MessageDigest;
import java.security.PrivateKey;
import java.security.SecureRandom;
import java.security.Signature;
import java.security.cert.X509Certificate;
import java.util.function.BooleanSupplier;

import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

import org.json.JSONObject;

import com.limelight.LimeLog;
import com.limelight.nvstream.http.LimelightCryptoProvider;

public class RelayClient {

    private static final String TAG = "RelayClient";

    // 結束 app：連上中繼與主機的每一步最多等多久、送出 /cancel 後最多等多久（中繼代理讓主機收 30 秒，要比它長；
    // 桌面 RelayLookup::quitApp 也是 35 秒）、最後問一次狀態的逾時（同輪詢）
    private static final int QUIT_SETUP_TIMEOUT_MS = 10000;
    private static final int QUIT_TIMEOUT_MS = 35000;
    private static final int QUIT_CONFIRM_TIMEOUT_MS = 8000;

    public static class LookupResult {
        public boolean success;
        public String stunIp;
        public int stunPort;
        public String natType;
    }

    /**
     * Query the relay for a server's STUN endpoint.
     */
    public static LookupResult lookup(String relayUrl, String psk,
                                      String serverUuid, int timeoutMs) {
        LookupResult result = new LookupResult();
        if (relayUrl == null || relayUrl.isEmpty() ||
                serverUuid == null || serverUuid.isEmpty()) {
            return result;
        }

        Socket sock = null;
        try {
            // Parse URL
            // §REVIEW-1213 M7：解析集中到 RelayUrl（也修掉結尾斜線／路徑被當成主機名稱）；
            // 明文 ws:// 只准連本機／私有網段／CGNAT，公網一律要 wss://——/launch 的
            // rikey 在 query string、註冊帶 psk_hash，明文會被路徑上的人拿到。
            RelayUrl parsed = RelayUrl.parse(relayUrl);
            if (parsed == null) {
                Log.w(TAG, "Invalid relay URL");
                return result;
            }
            if (!parsed.plaintextAllowed()) {
                Log.w(TAG, "Refusing plaintext ws:// relay on a public address; use wss://");
                return result;
            }
            boolean useTls = parsed.useTls;
            String host = parsed.host;
            int port = parsed.port;

            Log.i(TAG, "Looking up server " + serverUuid.substring(0, Math.min(8, serverUuid.length()))
                    + ".. via " + (useTls ? "wss" : "ws") + "://" + host + ":" + port);

            // Connect
            if (useTls) {
                // §REVIEW-1103：改走系統信任庫＋主機名稱驗證，自簽 relay 改用釘選（RelayTls），不再全部信任。
                sock = RelayTls.connect(host, port, timeoutMs);
            } else {
                sock = new Socket();
                sock.setSoTimeout(timeoutMs);
                sock.connect(new InetSocketAddress(host, port), timeoutMs);
            }

            InputStream in = sock.getInputStream();
            OutputStream out = sock.getOutputStream();

            // WebSocket handshake
            byte[] wsKeyBytes = new byte[16];
            new SecureRandom().nextBytes(wsKeyBytes);
            String wsKey = android.util.Base64.encodeToString(wsKeyBytes, android.util.Base64.NO_WRAP);

            String httpReq = "GET / HTTP/1.1\r\n" +
                    "Host: " + host + "\r\n" +
                    "Upgrade: websocket\r\n" +
                    "Connection: Upgrade\r\n" +
                    "Sec-WebSocket-Key: " + wsKey + "\r\n" +
                    "Sec-WebSocket-Version: 13\r\n" +
                    "\r\n";
            out.write(httpReq.getBytes("UTF-8"));
            out.flush();

            // Read handshake response until \r\n\r\n
            String hsResp = readUntilHeaderEnd(in, timeoutMs);
            // §REVIEW-1215 R041：原本只看 contains("101")，403/500 回應的 Content-Length 等字串含 101 就會誤判成功；
            // 改成只看狀態列是不是 101（不驗 Sec-WebSocket-Accept，理由見 isValidWebSocketHandshake）。
            if (!isValidWebSocketHandshake(hsResp, wsKey)) {
                Log.w(TAG, "WS handshake failed");
                return result;
            }
            Log.i(TAG, "WS handshake OK");

            // Register with unique UUID
            String clientUuid = "client-" + serverUuid.substring(0, Math.min(8, serverUuid.length()))
                    + "-" + randomHex(6);

            String pskHash = computePskHash(psk, clientUuid);

            JSONObject regMsg = new JSONObject();
            regMsg.put("type", "register");
            regMsg.put("uuid", clientUuid);
            regMsg.put("role", "client");
            regMsg.put("psk_hash", pskHash);
            out.write(wsFrameMasked(regMsg.toString().getBytes("UTF-8")));
            out.flush();

            // Read register response
            String regResp = wsRead(in, timeoutMs);
            if (regResp == null || !regResp.contains("registered")) {
                Log.w(TAG, "Registration failed");
                return result;
            }
            Log.i(TAG, "Registered OK, sending lookup");

            // Send lookup
            JSONObject lookupMsg = new JSONObject();
            lookupMsg.put("type", "lookup");
            lookupMsg.put("target_uuid", serverUuid);
            out.write(wsFrameMasked(lookupMsg.toString().getBytes("UTF-8")));
            out.flush();

            // Read lookup response (skip non-lookup messages)
            JSONObject obj = null;
            for (int attempt = 0; attempt < 5; attempt++) {
                String resp = wsRead(in, timeoutMs);
                if (resp == null || resp.isEmpty()) {
                    Log.w(TAG, "Lookup timeout");
                    return result;
                }
                obj = new JSONObject(resp);
                String msgType = obj.optString("type", "");
                if ("lookup_result".equals(msgType)) {
                    break;
                }
                Log.i(TAG, "Skipping non-lookup message: " + msgType);
            }

            if (obj != null && "lookup_result".equals(obj.optString("type", ""))
                    && !obj.has("error")) {
                result.success = true;
                result.stunIp = obj.optString("stun_ip", "");
                result.stunPort = obj.optInt("stun_port", 0);
                result.natType = obj.optString("nat_type", "");

                if (!result.stunIp.isEmpty()) {
                    Log.i(TAG, "Found server: " + result.stunIp + ":" + result.stunPort
                            + " (NAT: " + result.natType + ")");
                } else {
                    Log.i(TAG, "Server online (no STUN endpoint, relay-only mode)");
                }
            } else {
                String error = obj != null ? obj.optString("error", "unknown") : "no response";
                Log.w(TAG, "Server not found: " + error);
            }

        } catch (Exception e) {
            Log.w(TAG, "Lookup failed: " + e.getMessage());
        } finally {
            closeQuietly(sock);
        }

        return result;
    }

    /**
     * Proxy an HTTP GET request to a server through the relay.
     * §RELAY-AUTH：crypto 是這台 client 的配對身分，用來對請求簽章（server 端說明見 Sunshine/src/relay_auth.h）；
     * 新版 host 只接受附上已配對 client 簽章的 /applist、/launch、/resume、/cancel 與完整 /serverinfo。
     */
    public static String httpProxy(String relayUrl, String psk,
                                   String serverUuid, String path, int timeoutMs,
                                   LimelightCryptoProvider crypto) {
        return httpProxy(relayUrl, psk, serverUuid, path, timeoutMs, crypto, null);
    }

    /**
     * §T59：outTlsVerified（選填）在回應成功時寫入這條 relay 連線是不是通過 RelayTls 驗證的 wss。
     */
    public static String httpProxy(String relayUrl, String psk,
                                   String serverUuid, String path, int timeoutMs,
                                   LimelightCryptoProvider crypto, boolean[] outTlsVerified) {
        return httpProxy(relayUrl, psk, serverUuid, path, timeoutMs, timeoutMs, crypto, outTlsVerified, null);
    }

    /**
     * setupTimeoutMs：送出真正的請求之前，每一步（連線、握手、註冊、拿 nonce）最多等多久。
     * maySend（選填）：真的要送出請求的那一刻才問，回 false 就不送、回 null。前面幾步可能花上好幾秒，太早問就不準了。
     */
    private static String httpProxy(String relayUrl, String psk,
                                    String serverUuid, String path, int setupTimeoutMs, int timeoutMs,
                                    LimelightCryptoProvider crypto, boolean[] outTlsVerified,
                                    BooleanSupplier maySend) {
        if (outTlsVerified != null) {
            outTlsVerified[0] = false;
        }
        if (relayUrl == null || relayUrl.isEmpty() ||
                serverUuid == null || serverUuid.isEmpty()) {
            return null;
        }

        Socket sock = null;
        try {
            // Parse URL
            // §REVIEW-1213 M7：解析集中到 RelayUrl（也修掉結尾斜線／路徑被當成主機名稱）；
            // 明文 ws:// 只准連本機／私有網段／CGNAT，公網一律要 wss://——/launch 的
            // rikey 在 query string、註冊帶 psk_hash，明文會被路徑上的人拿到。
            RelayUrl parsed = RelayUrl.parse(relayUrl);
            if (parsed == null) {
                Log.w(TAG, "Invalid relay URL");
                return null;
            }
            if (!parsed.plaintextAllowed()) {
                Log.w(TAG, "Refusing plaintext ws:// relay on a public address; use wss://");
                return null;
            }
            boolean useTls = parsed.useTls;
            String host = parsed.host;
            int port = parsed.port;

            // Connect
            if (useTls) {
                // §REVIEW-1103：改走系統信任庫＋主機名稱驗證，自簽 relay 改用釘選（RelayTls），不再全部信任。
                sock = RelayTls.connect(host, port, setupTimeoutMs);
            } else {
                sock = new Socket();
                sock.setSoTimeout(setupTimeoutMs);
                sock.connect(new InetSocketAddress(host, port), setupTimeoutMs);
            }

            InputStream in = sock.getInputStream();
            OutputStream out = sock.getOutputStream();

            // WS handshake
            byte[] wsKeyBytes = new byte[16];
            new SecureRandom().nextBytes(wsKeyBytes);
            String wsKey = android.util.Base64.encodeToString(wsKeyBytes, android.util.Base64.NO_WRAP);

            String httpReq = "GET / HTTP/1.1\r\n" +
                    "Host: " + host + "\r\n" +
                    "Upgrade: websocket\r\n" +
                    "Connection: Upgrade\r\n" +
                    "Sec-WebSocket-Key: " + wsKey + "\r\n" +
                    "Sec-WebSocket-Version: 13\r\n" +
                    "\r\n";
            out.write(httpReq.getBytes("UTF-8"));
            out.flush();

            String hsResp = readUntilHeaderEnd(in, setupTimeoutMs);
            if (!isValidWebSocketHandshake(hsResp, wsKey)) {
                return null;
            }

            // Register with unique UUID
            String clientUuid = "proxy-" + serverUuid.substring(0, Math.min(8, serverUuid.length()))
                    + "-" + randomHex(6);

            String pskHash = computePskHash(psk, clientUuid);

            JSONObject regMsg = new JSONObject();
            regMsg.put("type", "register");
            regMsg.put("uuid", clientUuid);
            regMsg.put("role", "client");
            regMsg.put("psk_hash", pskHash);
            out.write(wsFrameMasked(regMsg.toString().getBytes("UTF-8")));
            out.flush();

            String regResp = wsRead(in, setupTimeoutMs);
            if (regResp == null || !regResp.contains("registered")) {
                return null;
            }

            // §RELAY-AUTH：先拿 host 發的一次性 nonce（未簽章 /serverinfo 精簡版裡的 VipleRelayNonce），
            // 再用配對私鑰對要送的請求簽章。舊版 host 不發 nonce：照舊送不簽章的請求。
            int infoWaitMs = Math.min(setupTimeoutMs, 10000);
            ProxyResponse info = sendProxy(in, out, serverUuid,
                    "/serverinfo?uniqueid=0123456789ABCDEF", infoWaitMs);
            if (info == null || info.status != 200) {
                return null;
            }
            String nonce = xmlString(info.body, "VipleRelayNonce");
            String finalPath = path;
            if (nonce == null || nonce.isEmpty()) {
                if (path.startsWith("/serverinfo")) {
                    if (outTlsVerified != null) {
                        outTlsVerified[0] = useTls;
                    }
                    return info.body;  // 舊版 host：這份就是完整版
                }
                Log.w(TAG, "[VIPLE-RELAY-AUTH] host did not offer a relay nonce (older host); sending the request unsigned");
            } else {
                if (nonce.length() != 64 || !nonce.matches("[0-9a-f]+")) {
                    Log.w(TAG, "[VIPLE-RELAY-AUTH] host sent a malformed relay nonce");
                    return null;
                }
                String suffix = relayAuthSuffix(crypto, serverUuid, nonce, path);
                if (suffix == null) {
                    Log.w(TAG, "[VIPLE-RELAY-AUTH] unable to sign the relay request");
                    return null;
                }
                finalPath = path + (path.indexOf('?') >= 0 ? "&" : "?") + suffix;
            }

            // 讀取逾時是整條連線共用的，等真正的回應時改成呼叫端給的
            sock.setSoTimeout(timeoutMs);
            if (maySend != null && !maySend.getAsBoolean()) {
                return null;
            }
            ProxyResponse resp = sendProxy(in, out, serverUuid, finalPath, timeoutMs);
            if (resp == null) {
                return null;
            }
            if (resp.status == 401) {
                Log.w(TAG, "[VIPLE-RELAY-AUTH] host rejected the relay request signature");
            }
            if (resp.status == 200) {
                if (outTlsVerified != null) {
                    outTlsVerified[0] = useTls;
                }
                return resp.body;
            }
            return null;

        } catch (Exception e) {
            Log.w(TAG, "httpProxy failed: " + e.getMessage());
        } finally {
            closeQuietly(sock);
        }

        return null;
    }

    /**
     * 經中繼結束主機上正在跑的 app：送 /cancel，再問一次 /serverinfo 確認。只能經中繼連到的主機，
     * NvHTTP.quitApp() 的直連 HTTPS 只會等到逾時。規則同桌面的 RelayLookup::quitApp。不可以在主執行緒呼叫。
     *
     * @param maySend 真的要送出 /cancel 的那一刻才問，回 false 就不送（結果是 FAILED）。主機分不出 /cancel 是哪一場的，
     *                連上中繼的這幾秒裡新場次已經開始的話，送出去會關到新的。
     */
    public static RelayQuit.Result quitApp(String relayUrl, String psk, String serverUuid,
                                           LimelightCryptoProvider crypto, BooleanSupplier maySend) {
        final boolean[] withheld = {false};
        String cancelResp = httpProxy(relayUrl, psk, serverUuid, "/cancel?uniqueid=0123456789ABCDEF",
                QUIT_SETUP_TIMEOUT_MS, QUIT_TIMEOUT_MS, crypto, null, () -> {
                    withheld[0] = !maySend.getAsBoolean();
                    return !withheld[0];
                });
        if (withheld[0]) {
            return RelayQuit.Result.FAILED;
        }
        if (cancelResp == null || cancelResp.isEmpty()) {
            LimeLog.warning("[VIPLE-QUIT] /cancel via relay got no response");
            return RelayQuit.Result.FAILED;
        }
        String info = httpProxy(relayUrl, psk, serverUuid, "/serverinfo?uniqueid=0123456789ABCDEF",
                QUIT_CONFIRM_TIMEOUT_MS, crypto);
        int status = RelayQuit.statusCode(cancelResp);
        int current = RelayQuit.currentGame(info);
        LimeLog.info("[VIPLE-QUIT] /cancel via relay: status=" + (status == RelayQuit.UNKNOWN ? "?" : status)
                + ", serverinfo " + (info == null || info.isEmpty() ? "unavailable" : "ok")
                + ", current game " + (current == RelayQuit.UNKNOWN ? "?" : current));
        return RelayQuit.judge(cancelResp, info);
    }

    // -----------------------------------------------------------------------
    // WebSocket frame helpers
    // -----------------------------------------------------------------------

    /**
     * Build a masked WebSocket text frame (client->server MUST be masked per RFC 6455).
     */
    static byte[] wsFrameMasked(byte[] payload) {
        int len = payload.length;
        int headerLen;
        byte[] frame;

        if (len < 126) {
            headerLen = 2 + 4; // opcode+len + mask
            frame = new byte[headerLen + len];
            frame[0] = (byte) 0x81; // FIN + text
            frame[1] = (byte) (0x80 | len);
        } else if (len < 65536) {
            headerLen = 2 + 2 + 4; // opcode+126 + ext_len(2) + mask
            frame = new byte[headerLen + len];
            frame[0] = (byte) 0x81;
            frame[1] = (byte) (0x80 | 126);
            frame[2] = (byte) (len >> 8);
            frame[3] = (byte) (len & 0xFF);
        } else {
            headerLen = 2 + 8 + 4; // opcode+127 + ext_len(8) + mask
            frame = new byte[headerLen + len];
            frame[0] = (byte) 0x81;
            frame[1] = (byte) (0x80 | 127);
            for (int i = 7; i >= 0; i--) {
                // §REVIEW-1213（R041）：int 位移距離只取低 5 位，i>=4 會重複寫高位；改用 long。
                frame[2 + (7 - i)] = (byte) (((long) len >>> (i * 8)) & 0xFF);
            }
        }

        // Random mask key
        byte[] mask = new byte[4];
        new SecureRandom().nextBytes(mask);
        int maskOffset = headerLen - 4;
        System.arraycopy(mask, 0, frame, maskOffset, 4);

        // Masked payload
        for (int i = 0; i < len; i++) {
            frame[headerLen + i] = (byte) (payload[i] ^ mask[i % 4]);
        }

        return frame;
    }

    /**
     * Read one unmasked WebSocket text frame from the server.
     * Returns the payload as a String, or null on timeout/error.
     */
    // §REVIEW-1215 R041：不修——不看 opcode、不回 protocol ping／close；專案的 relay 只送 JSON 文字框。
    static String wsRead(InputStream in, int timeoutMs) {
        try {
            // Read 2-byte header
            byte[] hdr = readExact(in, 2);
            if (hdr == null) return null;

            int len = hdr[1] & 0x7F;
            if (len == 126) {
                byte[] ext = readExact(in, 2);
                if (ext == null) return null;
                len = ((ext[0] & 0xFF) << 8) | (ext[1] & 0xFF);
            } else if (len == 127) {
                byte[] ext = readExact(in, 8);
                if (ext == null) return null;
                // §REVIEW-1103：64 位元長度用 long 累加，原本 int 會截斷成看似合法的小長度而錯位。
                long longLen = 0;
                for (int i = 0; i < 8; i++) {
                    longLen = (longLen << 8) | (ext[i] & 0xFF);
                }
                if (longLen <= 0 || longLen > 1048576) return null;
                len = (int) longLen;
            }

            if (len <= 0 || len > 1048576) return null;

            byte[] data = readExact(in, len);
            if (data == null) return null;

            return new String(data, "UTF-8");
        } catch (Exception e) {
            return null;
        }
    }

    // -----------------------------------------------------------------------
    // Internal helpers
    // -----------------------------------------------------------------------

    /**
     * §REVIEW-1215 R041：驗證 WebSocket 升級回應（RelayClient 兩處與 RelayTcpTunnel 共用）。
     * 只看狀態行是不是 101（原本是整份回應 contains("101")，403／500 的其他欄位含 101 會誤判）。
     * 不驗 Sec-WebSocket-Accept：專案的 relay 算這個值用的 GUID 不是 RFC 6455 的標準值，
     * 照標準值比對會讓已部署的 relay 全部握手失敗。wsKey 參數保留給呼叫端，這裡不使用。
     */
    static boolean isValidWebSocketHandshake(String response, String wsKey) {
        if (response == null) {
            return false;
        }
        String[] lines = response.split("\r\n");
        return lines.length > 0 && lines[0].matches("HTTP/1\\.[01] 101( .*)?");
    }

    private static byte[] readExact(InputStream in, int n) throws IOException {
        byte[] buf = new byte[n];
        int off = 0;
        while (off < n) {
            int r = in.read(buf, off, n - off);
            if (r < 0) return null;
            off += r;
        }
        return buf;
    }

    /**
     * Read HTTP headers until \r\n\r\n is found.
     */
    private static String readUntilHeaderEnd(InputStream in, int timeoutMs) {
        try {
            StringBuilder sb = new StringBuilder();
            long deadline = System.currentTimeMillis() + timeoutMs;
            while (sb.length() < 8192) {
                if (System.currentTimeMillis() > deadline) return null;
                int b = in.read();
                if (b < 0) return null;
                sb.append((char) b);
                if (sb.length() >= 4) {
                    String tail = sb.substring(sb.length() - 4);
                    if ("\r\n\r\n".equals(tail)) {
                        return sb.toString();
                    }
                }
            }
        } catch (IOException e) {
            // fall through
        }
        return null;
    }

    private static class ProxyResponse {
        int status;
        String body;
    }

    /** 在同一條 relay 連線上送一個 http_proxy，等對應 request_id 的回應。 */
    private static ProxyResponse sendProxy(InputStream in, OutputStream out, String serverUuid,
                                           String reqPath, int timeoutMs) throws Exception {
        String reqId = randomHex(8);
        JSONObject proxyMsg = new JSONObject();
        proxyMsg.put("type", "http_proxy");
        proxyMsg.put("target_uuid", serverUuid);
        proxyMsg.put("request_id", reqId);
        proxyMsg.put("method", "GET");
        proxyMsg.put("path", reqPath);
        out.write(wsFrameMasked(proxyMsg.toString().getBytes("UTF-8")));
        out.flush();

        // §REVIEW-1103：查詢字串帶 rikey（串流金鑰）與簽章，只記 '?' 之前的路徑。
        int q = reqPath.indexOf('?');
        Log.i(TAG, "Proxy sent: " + serverUuid.substring(0, Math.min(8, serverUuid.length()))
                + " -> " + (q >= 0 ? reqPath.substring(0, q) + "?..." : reqPath));

        for (int attempt = 0; attempt < 10; attempt++) {
            String resp = wsRead(in, timeoutMs);
            if (resp == null || resp.isEmpty()) {
                Log.w(TAG, "Proxy timeout waiting for response");
                return null;
            }
            JSONObject respObj = new JSONObject(resp);
            if ("http_proxy_response".equals(respObj.optString("type", ""))
                    && reqId.equals(respObj.optString("request_id", ""))) {
                ProxyResponse r = new ProxyResponse();
                r.status = respObj.optInt("status", 0);
                r.body = respObj.optString("body", "");
                Log.i(TAG, "Proxy response: " + r.status + " (" + r.body.length() + " bytes)");
                return r;
            }
        }
        return null;
    }

    /** 取出 XML 裡第一個 <tag>值</tag>（只用在 host 回的 serverinfo）。 */
    static String xmlString(String xml, String tag) {
        if (xml == null) {
            return null;
        }
        String open = "<" + tag + ">";
        int a = xml.indexOf(open);
        if (a < 0) {
            return null;
        }
        int b = xml.indexOf("</" + tag + ">", a + open.length());
        return b < 0 ? null : xml.substring(a + open.length(), b).trim();
    }

    /**
     * §RELAY-AUTH：用這台 client 的配對私鑰對請求簽章，回傳要加在路徑後面的三個參數（不含開頭的 '?' 或 '&'）。
     * 沒有配對身分或簽章失敗時回 null。
     */
    private static String relayAuthSuffix(LimelightCryptoProvider crypto, String serverUuid,
                                          String nonce, String target) {
        if (crypto == null) {
            return null;
        }
        try {
            X509Certificate cert = crypto.getClientCertificate();
            PrivateKey key = crypto.getClientPrivateKey();
            if (cert == null || key == null) {
                return null;
            }
            String fingerprint = bytesToHex(MessageDigest.getInstance("SHA-256").digest(cert.getEncoded()));
            String message = "VIPLE-RELAY-AUTH-1\n" + serverUuid + "\n" + nonce + "\n" + target;
            Signature sig;
            switch (key.getAlgorithm()) {
                case "RSA":
                    sig = Signature.getInstance("SHA256withRSA");
                    break;
                case "EC":
                    sig = Signature.getInstance("SHA256withECDSA");
                    break;
                default:
                    return null;
            }
            sig.initSign(key);
            sig.update(message.getBytes("UTF-8"));
            return "viplerelay_nonce=" + nonce + "&viplerelay_cert=" + fingerprint
                    + "&viplerelay_sig=" + bytesToHex(sig.sign());
        } catch (Exception e) {
            Log.w(TAG, "relay request signing failed: " + e.getMessage());
            return null;
        }
    }

    /**
     * Compute HMAC-SHA256(psk, clientUuid) and return first 16 hex chars.
     * Returns empty string if psk is null or empty.
     */
    private static String computePskHash(String psk, String clientUuid) {
        if (psk == null || psk.isEmpty()) return "";
        try {
            Mac mac = Mac.getInstance("HmacSHA256");
            SecretKeySpec keySpec = new SecretKeySpec(psk.getBytes("UTF-8"), "HmacSHA256");
            mac.init(keySpec);
            byte[] hmacResult = mac.doFinal(clientUuid.getBytes("UTF-8"));
            return bytesToHex(hmacResult).substring(0, 16);
        } catch (Exception e) {
            Log.w(TAG, "HMAC failed: " + e.getMessage());
            return "";
        }
    }

    private static String bytesToHex(byte[] bytes) {
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) {
            sb.append(String.format("%02x", b & 0xFF));
        }
        return sb.toString();
    }

    private static String randomHex(int chars) {
        SecureRandom rng = new SecureRandom();
        byte[] bytes = new byte[(chars + 1) / 2];
        rng.nextBytes(bytes);
        return bytesToHex(bytes).substring(0, chars);
    }

    private static void closeQuietly(Socket sock) {
        if (sock != null) {
            try {
                sock.close();
            } catch (IOException ignored) {}
        }
    }
}
