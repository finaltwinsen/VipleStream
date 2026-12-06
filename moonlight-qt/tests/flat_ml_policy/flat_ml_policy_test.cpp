// §FLAT-ML／§FLAT-REPAIR-TS：flatmlpolicy.h 的單元測試（不連 Qt）
#include "streaming/flatmlpolicy.h"

#include <cstdio>

static int g_fail = 0;
#define CHECK(cond)                                                      \
    do {                                                                 \
        if (!(cond)) {                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_fail;                                                    \
        }                                                                \
    } while (0)

using flatml::Decision;

static Decision run(bool onLink, bool tailnet, bool single, bool quic, bool vpn, int* vpnCalls)
{
    flatml::Inputs in;
    in.activeOnLink = onLink;
    in.tailnet = tailnet;
    in.singlePath = single;
    in.quicWanted = quic;
    return flatml::decide(in, [&]() {
        ++*vpnCalls;
        return vpn;
    });
}

int main()
{
    // Tailscale 位址範圍
    CHECK(flatml::isTailscaleV4(0x64400000u));    // 100.64.0.0
    CHECK(flatml::isTailscaleV4(0x647FFFFFu));    // 100.127.255.255
    CHECK(!flatml::isTailscaleV4(0x643FFFFFu));   // 100.63.255.255
    CHECK(!flatml::isTailscaleV4(0x64800000u));   // 100.128.0.0
    CHECK(!flatml::isTailscaleV4(0xC0A80001u));   // 192.168.0.1
    CHECK(!flatml::isTailscaleV4(0x0A000001u));   // 10.0.0.1

    // 區網的行為和改動前相同（逐一窮舉 tailnet＝false 的組合，對照原本的 if 鏈）
    for (int m = 0; m < 16; ++m) {
        const bool onLink = m & 1, single = m & 2, quic = m & 4, vpn = m & 8;
        int calls = 0;
        const Decision d = run(onLink, false, single, quic, vpn, &calls);
        Decision want;
        bool wantProbe = false;
        if (!onLink) {
            want = Decision::NotOnLink;
        }
        else if (single && quic) {
            want = Decision::QuicSinglePath;
        }
        else {
            wantProbe = true;
            want = vpn ? Decision::Vpn : (single ? Decision::RepairSingle : Decision::MultiLink);
        }
        CHECK(d == want);
        CHECK((calls == 1) == wantProbe);  // VPN 查詢（要做 TCP 連線）只在原本會查的情況查
        CHECK(flatml::requested(d) == (want == Decision::RepairSingle || want == Decision::MultiLink));
    }

    // Tailscale：介面是 /32，activeOnLink 為否、VPN 查詢為真，仍要求；開著 MP-QUIC 時不要求；不做 VPN 查詢
    {
        int calls = 0;
        Decision d = run(false, true, true, false, true, &calls);
        CHECK(d == Decision::Tailnet);
        CHECK(flatml::requested(d));
        d = run(false, true, true, true, true, &calls);
        CHECK(d == Decision::TailnetQuic);
        CHECK(!flatml::requested(d));
        // 頭盔熱點（singlePath 為否）＋MP-QUIC：同樣不要求（不能讓 QUIC 被關掉）
        d = run(true, true, false, true, false, &calls);
        CHECK(d == Decision::TailnetQuic);
        CHECK(calls == 0);
    }

    if (g_fail == 0) {
        std::printf("flat_ml_policy_test: all passed\n");
    }
    return g_fail == 0 ? 0 : 1;
}
