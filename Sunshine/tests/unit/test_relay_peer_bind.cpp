/**
 * @file tests/unit/test_relay_peer_bind.cpp
 * @brief 中繼隧道 peer UUID 宣告的純邏輯（src/relay_peer_bind.h）：解析、比對、緩衝挑選。
 */
#include "../tests_common.h"

#include <src/relay_peer_bind.h>

#include <string>
#include <vector>

namespace {
  using namespace relay_peer_bind;

  struct fake_flow_t {
    int flow_id = 0;
    std::string remote_uuid;
  };

  TEST(RelayPeerBind, ParsesDeclarationFromPath) {
    const auto absent = parse_path("/launch?appid=1&rikey=00&uniqueid=0123456789ABCDEF");
    EXPECT_FALSE(absent.declared);

    const auto ok = parse_path("/launch?appid=1&viplerelay_tunnels=tunnel-12345678-abcdef,udptun-12345678-123456&rikeyid=1");
    ASSERT_TRUE(ok.declared);
    ASSERT_TRUE(ok.valid);
    ASSERT_EQ(ok.peers.size(), 2u);
    EXPECT_EQ(ok.peers[0], "tunnel-12345678-abcdef");
    EXPECT_EQ(ok.peers[1], "udptun-12345678-123456");

    // 放在 relay_auth 的三個簽章參數之前（簽章 target 含完整 query）仍抓得到
    const auto beforeAuth = parse_path("/resume?appid=1&viplerelay_tunnels=tunnel-aaaaaaaa-111111"
                                       "&viplerelay_nonce=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
                                       "&viplerelay_cert=00&viplerelay_sig=00");
    ASSERT_TRUE(beforeAuth.declared);
    ASSERT_TRUE(beforeAuth.valid);
    ASSERT_EQ(beforeAuth.peers.size(), 1u);
    EXPECT_EQ(beforeAuth.peers[0], "tunnel-aaaaaaaa-111111");

    const auto atStart = parse_path("/launch?viplerelay_tunnels=tunnel-abcdef01-222222");
    ASSERT_TRUE(atStart.declared);
    EXPECT_TRUE(atStart.valid);
    ASSERT_EQ(atStart.peers.size(), 1u);
    EXPECT_EQ(atStart.peers[0], "tunnel-abcdef01-222222");
  }

  TEST(RelayPeerBind, RejectsMalformedAndBounded) {
    // present 但空值／缺 '='／重複／空項目／非法字元都算有宣告但不合法
    for (const char *path : {
           "/launch?viplerelay_tunnels=",
           "/launch?viplerelay_tunnels",
           "/launch?viplerelay_tunnels=tunnel-a,tunnel-a",
           "/launch?viplerelay_tunnels=tunnel-a,",
           "/launch?viplerelay_tunnels=,tunnel-a",
           "/launch?viplerelay_tunnels=tunnel%2Da",
           "/launch?viplerelay_tunnels=tunnel-a%0a",
           "/launch?viplerelay_tunnels=tunnel-a;rm",
         }) {
      const auto p = parse_path(path);
      EXPECT_TRUE(p.declared) << path;
      EXPECT_FALSE(p.valid) << path;
      EXPECT_TRUE(p.peers.empty()) << path;
    }

    // 數量上限 4
    const auto four = parse_path("/launch?viplerelay_tunnels=a,b,c,d");
    EXPECT_TRUE(four.valid);
    EXPECT_EQ(four.peers.size(), 4u);
    const auto five = parse_path("/launch?viplerelay_tunnels=a,b,c,d,e");
    EXPECT_FALSE(five.valid);

    // 單項長度上限 64
    const std::string ok64(64, 'a');
    const std::string bad65(65, 'a');
    EXPECT_TRUE(parse_value(ok64).valid);
    EXPECT_FALSE(parse_value(bad65).valid);

    // 總長度上限 256
    std::string tooLong;
    for (int i = 0; i < 5; i++) {
      if (i) tooLong += ',';
      tooLong += std::string(60, static_cast<char>('a' + i));
    }
    EXPECT_GT(tooLong.size(), kMaxParamLen);
    EXPECT_FALSE(parse_value(tooLong).valid);

    EXPECT_TRUE(parse_value("tunnel-1.2_3-abc").valid);
  }

