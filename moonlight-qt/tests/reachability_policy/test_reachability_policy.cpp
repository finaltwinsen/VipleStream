// §P4-TUNNEL-1212（client 匿名 log 同批）：LAN 與 VPN 的可達性判斷（reachabilitypolicy.h）。
// 對應 C 節 VPN 路徑判定：PPPoE（1492）與部分路由器（1480）的區網不可以被當成 VPN，
// 私網同子網一定算 LAN，明確的 VPN 特徵與 MTU 小於 1400 才算 VPN。
// 只用標頭，不依賴 Qt／網路。用法：bash build.sh
#include "../../app/backend/reachabilitypolicy.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {
  int g_failed = 0;
  int g_checks = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    ++g_checks;                                                       \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failed;                                                     \
    }                                                                 \
  } while (0)

  using namespace ReachabilityPolicy;
  Inputs in() { return Inputs {}; }
}  // namespace

int main() {
  // 明確的 VPN 類型：Virtual／PPP／point-to-point 優先於同子網
  {
    auto v = in();
    v.isVirtual = true;
    v.peerIsRfc1918 = true;
    v.sameSubnet = true;
    auto r = classify(v);
    CHECK(r.kind == Kind::Vpn && r.reason == Reason::VirtualOrPpp);
    v = in();
    v.isPpp = true;
    r = classify(v);
    CHECK(r.kind == Kind::Vpn && r.reason == Reason::VirtualOrPpp);
    v = in();
    v.isPointToPoint = true;
    v.peerIsRfc1918 = true;
    v.sameSubnet = true;
    r = classify(v);
    CHECK(r.kind == Kind::Vpn && r.reason == Reason::PointToPoint);
    v = in();
    v.hasExplicitVpnEvidence = true;
    v.peerIsRfc1918 = true;
    v.sameSubnet = true;
    r = classify(v);
    CHECK(r.kind == Kind::Vpn && r.reason == Reason::ExplicitVpn);
  }

  // 私網同子網是最強的 LAN 證據：PPPoE／路由器的 MTU 再小也不影響
  {
    for (int mtu : {0, 1500, 1492, 1480, 1400, 1399, 1280, 576}) {
      auto v = in();
      v.peerIsRfc1918 = true;
      v.sameSubnet = true;
      v.mtu = mtu;
      const auto r = classify(v);
      CHECK(r.kind == Kind::Lan && r.reason == Reason::PrivateSameSubnet);
    }
    // 公網同子網（少見的 CGNAT 外）也照同子網判 LAN
    auto v = in();
    v.sameSubnet = true;
    v.mtu = 1480;
    auto r = classify(v);
    CHECK(r.kind == Kind::Lan && r.reason == Reason::SameSubnet);
  }

  // MTU 門檻：小於 1400 才算 VPN；1400 以上不因 MTU 判 VPN
  {
    auto v = in();
    v.mtu = 1400;
    auto r = classify(v);
    CHECK(r.kind == Kind::Unknown && r.reason == Reason::NoMatch);
    v.mtu = 1399;
    r = classify(v);
    CHECK(r.kind == Kind::Vpn && r.reason == Reason::MtuTooSmall);
    v.mtu = 1480;
    v.sameSubnet = true;
    r = classify(v);
    CHECK(r.kind == Kind::Lan && r.reason == Reason::SameSubnet);
    v.sameSubnet = false;
    r = classify(v);
    CHECK(r.kind == Kind::Unknown && r.reason == Reason::NoMatch);
    // MTU 0＝作業系統沒回報，不當 VPN
    v.mtu = 0;
    r = classify(v);
    CHECK(r.kind == Kind::Unknown && r.reason == Reason::NoMatch);
  }

  // 沒有任何特徵：Unknown，呼叫端照舊不亂切換
  {
    const auto r = classify(in());
    CHECK(r.kind == Kind::Unknown && r.reason == Reason::NoMatch);
  }

  // log 用的固定代碼
  CHECK(std::strcmp(kindCode(Kind::Lan), "lan") == 0);
  CHECK(std::strcmp(kindCode(Kind::Vpn), "vpn") == 0);
  CHECK(std::strcmp(kindCode(Kind::Unknown), "unknown") == 0);
  CHECK(std::strcmp(reasonCode(Reason::VirtualOrPpp), "virtual_or_ppp") == 0);
  CHECK(std::strcmp(reasonCode(Reason::PointToPoint), "point_to_point") == 0);
  CHECK(std::strcmp(reasonCode(Reason::ExplicitVpn), "explicit_vpn") == 0);
  CHECK(std::strcmp(reasonCode(Reason::PrivateSameSubnet), "private_same_subnet") == 0);
  CHECK(std::strcmp(reasonCode(Reason::MtuTooSmall), "mtu_too_small") == 0);
  CHECK(std::strcmp(reasonCode(Reason::SameSubnet), "same_subnet") == 0);
  CHECK(std::strcmp(reasonCode(Reason::NoMatch), "no_match") == 0);
  CHECK(kVpnMtuThreshold == 1400);

  std::printf("reachability_policy: %d checks, %d failure(s)\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
