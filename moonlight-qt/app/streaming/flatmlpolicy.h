#pragma once

// §FLAT-ML／§FLAT-REPAIR：平面（2D）場次要不要向 host 要多連線 hub（hub 掛著丟包補傳）。從 session.cpp 抽出來的純判斷，
// 不依賴 Qt，單元測試在 tests/flat_ml_policy。
//
// §FLAT-REPAIR-TS（2026-12-06）：經 Tailscale 連回來的場次也要求。Tailscale 的位址（100.64.0.0/10）在 tailnet 裡是點對點、
// 中間沒有 NAT，hub 的連線一定確認得了（VR 經 Tailscale 遠端玩一直走同一套 hub）；兩端的 Tailscale 介面都是 /32，
// 原本的「同網段」檢查一定不成立，所以整段被當成「中間隔著路由器」擋掉。補不補仍由 client 照量到的往返時間決定
// （VideoStream.c 的平面場次門檻：一趟往返＋2 ms 要落在兩個幀週期內，60 fps≈23 ms、120 fps≈14 ms，有遲滯）；
// 門檻關著時 §FLAT-SPEC-LOSS 會恢復推測式丟幀回報，外地往返太長時和沒有 hub 的場次一樣。
// 開著 MP-QUIC 的場次照舊不要求（多連線會把 QUIC 關掉，那是使用者選的傳輸）。其他 VPN（自架 WireGuard、ZeroTier…）
// 沒有驗過，維持不要求。

#include <cstdint>

namespace flatml {

enum class Decision {
    NotOnLink,       // 這一場連的位址不在任何一張網卡的網段裡（可能有 NAT）→ 不要求
    QuicSinglePath,  // 只有一條路而且會走 MP-QUIC → 不要求
    TailnetQuic,     // 經 Tailscale、會走 MP-QUIC → 不要求
    Vpn,             // 經 Tailscale 以外的 VPN → 不要求
    Tailnet,         // 經 Tailscale → 要求（單一連線、為了補包）
    RepairSingle,    // 區網只有一條路 → 要求（單一連線、為了補包）
    MultiLink,       // 區網有兩條以上的路（或頭盔熱點）→ 要求
};

inline bool requested(Decision d)
{
    return d == Decision::Tailnet || d == Decision::RepairSingle || d == Decision::MultiLink;
}

/// IPv4（主機位元組順序）是不是 Tailscale 的 100.64.0.0/10
inline bool isTailscaleV4(uint32_t hostOrder)
{
    return (hostOrder & 0xFFC00000u) == 0x64400000u;
}

struct Inputs {
    bool activeOnLink = false;  // 這一場連的位址和某張網卡同網段
    bool tailnet = false;       // 這一場連的位址是 Tailscale 位址，而且這台有一張網卡的位址也是（兩端都在 tailnet 上）
    bool singlePath = false;    // 只有一張網卡到得了 host，而且沒有頭盔熱點
    bool quicWanted = false;    // 使用者開了 MP-QUIC、host 也支援
};

/// viaVpn：「路徑經 VPN」的查詢（可能要對 host 做一次 TCP 連線），只有前面的條件都沒決定時才呼叫
template <class ViaVpnFn>
Decision decide(const Inputs& in, ViaVpnFn&& viaVpn)
{
    if (in.tailnet) {
        return in.quicWanted ? Decision::TailnetQuic : Decision::Tailnet;
    }
    if (!in.activeOnLink) {
        return Decision::NotOnLink;
    }
    if (in.singlePath && in.quicWanted) {
        return Decision::QuicSinglePath;
    }
    if (viaVpn()) {
        return Decision::Vpn;
    }
    return in.singlePath ? Decision::RepairSingle : Decision::MultiLink;
}

}  // namespace flatml