  TEST(RelayPeerBind, MatchesDeclaredOverLegacy) {
    peer_list_t declared;
    declared.declared = true;
    declared.valid = true;
    declared.peers = {"tunnel-11111111-aaaaaa", "udptun-11111111-bbbbbb"};
    peer_list_t malformed;
    malformed.declared = true;
    malformed.valid = false;
    peer_list_t legacy;
    legacy.declared = false;

    const std::vector<peer_list_t> only_declared{declared, malformed};
    EXPECT_TRUE(match_openings(only_declared, "tunnel-11111111-aaaaaa") == match_e::declared);
    EXPECT_TRUE(match_openings(only_declared, "udptun-11111111-bbbbbb") == match_e::declared);
    EXPECT_TRUE(match_openings(only_declared, "tunnel-99999999-ffffff") == match_e::none);
    EXPECT_TRUE(match_openings(only_declared, "") == match_e::none);

    // 另一台裝置後來的開場不覆蓋原清單：兩份清單都保留，各自對號
    peer_list_t second;
    second.declared = true;
    second.valid = true;
    second.peers = {"tunnel-22222222-cccccc"};
    const std::vector<peer_list_t> both{declared, second};
    EXPECT_TRUE(match_openings(both, "tunnel-11111111-aaaaaa") == match_e::declared);
    EXPECT_TRUE(match_openings(both, "tunnel-22222222-cccccc") == match_e::declared);
    EXPECT_TRUE(match_openings(both, "tunnel-33333333-dddddd") == match_e::none);

    // 舊 client 沒宣告：維持寬鬆規則；但宣告清單內仍標成 declared
    const std::vector<peer_list_t> mixed{declared, legacy};
    EXPECT_TRUE(match_openings(mixed, "tunnel-11111111-aaaaaa") == match_e::declared);
    EXPECT_TRUE(match_openings(mixed, "tunnel-anything") == match_e::legacy);
    const std::vector<peer_list_t> legacy_only{legacy};
    EXPECT_TRUE(match_openings(legacy_only, "attacker") == match_e::legacy);
  }

  TEST(RelayPeerBind, BufferSelectionDropsGarbage) {
    peer_list_t declared;
    declared.declared = true;
    declared.valid = true;
    declared.peers = {"udptun-11111111-aaaaaa"};
    peer_list_t legacy;
    legacy.declared = false;

    // 只有宣告清單時：不在清單上的垃圾不得進緩衝
    const std::vector<peer_list_t> declared_only{declared};
    EXPECT_TRUE(allow_buffer(declared_only, "udptun-11111111-aaaaaa"));
    EXPECT_FALSE(allow_buffer(declared_only, "udptun-99999999-ffffff"));
    // 尚未有任何開場紀錄：照舊先收
    EXPECT_TRUE(allow_buffer({}, "udptun-anything"));
    // 舊 client 開場：照舊收
    EXPECT_TRUE(allow_buffer({legacy}, "udptun-anything"));
    // 有宣告清單又有舊開場：清單外的垃圾仍不可擠掉正牌，但舊規則下允許進緩衝
    EXPECT_TRUE(allow_buffer({declared, legacy}, "udptun-anything"));
  }

  TEST(RelayPeerBind, RoutesAndPicksForSession) {
    peer_list_t declared;
    declared.declared = true;
    declared.valid = true;
    declared.peers = {"udptun-11111111-aaaaaa"};
    peer_list_t malformed;
    malformed.declared = true;
    malformed.valid = false;
    peer_list_t legacy;
    legacy.declared = false;

    EXPECT_TRUE(route_to_session(declared, "udptun-11111111-aaaaaa") == flow_route_e::accept_declared);
    EXPECT_TRUE(route_to_session(declared, "udptun-22222222-bbbbbb") == flow_route_e::reject_mismatch);
    EXPECT_TRUE(route_to_session(malformed, "udptun-11111111-aaaaaa") == flow_route_e::reject_invalid);
    EXPECT_TRUE(route_to_session(legacy, "udptun-anything") == flow_route_e::accept_legacy);
    EXPECT_TRUE(session_accepts(declared, "udptun-11111111-aaaaaa"));
    EXPECT_FALSE(session_accepts(declared, "udptun-22222222-bbbbbb"));
    EXPECT_TRUE(session_accepts(legacy, "udptun-22222222-bbbbbb"));

    std::vector<fake_flow_t> buffered{
      {1, "udptun-99999999-ffffff"},  // 別場或垃圾
      {2, "udptun-11111111-aaaaaa"},  // 這場的正牌
      {3, "udptun-22222222-bbbbbb"},
    };
    auto peer_of = [](const fake_flow_t &f) { return f.remote_uuid; };
    EXPECT_EQ(pick_buffered(buffered, declared, peer_of), 1u);
    EXPECT_EQ(pick_buffered(buffered, malformed, peer_of), buffered.size());
    // 舊 client 的場次先挑到第一筆
    EXPECT_EQ(pick_buffered(buffered, legacy, peer_of), 0u);

    const auto taken = take_buffered_matching(buffered, declared, peer_of);
    ASSERT_EQ(taken.size(), 1u);
    EXPECT_EQ(taken[0].flow_id, 2);
    ASSERT_EQ(buffered.size(), 2u);
    EXPECT_EQ(buffered[0].flow_id, 1);
    EXPECT_EQ(buffered[1].flow_id, 3);

    // 沒有任何一筆符合時不取走任何東西
    std::vector<fake_flow_t> none{};
    EXPECT_TRUE(take_buffered_matching(none, declared, peer_of).empty());
  }

  TEST(RelayPeerBind, LogIdNeverExceedsEightChars) {
    EXPECT_EQ(log_id("udptun-12345678-abcdef"), "udptun~cdef");
    EXPECT_EQ(log_id("abc"), "abc");
    EXPECT_LE(log_id(std::string(200, 'x')).size(), 11u);
  }
}  // namespace
