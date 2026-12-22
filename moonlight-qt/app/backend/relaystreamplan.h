#pragma once
// §REVIEW-1213 RELAY-PORTS／§RELAY-WS-RATE：經中繼串流時要用的埠與碼率（純邏輯，不依賴 Qt，單元測試在
// moonlight-qt/tests/relay_stream_plan/）。
//
// 埠：client 經中繼時原本把 RTSP 埠寫死 48010、UDP 埠寫死 47998／47999／48000。host 改過基底埠（sunshine.conf 的 port）時
// RTSP 會被 host 的 tcp_tunnel_open 拒絕（host 只接受自己的 RTSP 埠），UDP 也對不到 host 用 map_port() 註冊的處理函式。
// host 在 /launch 與 /resume 回的 sessionUrl0（rtspenc://<位址>:<埠>）裡宣告了自己的 RTSP 埠；Sunshine 的各埠都是同一個
// 基底加固定位移（RTSP＝基底＋21、視訊＋9、控制＋10、音訊＋11），所以從 RTSP 埠推回基底就得到另外三個。
//
// 碼率：client 到中繼這一段走 WebSocket（TCP）時，塞車不會掉封包、是整段排隊再整批丟，撐得住多少要看那條線。以前整場固定壓在
// 1500 kbps；現在那只是起跑值，host 照實測的排隊時間與丟包往上調到使用者要的碼率（Sunshine/src/relay_tunnel_rate.h）。
// 舊的 host 不認得上限、只看起跑值，整場停在 1500，跟以前一樣。走 UDP 時只送使用者要的碼率，交給一般的自適應碼率。
//
// 影像封包大小（§RELAY-UDP-V2）：第二版隧道封包連標頭最多 2048 bytes，影像一片在隧道裡佔 packetSize＋16（RTP 標頭；開影像
// 加密時 packetSize 先扣 32 再加 32 的前綴，總數相同）。使用者自訂的 packetSize 超過 2000 就塞不下，host 會把每一片影像都丟掉、
// 只剩聲音。所以經隧道時壓到預設的 1392，加上隧道標頭與 IP／UDP 標頭也還在 1500 以內，不會分片。

#include <cstdint>
#include <string>

namespace RelayStreamPlan {

// Sunshine 的預設基底埠與各埠位移（Sunshine/src/network.h、rtsp.h、stream.h）
constexpr int kDefaultBasePort = 47989;
constexpr int kRtspOffset = 21;
constexpr int kVideoOffset = 9;
constexpr int kControlOffset = 10;
constexpr int kAudioOffset = 11;

constexpr int kWsTunnelStartKbps = 1500;  // 與 host 的 relay_tunnel_rate::k_start_kbps 一致

constexpr int kMaxTunnelPacketSize = 1392;  // 與沒有自訂時的預設值相同；是 16 的倍數（common-c 會往下取整）

// 影像經中繼隧道時實際要用的 packetSize；沒有經隧道就照使用者設定的
inline int tunnelPacketSize(bool viaTunnel, int wantedPacketSize)
{
    return viaTunnel && wantedPacketSize > kMaxTunnelPacketSize ? kMaxTunnelPacketSize : wantedPacketSize;
}

struct Ports {
    uint16_t rtsp = 0;
    uint16_t video = 0;
    uint16_t control = 0;
    uint16_t audio = 0;
    bool fromHost = false;  // true＝從 host 宣告的 sessionUrl0 取得；false＝解析不到，用預設值
};

// 從 "rtspenc://<IPv4>:48010"、"rtsp://[<IPv6>]:48010"、"rtspenc://host:48010/" 取出埠。取不到回 0。
inline int parseSessionUrlPort(const std::string &url)
{
    size_t start = url.find("://");
    start = (start == std::string::npos) ? 0 : start + 3;
    size_t end = url.find_first_of("/?#", start);
    std::string authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    size_t colon;
    if (!authority.empty() && authority[0] == '[') {
        size_t close = authority.find(']');
        if (close == std::string::npos || close + 1 >= authority.size() || authority[close + 1] != ':') {
            return 0;
        }
        colon = close + 1;
    }
    else {
        colon = authority.rfind(':');
        if (colon == std::string::npos) {
            return 0;
        }
        // 沒有中括號的 IPv6 字面值（多個冒號）無法分辨埠，當成取不到
        if (authority.find(':') != colon) {
            return 0;
        }
    }
    std::string digits = authority.substr(colon + 1);
    if (digits.empty() || digits.size() > 5) {
        return 0;
    }
    int port = 0;
    for (char c : digits) {
        if (c < '0' || c > '9') {
            return 0;
        }
        port = port * 10 + (c - '0');
    }
    return (port > 0 && port <= 65535) ? port : 0;
}

inline Ports portsFromRtspPort(int rtspPort)
{
    Ports p;
    int base = rtspPort - kRtspOffset;
    // 推回的基底要讓四個埠都落在 1..65535；否則（或取不到）退回預設
    if (rtspPort <= 0 || base + kVideoOffset < 1 || base + kRtspOffset > 65535) {
        base = kDefaultBasePort;
    }
    else {
        p.fromHost = true;
    }
    p.rtsp = static_cast<uint16_t>(base + kRtspOffset);
    p.video = static_cast<uint16_t>(base + kVideoOffset);
    p.control = static_cast<uint16_t>(base + kControlOffset);
    p.audio = static_cast<uint16_t>(base + kAudioOffset);
    return p;
}

inline Ports portsFromSessionUrl(const std::string &url)
{
    return portsFromRtspPort(parseSessionUrlPort(url));
}

// 這一場送給 host 的碼率（kbps）
struct TunnelBitrate {
    int sdpKbps = 0;  // configuredBitrateKbps：走 WebSocket 時是起跑值
    int maxKbps = 0;  // tunnelMaxBitrateKbps：使用者要的碼率；0＝不送（client 到中繼不是走 WebSocket）
};

inline TunnelBitrate tunnelBitrate(bool clientUsesWebSocket, int wantedKbps)
{
    if (!clientUsesWebSocket) {
        return {wantedKbps, 0};
    }
    return {wantedKbps < kWsTunnelStartKbps ? wantedKbps : kWsTunnelStartKbps, wantedKbps};
}

}  // namespace RelayStreamPlan
