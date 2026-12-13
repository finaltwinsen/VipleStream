package com.limelight.relay;

// §REVIEW-1214 RELAY-PORTS（Android）：經中繼串流時要用的 host 埠（純 Java，不需要 Android；測試在
// src/test/java/com/limelight/relay/RelaySessionPortsTest.java）。
//
// 原本 NvConnection 經中繼建 RTSP 隧道時把埠寫死 48010。host 改過基底埠（sunshine.conf 的 port）時，
// host 的 tcp_tunnel_open 只接受自己的 RTSP 埠，隧道會被拒絕。host 在 /launch 與 /resume 回的
// sessionUrl0（rtspenc://<位址>:<埠>）宣告了自己的 RTSP 埠；Sunshine 的各埠都是同一個基底加固定位移
// （RTSP＝基底＋21、視訊＋9、控制＋10、音訊＋11），所以從 RTSP 埠推回基底就得到整組埠。
// 規則與 Qt 版 moonlight-qt/app/backend/relaystreamplan.h 一致（測試向量照抄）。
public final class RelaySessionPorts {
    public static final int DEFAULT_BASE_PORT = 47989;
    public static final int RTSP_OFFSET = 21;
    public static final int VIDEO_OFFSET = 9;
    public static final int CONTROL_OFFSET = 10;
    public static final int AUDIO_OFFSET = 11;

    public final int rtsp;
    public final int video;
    public final int control;
    public final int audio;
    /** true＝從 host 宣告的 sessionUrl0 取得；false＝解析不到，用預設值 */
    public final boolean fromHost;

    private RelaySessionPorts(int base, boolean fromHost) {
        this.rtsp = base + RTSP_OFFSET;
        this.video = base + VIDEO_OFFSET;
        this.control = base + CONTROL_OFFSET;
        this.audio = base + AUDIO_OFFSET;
        this.fromHost = fromHost;
    }

    /** 從 "rtspenc://<IPv4>:48010"、"rtsp://[<IPv6>]:48010"、"rtspenc://host:48010/" 取出埠。取不到回 0。 */
    public static int parseSessionUrlPort(String url) {
        if (url == null) {
            return 0;
        }
        int start = url.indexOf("://");
        start = (start < 0) ? 0 : start + 3;
        int end = url.length();
        for (int i = start; i < url.length(); i++) {
            char c = url.charAt(i);
            if (c == '/' || c == '?' || c == '#') {
                end = i;
                break;
            }
        }
        String authority = url.substring(start, end);
        int colon;
        if (!authority.isEmpty() && authority.charAt(0) == '[') {
            int close = authority.indexOf(']');
            if (close < 0 || close + 1 >= authority.length() || authority.charAt(close + 1) != ':') {
                return 0;
            }
            colon = close + 1;
        }
        else {
            colon = authority.lastIndexOf(':');
            if (colon < 0) {
                return 0;
            }
            // 沒有中括號的 IPv6 字面值（多個冒號）無法分辨埠，當成取不到
            if (authority.indexOf(':') != colon) {
                return 0;
            }
        }
        String digits = authority.substring(colon + 1);
        if (digits.isEmpty() || digits.length() > 5) {
            return 0;
        }
        int port = 0;
        for (int i = 0; i < digits.length(); i++) {
            char c = digits.charAt(i);
            if (c < '0' || c > '9') {
                return 0;
            }
            port = port * 10 + (c - '0');
        }
        return (port > 0 && port <= 65535) ? port : 0;
    }

    public static RelaySessionPorts fromRtspPort(int rtspPort) {
        int base = rtspPort - RTSP_OFFSET;
        // 推回的基底要讓四個埠都落在 1..65535；否則（或取不到）退回預設
        if (rtspPort <= 0 || base + VIDEO_OFFSET < 1 || base + RTSP_OFFSET > 65535) {
            return new RelaySessionPorts(DEFAULT_BASE_PORT, false);
        }
        return new RelaySessionPorts(base, true);
    }

    public static RelaySessionPorts fromSessionUrl(String url) {
        return fromRtspPort(parseSessionUrlPort(url));
    }
}
