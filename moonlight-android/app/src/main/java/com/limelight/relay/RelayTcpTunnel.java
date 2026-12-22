/**
 * VipleStream: TCP Tunnel through Relay
 * Creates a local TCP listener that tunnels connections through
 * the relay WebSocket to a target server's TCP port.
 * Used for RTSP handshake when server is behind double NAT.
 *
 * IMPORTANT: moonlight-common-c's RTSP client opens a NEW TCP connection for each
 * request-response exchange (OPTIONS, DESCRIBE, SETUP x3, PLAY). The server closes
 * the TCP connection after sending the response (recv returns 0 = EOF).
 * Therefore this tunnel must accept MULTIPLE sequential TCP connections over the
 * same WebSocket relay channel.
 *
 * Ported from the PC/Qt version (relaytcptunnel.cpp).
 */
package com.limelight.relay;

import android.util.Base64;
import android.util.Log;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.security.SecureRandom;

import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

import org.json.JSONException;
import org.json.JSONObject;

public class RelayTcpTunnel extends Thread {

    private static final String TAG = "RelayTunnel";

    private final String mRelayUrl;
    private final String mRelayPsk;
    private final String mServerUuid;
    private final int mTargetPort;
    private final String mTunnelUuid;

    private volatile int mLocalPort = 0;
    private volatile boolean mStop = false;
    /** §REVIEW-1103：run() 已結束（失敗或關閉）。 */
    private volatile boolean mDead = false;
    private volatile ServerSocket mServerSocket;
    private volatile Socket mRelaySocket;

    public RelayTcpTunnel(String relayUrl, String relayPsk,
                          String serverUuid, int targetPort) {
        this(relayUrl, relayPsk, serverUuid, targetPort, null);
    }

    /**
     * @param tunnelUuid /launch、/resume 先宣告好的中繼 peer UUID；整場沿用（重連訊息也同一個）。
     *                   空值時才退回舊的連線時隨機產生。
     */
    public RelayTcpTunnel(String relayUrl, String relayPsk,
                          String serverUuid, int targetPort, String tunnelUuid) {
        super("RelayTcpTunnel");
        setDaemon(true);
        mRelayUrl = relayUrl;
        mRelayPsk = relayPsk;
        mServerUuid = serverUuid;
        mTargetPort = targetPort;
        mTunnelUuid = tunnelUuid == null ? "" : tunnelUuid;
    }

    /**
     * Start the tunnel thread and wait for it to begin listening.
     * @return the local port to connect to, or 0 on failure.
     */
    public int startAndGetPort() {
        start();
        // Wait up to 3 seconds for mLocalPort to be assigned
        for (int i = 0; i < 300 && mLocalPort == 0 && !mStop && !mDead; i++) {
            try {
                Thread.sleep(10);
            } catch (InterruptedException e) {
                break;
            }
        }
        // §REVIEW-1103：tunnel 在回報埠號前就失敗（例如本機 listen 失敗）時回 0，呼叫端據此放棄 relay。
        return (mStop || mDead) ? 0 : mLocalPort;
    }

    /**
     * Stop the tunnel. Closes sockets to unblock threads.
     */
    public void stopTunnel() {
        mStop = true;
        closeQuietly(mServerSocket);
        closeQuietly(mRelaySocket);
    }

