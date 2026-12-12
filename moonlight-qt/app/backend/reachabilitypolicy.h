/**
 * @file backend/reachabilitypolicy.h
 * @brief 可達性判斷的純邏輯（不依賴 Qt，單元測試可直接編譯）。
 *
 * §P4-TUNNEL-1212：原本只要介面 MTU < 1500 就當 VPN。PPPoE（1492）與部分路由器（1480）
 * 的區網因此被誤判成遠端：封包縮到 1024、改走遠端模式。規則集中在這裡：
 *   1. Virtual／PPP／point-to-point／明確 VPN 特徵 → VPN（既有判斷保留）
 *   2. 目標是 RFC1918 私網且與本機介面同子網 → LAN（不看 MTU）
 *   3. 其餘 MTU < 1400 才當 VPN
 *   4. 同子網 → LAN；都不是 → UNKNOWN
 */
#pragma once

namespace ReachabilityPolicy {

// MTU 門檻。PPPoE 的 1492、部分路由器的 1480 都高於這個值，不再被當成 VPN。
constexpr int kVpnMtuThreshold = 1400;

enum class Kind {
    Lan,
    Vpn,
    Unknown,
};

enum class Reason {
    VirtualOrPpp,
    PointToPoint,
    ExplicitVpn,
    PrivateSameSubnet,
    MtuTooSmall,
    SameSubnet,
    NoMatch,
};

struct Inputs {
    bool isVirtual = false;
    bool isPpp = false;
    bool isPointToPoint = false;
    bool hasExplicitVpnEvidence = false;  // NDIS VPN 類型、00:FF MAC、ZeroTier、名稱含 VPN
    bool peerIsRfc1918 = false;
    bool sameSubnet = false;
    int mtu = 0;  // 0＝作業系統沒回報
};

struct Result {
    Kind kind = Kind::Unknown;
    Reason reason = Reason::NoMatch;
};

inline const char* kindCode(Kind kind)
{
    switch (kind) {
    case Kind::Lan:     return "lan";
    case Kind::Vpn:     return "vpn";
    default:            return "unknown";
    }
}

inline const char* reasonCode(Reason reason)
{
    switch (reason) {
    case Reason::VirtualOrPpp:      return "virtual_or_ppp";
    case Reason::PointToPoint:      return "point_to_point";
    case Reason::ExplicitVpn:       return "explicit_vpn";
    case Reason::PrivateSameSubnet: return "private_same_subnet";
    case Reason::MtuTooSmall:       return "mtu_too_small";
    case Reason::SameSubnet:        return "same_subnet";
    default:                        return "no_match";
    }
}

inline Result classify(const Inputs& in)
{
    if (in.isVirtual || in.isPpp) {
        return {Kind::Vpn, Reason::VirtualOrPpp};
    }
    if (in.isPointToPoint) {
        return {Kind::Vpn, Reason::PointToPoint};
    }
    if (in.hasExplicitVpnEvidence) {
        return {Kind::Vpn, Reason::ExplicitVpn};
    }
    // 私網同子網是最強的 LAN 證據：PPPoE／路由器的 MTU 再小也不影響。
    if (in.peerIsRfc1918 && in.sameSubnet) {
        return {Kind::Lan, Reason::PrivateSameSubnet};
    }
    if (in.mtu != 0 && in.mtu < kVpnMtuThreshold) {
        return {Kind::Vpn, Reason::MtuTooSmall};
    }
    if (in.sameSubnet) {
        return {Kind::Lan, Reason::SameSubnet};
    }
    return {Kind::Unknown, Reason::NoMatch};
}

}  // namespace ReachabilityPolicy
