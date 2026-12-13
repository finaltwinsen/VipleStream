#pragma once
// §REVIEW-1213 RELAY-PORTS／RELAY-CAP：經中繼串流時要用的埠與碼率上限（純邏輯，不依賴 Qt，單元測試在
// moonlight-qt/tests/relay_stream_plan/）。
//
// 埠：client 經中繼時原本把 RTSP 埠寫死 48010、UDP 埠寫死 47998／47999／48000。host 改過基底埠（sunshine.conf 的 port）時
// RTSP 會被 host 的 tcp_tunnel_open 拒絕（host 只接受自己的 RTSP 埠），UDP 也對不到 host 用 map_port() 註冊的處理函式。
// host 在 /launch 與 /resume 回的 sessionUrl0（rtspenc://<位址>:<埠>）裡宣告了自己的 RTSP 埠；Sunshine 的各埠都是同一個
// 基底加固定位移（RTSP＝基底＋21、視訊＋9、控制＋10、音訊＋11），所以從 RTSP 埠推回基底就得到另外三個。
//
// 碼率：原本只要中繼隧道建好就把碼率壓到 1500 kbps（「WS 隧道撐不住高碼率」），但 client 走 UDP 中繼時也照壓——
// 影像只剩 1.5 Mbps，整場 30～45 fps。只有 client 實際走 WebSocket 時才壓。

#include <cstdint>
#include <string>

namespace RelayStreamPlan {

// Sunshine 的預設基底埠與各埠位移（Sunshine/src/network.h、rtsp.h、stream.h）
constexpr int kDefaultBasePort = 47989;
constexpr int kRtspOffset = 21;
constexpr int kVideoOffset = 9;
constexpr int kControlOffset = 10;
constexpr int kAudioOffset = 11;

constexpr int kWsTunnelBitrateCapKbps = 1500;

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

// 經中繼時的碼率上限（kbps）；0＝不設上限。
inline int tunnelBitrateCapKbps(bool clientUsesUdpCarrier)
{
    return clientUsesUdpCarrier ? 0 : kWsTunnelBitrateCapKbps;
}

}  // namespace RelayStreamPlan