    @Override
    public void run() {
        ServerSocket serverSock = null;
        Socket relaySock = null;
        // §REVIEW-1215 SV-R041：記下目前這條本機 RTSP 連線，relay 端丟例外跳出時在 finally 一併關閉。
        Socket activeLocal = null;

        try {
            // Create local TCP server on loopback, random port
            serverSock = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"));
            mServerSocket = serverSock;
            mLocalPort = serverSock.getLocalPort();

            Log.i(TAG, "Listening on localhost:" + mLocalPort + " -> server "
                    + mServerUuid.substring(0, Math.min(8, mServerUuid.length()))
                    + " port " + mTargetPort);

            // --- Connect to relay via WebSocket (persistent for entire tunnel lifetime) ---
            // §REVIEW-1213 M7：解析集中到 RelayUrl（也修掉結尾斜線／路徑被當成主機名稱）；
            // 明文 ws:// 只准連本機／私有網段／CGNAT，公網一律要 wss://——/launch 的
            // rikey 在 query string、註冊帶 psk_hash，明文會被路徑上的人拿到。
            RelayUrl parsed = RelayUrl.parse(mRelayUrl);
            if (parsed == null) {
                Log.w(TAG, "Invalid relay URL");
                throw new IOException("relay URL rejected");
            }
            if (!parsed.plaintextAllowed()) {
                Log.w(TAG, "Refusing plaintext ws:// relay on a public address; use wss://");
                throw new IOException("relay URL rejected");
            }
            boolean useTls = parsed.useTls;
            String host = parsed.host;
            int port = parsed.port;

            if (useTls) {
                // §REVIEW-1103：系統信任庫＋主機名稱驗證，自簽 relay 改用釘選（RelayTls），不再全部信任。
                relaySock = RelayTls.connect(host, port, 10000);
            } else {
                relaySock = new Socket();
                relaySock.setSoTimeout(10000);
                relaySock.connect(new java.net.InetSocketAddress(host, port), 10000);
            }
            mRelaySocket = relaySock;

            InputStream relayIn = relaySock.getInputStream();
            OutputStream relayOut = relaySock.getOutputStream();

            // WS handshake
            byte[] wsKeyBytes = new byte[16];
            new SecureRandom().nextBytes(wsKeyBytes);
            String wsKey = Base64.encodeToString(wsKeyBytes, Base64.NO_WRAP);

            String httpReq = "GET / HTTP/1.1\r\n" +
                    "Host: " + host + "\r\n" +
                    "Upgrade: websocket\r\n" +
                    "Connection: Upgrade\r\n" +
                    "Sec-WebSocket-Key: " + wsKey + "\r\n" +
                    "Sec-WebSocket-Version: 13\r\n" +
                    "\r\n";
            relayOut.write(httpReq.getBytes("UTF-8"));
            relayOut.flush();

            String hsResp = readUntilHeaderEnd(relayIn, 10000);
            // §REVIEW-1215 R041：與 RelayClient 共用 101 狀態列檢查（不驗 Sec-WebSocket-Accept）。
            if (!RelayClient.isValidWebSocketHandshake(hsResp, wsKey)) {
                Log.w(TAG, "WS handshake failed");
                return;
            }

            // Register with relay。開場前已宣告的 peer UUID 整場沿用；沒給時才退回舊的隨機產生。
            String tunnelUuid = mTunnelUuid;
            if (tunnelUuid.isEmpty()) {
                tunnelUuid = "tunnel-"
                        + mServerUuid.substring(0, Math.min(8, mServerUuid.length()))
                        + "-" + randomHex(6);
            }
            Log.i(TAG, "[VIPLE-RELAY-BIND] tcp tunnel peer=" + RelayTunnelPeers.logId(tunnelUuid)
                    + (mTunnelUuid.isEmpty() ? " (not declared)" : " (declared)"));

            String pskHash = computePskHash(mRelayPsk, tunnelUuid);

            JSONObject regMsg = new JSONObject();
            regMsg.put("type", "register");
            regMsg.put("uuid", tunnelUuid);
            regMsg.put("role", "client");
            regMsg.put("psk_hash", pskHash);
            relayOut.write(wsFrameMasked(regMsg.toString().getBytes("UTF-8")));
            relayOut.flush();

            // Consume register response
            try {
                wsReadFrame(relaySock, relayIn, 5000);
            } catch (SocketTimeoutException e) {
                // 沿用原行為：沒收到註冊回應也繼續（relay 會在 tcp_tunnel_open 時回錯誤）
            }

            // Request TCP tunnel to server (once, for the whole session)
            JSONObject tunnelReq = new JSONObject();
            tunnelReq.put("type", "tcp_tunnel_open");
            tunnelReq.put("target_uuid", mServerUuid);
            tunnelReq.put("target_port", mTargetPort);
            tunnelReq.put("tunnel_id", tunnelUuid);
            relayOut.write(wsFrameMasked(tunnelReq.toString().getBytes("UTF-8")));
            relayOut.flush();

            Log.i(TAG, "TCP tunnel registered (uuid=" + RelayTunnelPeers.logId(tunnelUuid) + "), accepting connections");

            // ===================================================================
            // Main loop: accept multiple sequential RTSP connections
            // ===================================================================
            int connectionCount = 0;

            while (!mStop) {
                // Wait for an incoming connection (short timeout so we can check mStop)
                serverSock.setSoTimeout(1000);
                Socket localClient;
                try {
                    localClient = serverSock.accept();
                } catch (SocketTimeoutException e) {
                    // Drain any WS messages while waiting (keep-alive pings, etc.)
                    drainRelayMessages(relaySock, relayIn, relayOut);
                    continue;
                }
                activeLocal = localClient;

                connectionCount++;
                // §REVIEW-1215 R041：已知本機監聽埠接受任何本機 App 連線並轉發到 host 的 RTSP 埠（另可被佔用做成 DoS）；
                // 不修的根因：要辨識連線是否來自本 App 必須靠本機權杖或 SO_PEERCRED/UID 檢查，但 RTSP client 是
                // moonlight-common-c（不在本 slice、Android Java ServerSocket 也拿不到 peer UID），需兩端協定一起改。
                Log.i(TAG, "Connection #" + connectionCount + " from RTSP client");

                // Signal server to open a new TCP connection (for connections after the first)
                if (connectionCount > 1) {
                    JSONObject reconnReq = new JSONObject();
                    reconnReq.put("type", "tcp_tunnel_reconnect");
                    reconnReq.put("target_uuid", mServerUuid);
                    reconnReq.put("target_port", mTargetPort);
                    reconnReq.put("tunnel_id", tunnelUuid);
                    relayOut.write(wsFrameMasked(reconnReq.toString().getBytes("UTF-8")));
                    relayOut.flush();
                    Log.i(TAG, "Sent reconnect request for connection #" + connectionCount);
                }

                // Relay data for this connection until it closes
                InputStream localIn = localClient.getInputStream();
                OutputStream localOut = localClient.getOutputStream();
                boolean tunnelClosed = false;
                byte[] localBuf = new byte[65536];

                while (!mStop && !tunnelClosed && !localClient.isClosed()) {
                    boolean activity = false;
                    boolean localGone = false;

                    // Local -> Relay: read from local client (short timeout)
                    // §REVIEW-1103：本機端的 reset／broken pipe 只結束這一條本機連線、回去 accept 下一條，
                    // 不再讓 IOException 跳到最外層把整個 tunnel 收掉（之後 SETUP／PLAY 會連不上）。
                    // relay 端寫入失敗才是真的 tunnel 斷了，仍然往外丟。
                    int n = 0;
                    try {
                        localClient.setSoTimeout(50);
                        n = localIn.read(localBuf);
                        if (n < 0) {
                            localGone = true;
                        }
                    } catch (SocketTimeoutException e) {
                        // No data from local client yet, that's fine
                        n = 0;
                    } catch (IOException e) {
                        Log.i(TAG, "#" + connectionCount + " Local read error: " + e.getMessage());
                        localGone = true;
                        n = 0;
                    }
                    if (n > 0) {
                        String encoded = Base64.encodeToString(localBuf, 0, n, Base64.NO_WRAP);
                        JSONObject dataMsg = new JSONObject();
                        dataMsg.put("type", "tcp_tunnel_data");
                        dataMsg.put("tunnel_id", tunnelUuid);
                        dataMsg.put("target_uuid", mServerUuid);
                        dataMsg.put("data", encoded);
                        relayOut.write(wsFrameMasked(dataMsg.toString().getBytes("UTF-8")));
                        relayOut.flush();
                        activity = true;
                        Log.i(TAG, "#" + connectionCount + " Local->Relay: " + n + " bytes");
                    }
                    if (localGone) {
                        // Local client disconnected
                        Log.i(TAG, "#" + connectionCount + " Local client disconnected");
                        break;
                    }

                    // Relay -> Local: read WS frames from relay
                    // §REVIEW-1103：wsReadFrame 只在「一個位元組都還沒讀」時才算逾時；讀到 frame 開頭後會用長逾時
                    // 讀完整個 frame，不會再丟掉半個 frame 造成錯位。relay 關閉（EOF／close frame）丟 EOFException
                    // 結束 tunnel，不再空轉到 RTSP 逾時。
                    String wsData = null;
                    try {
                        wsData = wsReadFrame(relaySock, relayIn, 100);
                    } catch (SocketTimeoutException e) {
                        // No data from relay yet
                    }
                    JSONObject obj = null;
                    if (wsData != null && !wsData.isEmpty()) {
                        try {
                            obj = new JSONObject(wsData);
                        } catch (JSONException e) {
                            // §REVIEW-1103：壞掉的訊息只丟棄這一則，不結束 tunnel
                            Log.w(TAG, "#" + connectionCount + " Ignoring malformed relay message");
                        }
                    }
                    if (obj != null) {
                        String msgType = obj.optString("type", "");

                        if ("tcp_tunnel_data".equals(msgType)) {
                            byte[] decoded;
                            try {
                                decoded = Base64.decode(obj.optString("data", ""), Base64.NO_WRAP);
                            } catch (IllegalArgumentException e) {
                                Log.w(TAG, "#" + connectionCount + " Ignoring bad tunnel data");
                                decoded = null;
                            }
                            if (decoded != null) {
                                try {
                                    localOut.write(decoded);
                                    localOut.flush();
                                } catch (IOException e) {
                                    Log.i(TAG, "#" + connectionCount + " Local write error: " + e.getMessage());
                                    break;
                                }
                                activity = true;
                                Log.i(TAG, "#" + connectionCount + " Relay->Local: "
                                        + decoded.length + " bytes");
                            }

                        } else if ("tcp_tunnel_closed".equals(msgType)) {
                            // Server closed TCP -- normal for per-request RTSP
                            Log.i(TAG, "#" + connectionCount
                                    + " Server closed TCP (normal per-request close)");
                            tunnelClosed = true;

                        } else if ("ping".equals(msgType)) {
                            JSONObject pong = new JSONObject();
                            pong.put("type", "pong");
                            relayOut.write(wsFrameMasked(
                                    pong.toString().getBytes("UTF-8")));
                            relayOut.flush();
                        } else {
                            Log.i(TAG, "#" + connectionCount + " Got msg: "
                                    + msgType + " (ignored)");
                        }
                    }

                    if (!activity && !tunnelClosed) {
                        try {
                            Thread.sleep(5);
                        } catch (InterruptedException e) {
                            break;
                        }
                    }
                }

                // Close local client socket
                closeQuietly(localClient);
                Log.i(TAG, "Connection #" + connectionCount + " completed");
            }

            Log.i(TAG, "Tunnel closed after " + connectionCount + " connections");

        } catch (Exception e) {
            if (!mStop) {
                Log.w(TAG, "Tunnel error: " + e.getMessage());
            }
        } finally {
            mDead = true;
            // §REVIEW-1215 SV-R041：例外路徑原本不關本機端，RTSP client 要等自己逾時才知道 tunnel 斷了（重複 close 無害）。
            closeQuietly(activeLocal);
            closeQuietly(relaySock);
            closeQuietly(serverSock);
        }
    }

    // -----------------------------------------------------------------------
    // WebSocket frame helpers (duplicated from RelayClient for thread safety)
    // -----------------------------------------------------------------------

    private static byte[] wsFrameMasked(byte[] payload) {
        int len = payload.length;
        int headerLen;
        byte[] frame;

        if (len < 126) {
            headerLen = 2 + 4;
            frame = new byte[headerLen + len];
            frame[0] = (byte) 0x81;
            frame[1] = (byte) (0x80 | len);
        } else if (len < 65536) {
            headerLen = 2 + 2 + 4;
            frame = new byte[headerLen + len];
            frame[0] = (byte) 0x81;
            frame[1] = (byte) (0x80 | 126);
            frame[2] = (byte) (len >> 8);
            frame[3] = (byte) (len & 0xFF);
        } else {
            headerLen = 2 + 8 + 4;
            frame = new byte[headerLen + len];
            frame[0] = (byte) 0x81;
            frame[1] = (byte) (0x80 | 127);
            for (int i = 7; i >= 0; i--) {
                // §REVIEW-1213（R041）：int 位移距離只取低 5 位，i>=4 會重複寫高位；改用 long。
                frame[2 + (7 - i)] = (byte) (((long) len >>> (i * 8)) & 0xFF);
            }
        }

        byte[] mask = new byte[4];
        new SecureRandom().nextBytes(mask);
        int maskOffset = headerLen - 4;
        System.arraycopy(mask, 0, frame, maskOffset, 4);

        for (int i = 0; i < len; i++) {
            frame[headerLen + i] = (byte) (payload[i] ^ mask[i % 4]);
        }

        return frame;
    }

    /** 讀到 frame 開頭之後，讀完剩下部分的逾時。 */
    private static final int FRAME_TIMEOUT_MS = 10000;
    private static final int MAX_FRAME_LEN = 1048576;

    /**
     * §REVIEW-1103：讀一個 WebSocket frame。
     * - pollMs 內一個位元組都沒有 → 丟 SocketTimeoutException（沒有讀走任何資料，下次可以安全重試）。
     * - 讀到第一個位元組後改用 FRAME_TIMEOUT_MS 讀完整個 frame；原本 100 ms 逾時會丟掉讀到一半的 frame，
     *   下一次把 payload 中段當成 header 而錯位。讀到一半才逾時代表 relay 卡住，丟 IOException 結束 tunnel。
     * - relay 關閉（EOF 或 close frame）丟 EOFException；原本 EOF 與逾時都回 null，tunnel 會空轉到 RTSP 逾時。
     * - 長度用 long 解析（原本 int 會截斷）。
     * @return text frame 的內容；其他控制／二進位 frame 回 ""。
     */
    private static String wsReadFrame(Socket sock, InputStream in, int pollMs) throws IOException {
        sock.setSoTimeout(pollMs);
        int b0 = in.read();
        if (b0 < 0) {
            throw new EOFException("relay connection closed");
        }
        sock.setSoTimeout(FRAME_TIMEOUT_MS);
        try {
            int b1 = in.read();
            if (b1 < 0) {
                throw new EOFException("relay connection closed mid-frame");
            }
            long len = b1 & 0x7F;
            if (len == 126) {
                byte[] ext = readExact(in, 2);
                if (ext == null) throw new EOFException("relay connection closed mid-frame");
                len = ((ext[0] & 0xFF) << 8) | (ext[1] & 0xFF);
            } else if (len == 127) {
                byte[] ext = readExact(in, 8);
                if (ext == null) throw new EOFException("relay connection closed mid-frame");
                len = 0;
                for (int i = 0; i < 8; i++) {
                    len = (len << 8) | (ext[i] & 0xFF);
                }
            }
            if (len < 0 || len > MAX_FRAME_LEN) {
                throw new IOException("relay frame too large: " + len);
            }
            byte[] maskKey = null;
            if ((b1 & 0x80) != 0) {
                maskKey = readExact(in, 4);
                if (maskKey == null) throw new EOFException("relay connection closed mid-frame");
            }
            byte[] data = len == 0 ? new byte[0] : readExact(in, (int) len);
            if (data == null) throw new EOFException("relay connection closed mid-frame");
            if (maskKey != null) {
                for (int i = 0; i < data.length; i++) {
                    data[i] ^= maskKey[i % 4];
                }
            }

            int opcode = b0 & 0x0F;
            if (opcode == 0x8) {
                throw new EOFException("relay sent close frame");
            }
            if (opcode != 0x1 && opcode != 0x0) {
                return "";
            }
            return new String(data, "UTF-8");
        } catch (SocketTimeoutException e) {
            throw new IOException("relay frame timed out mid-frame", e);
        }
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

    // -----------------------------------------------------------------------
    // Internal helpers
    // -----------------------------------------------------------------------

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

    private static String computePskHash(String psk, String uuid) {
        if (psk == null || psk.isEmpty()) return "";
        try {
            Mac mac = Mac.getInstance("HmacSHA256");
            SecretKeySpec keySpec = new SecretKeySpec(psk.getBytes("UTF-8"), "HmacSHA256");
            mac.init(keySpec);
            byte[] hmacResult = mac.doFinal(uuid.getBytes("UTF-8"));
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

    /**
     * Drain any pending WS messages from the relay while waiting for accept().
     * Responds to pings to keep the connection alive.
     * §REVIEW-1103：relay 斷線（EOF／錯位／寫入失敗）往外丟 IOException 結束 tunnel；只有逾時與壞 JSON 忽略。
     */
    private void drainRelayMessages(Socket relaySock, InputStream relayIn,
                                    OutputStream relayOut) throws IOException {
        String wsData;
        try {
            wsData = wsReadFrame(relaySock, relayIn, 50);
        } catch (SocketTimeoutException e) {
            return;  // Expected when no data available
        }
        if (wsData == null || wsData.isEmpty()) {
            return;
        }
        try {
            JSONObject obj = new JSONObject(wsData);
            String msgType = obj.optString("type", "");
            if ("ping".equals(msgType)) {
                JSONObject pong = new JSONObject();
                pong.put("type", "pong");
                relayOut.write(wsFrameMasked(pong.toString().getBytes("UTF-8")));
                relayOut.flush();
            }
        } catch (JSONException e) {
            // Ignore malformed message
        }
    }

    private static void closeQuietly(Socket sock) {
        if (sock != null) {
            try { sock.close(); } catch (IOException ignored) {}
        }
    }

    private static void closeQuietly(ServerSocket sock) {
        if (sock != null) {
            try { sock.close(); } catch (IOException ignored) {}
        }
    }
}
