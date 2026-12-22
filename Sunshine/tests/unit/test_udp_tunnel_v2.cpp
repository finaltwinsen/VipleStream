/**
 * @file tests/unit/test_udp_tunnel_v2.cpp
 * @brief §RELAY-UDP-V2：中繼隧道第二版封包（編解碼、固定測試向量、重放視窗、配置訊息解析）。
 */
#include "../tests_common.h"

#include <src/udp_tunnel.h>
#include <src/udp_tunnel_alloc.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace {
  using namespace udp_tunnel;
  using token_t = std::array<std::uint8_t, TOKEN_LEN>;
  using bytes_t = std::vector<std::uint8_t>;

  token_t make_token(std::uint8_t first) {
    token_t t;
    for (std::size_t i = 0; i < t.size(); ++i) {
      t[i] = static_cast<std::uint8_t>(first + i);
    }
    return t;
  }

  Flow v2_flow(const token_t &send, const token_t &recv, std::uint16_t id = 0x1234) {
    Flow f;
    f.flow_id = id;
    f.proto = 2;
    f.send_token = send;
    f.recv_token = recv;
    return f;
  }

  bytes_t text_bytes(const std::string &s) {
    return {s.begin(), s.end()};
  }

  std::string to_hex(const bytes_t &b) {
    static const char *const H = "0123456789abcdef";
    std::string s;
    for (auto v : b) {
      s += H[v >> 4];
      s += H[v & 15];
    }
    return s;
  }

  struct parsed_t {
    parse_e result;
    std::uint64_t seq = 0;
    std::uint16_t src = 0;
    std::uint16_t dst = 0;
    std::string payload;
  };

  parsed_t parse(const Flow &f, const bytes_t &pkt) {
    parsed_t p {};
    const std::uint8_t *payload = nullptr;
    std::size_t len = 0;
    p.result = parse_packet_v2(f, pkt.data(), pkt.size(), p.seq, p.src, p.dst, payload, len);
    if (p.result == parse_e::ok) {
      p.payload.assign(reinterpret_cast<const char *>(payload), len);
    }
    return p;
  }

  bytes_t encode(const Flow &f, std::uint64_t seq, const std::string &payload, std::uint16_t src = 47998, std::uint16_t dst = 50000) {
    const auto p = text_bytes(payload);
    bytes_t out;
    EXPECT_TRUE(encode_packet_v2(f, seq, src, dst, p.data(), p.size(), out));
    return out;
  }

  // 主機、client、中繼三邊共用的測試向量：key=00..0f、flow_id=0x1234、src=47998、dst=50000、
  // seq=0x010203040506、payload="viple"。預期值是用 Python 的 hmac／hashlib 另外算的，不是這份程式的輸出
  TEST(UdpTunnelV2, SharedVector) {
    const auto key = make_token(0x00);
    const auto pkt = encode(v2_flow(key, make_token(0x80)), 0x010203040506ull, "viple");
    EXPECT_EQ(to_hex(pkt), "565102001234bb7ec350010203040506"
                           "1ae6b53406384852e8435a6c41797906"
                           "7669706c65");

    const auto got = parse(v2_flow(make_token(0x80), key), pkt);
    ASSERT_EQ(got.result, parse_e::ok);
    EXPECT_EQ(got.seq, 0x010203040506ull);
    EXPECT_EQ(got.src, 47998);
    EXPECT_EQ(got.dst, 50000);
    EXPECT_EQ(got.payload, "viple");
  }

  TEST(UdpTunnelV2, DirectionKeysAreNotInterchangeable) {
    const auto host = v2_flow(make_token(0x10), make_token(0x20));
    const auto pkt = encode(host, 1, "x");
    EXPECT_EQ(parse(host, pkt).result, parse_e::rejected);  // 自己送的被彈回來
    EXPECT_EQ(parse(v2_flow(make_token(0x40), make_token(0x30)), pkt).result, parse_e::rejected);
  }

  TEST(UdpTunnelV2, EveryByteIsAuthenticated) {
    const auto key = make_token(1);
    const auto rx = v2_flow(make_token(0x90), key);
    const auto pkt = encode(v2_flow(key, make_token(0x90)), 7, "payload");
    ASSERT_EQ(parse(rx, pkt).result, parse_e::ok);
    for (std::size_t i = 0; i < pkt.size(); ++i) {
      auto bad = pkt;
      bad[i] ^= 0x01;
      EXPECT_NE(parse(rx, bad).result, parse_e::ok) << "byte " << i;
    }
    auto shorter = pkt;
    shorter.pop_back();
    EXPECT_EQ(parse(rx, shorter).result, parse_e::rejected);
    auto longer = pkt;
    longer.push_back(0);
    EXPECT_EQ(parse(rx, longer).result, parse_e::rejected);
  }

  // 欄位不合法但 HMAC 是對的：也不可以收
  TEST(UdpTunnelV2, MalformedFieldsRejectedEvenWithValidTag) {
    const auto key = make_token(1);
    const auto rx = v2_flow(make_token(0x90), key);
    const auto resign = [&](bytes_t pkt) {
      bytes_t signed_part(pkt.begin(), pkt.begin() + v2::TAG_OFFSET);
      signed_part.insert(signed_part.end(), pkt.begin() + v2::HEADER_LEN, pkt.end());
      compute_hmac16(key, signed_part.data(), signed_part.size(), pkt.data() + v2::TAG_OFFSET);
      return pkt;
    };
    const auto pkt = encode(v2_flow(key, make_token(0x90)), 5, "p");
    ASSERT_EQ(parse(rx, resign(pkt)).result, parse_e::ok);

    auto version = pkt;
    version[2] = 0x03;
    EXPECT_EQ(parse(rx, resign(version)).result, parse_e::rejected);
    auto reserved = pkt;
    reserved[3] = 1;
    EXPECT_EQ(parse(rx, resign(reserved)).result, parse_e::rejected);
    auto zero = pkt;
    std::fill(zero.begin() + 10, zero.begin() + 16, std::uint8_t {0});
    EXPECT_EQ(parse(rx, resign(zero)).result, parse_e::rejected);
    auto huge = pkt;
    huge.resize(v2::MAX_PACKET_LEN + 1);
    EXPECT_EQ(parse(rx, resign(huge)).result, parse_e::rejected);
  }

  TEST(UdpTunnelV2, SizeAndSequenceLimits) {
    const auto key = make_token(1);
    const auto tx = v2_flow(key, make_token(0x90));
    const auto rx = v2_flow(make_token(0x90), key);
    const bytes_t payload(v2::MAX_PAYLOAD_LEN + 1, 0xAB);
    bytes_t out;
    EXPECT_EQ(v2::MAX_PAYLOAD_LEN, 2016u);
    ASSERT_TRUE(encode_packet_v2(tx, v2::SEQ_MAX, 1, 2, payload.data(), v2::MAX_PAYLOAD_LEN, out));
    EXPECT_EQ(out.size(), 2048u);
    const auto got = parse(rx, out);
    ASSERT_EQ(got.result, parse_e::ok);
    EXPECT_EQ(got.seq, v2::SEQ_MAX);
    EXPECT_EQ(got.payload.size(), v2::MAX_PAYLOAD_LEN);

    EXPECT_FALSE(encode_packet_v2(tx, 1, 1, 2, payload.data(), v2::MAX_PAYLOAD_LEN + 1, out));
    EXPECT_TRUE(out.empty());
    EXPECT_FALSE(encode_packet_v2(tx, 0, 1, 2, payload.data(), 1, out));
    EXPECT_FALSE(encode_packet_v2(tx, v2::SEQ_MAX + 1, 1, 2, payload.data(), 1, out));

    ASSERT_TRUE(encode_packet_v2(tx, 1, 1, 2, nullptr, 0, out));  // 空酬載
    EXPECT_EQ(out.size(), v2::HEADER_LEN);
    EXPECT_EQ(parse(rx, out).result, parse_e::ok);
    out.pop_back();
    EXPECT_NE(parse(rx, out).result, parse_e::ok);
  }

  TEST(UdpTunnelV2, VersionsDoNotMix) {
    const auto key = make_token(1);
    Flow v1;
    v1.flow_id = 0x1234;
    v1.token = key;
    const auto v2f = v2_flow(key, key);  // 刻意同一把金鑰：擋下來的要是版本，不是 HMAC
    const auto body = text_bytes("hello");

    bytes_t old_pkt;
    encode_packet(v1, 10, 20, body.data(), body.size(), old_pkt);
    ASSERT_EQ(old_pkt.size(), HEADER_LEN + body.size());
    const auto new_pkt = encode(v2f, 1, "hello");

    std::uint16_t s = 0, d = 0;
    const std::uint8_t *p = nullptr;
    std::size_t n = 0;
    EXPECT_TRUE(parse_packet(v1, old_pkt.data(), old_pkt.size(), s, d, p, n));
    EXPECT_FALSE(parse_packet(v1, new_pkt.data(), new_pkt.size(), s, d, p, n));
    EXPECT_EQ(parse(v2f, new_pkt).result, parse_e::ok);
    EXPECT_EQ(parse(v2f, old_pkt).result, parse_e::rejected);
    // 拿第二版的 flow 去用第一版的函式（全 0 的共用 token）也不行，反過來一樣
    EXPECT_FALSE(parse_packet(v2f, old_pkt.data(), old_pkt.size(), s, d, p, n));
    bytes_t out {1};
    encode_packet(v2f, 10, 20, body.data(), body.size(), out);
    EXPECT_TRUE(out.empty());
    EXPECT_FALSE(encode_packet_v2(v1, 1, 10, 20, body.data(), body.size(), out));
    EXPECT_EQ(parse(v1, new_pkt).result, parse_e::not_ours);
  }

  // WebSocket 載體把每個封包交給每條隧道：別條 flow 的不可以算成這條的丟棄
  TEST(UdpTunnelV2, OtherFlowsAreNotCountedAsRejected) {
    const auto rx = v2_flow(make_token(1), make_token(2), 100);
    EXPECT_EQ(parse(rx, encode(v2_flow(make_token(2), make_token(1), 101), 1, "x")).result, parse_e::not_ours);
    Flow other;
    other.flow_id = 101;
    other.token = make_token(2);
    bytes_t pkt;
    encode_packet(other, 1, 2, nullptr, 0, pkt);
    EXPECT_EQ(parse(rx, pkt).result, parse_e::not_ours);
    EXPECT_EQ(parse(rx, {}).result, parse_e::not_ours);
  }

  TEST(UdpTunnelV2Window, Boundaries) {
    v2::replay_window_t w;
    EXPECT_FALSE(w.accept(0));
    EXPECT_FALSE(w.accept(v2::SEQ_MAX + 1));
    EXPECT_TRUE(w.accept(1));
    EXPECT_FALSE(w.accept(1));
    EXPECT_TRUE(w.accept(5000));
    EXPECT_TRUE(w.accept(5000 - 2047));  // 視窗裡最舊的一格
    EXPECT_FALSE(w.accept(5000 - 2047));
    EXPECT_FALSE(w.accept(5000 - 2048));  // 剛好太舊
    EXPECT_FALSE(w.accept(1));
    EXPECT_EQ(w.max_seq(), 5000u);
    EXPECT_TRUE(w.accept(4999));
    EXPECT_EQ(w.max_seq(), 5000u);  // 晚到的不會把最大值拉回去
    EXPECT_FALSE(w.accept(5000));
    w.reset();
    EXPECT_TRUE(w.accept(1));
  }

  // 位元圖是循環使用的：往前推時，跳過的序號那幾格要清掉，還在視窗裡的不可以清掉
  TEST(UdpTunnelV2Window, AdvanceClearsOnlySkippedSlots) {
    for (const std::uint64_t gap : {1ull, 2ull, 63ull, 64ull, 65ull, 2046ull, 2047ull, 2048ull, 2049ull, 100000ull}) {
      v2::replay_window_t w;
      for (std::uint64_t s = 1; s <= 4096; ++s) {
        ASSERT_TRUE(w.accept(s));
      }
      const auto top = 4096 + gap;
      ASSERT_TRUE(w.accept(top)) << gap;
      for (std::uint64_t s = top - 2100; s <= top; ++s) {
        const bool expected = s > 4096 && s < top && top - s < v2::replay_window_t::SIZE;
        ASSERT_EQ(w.accept(s), expected) << "gap " << gap << " seq " << s;
      }
    }
  }

  TEST(UdpTunnelV2Window, ReachesTheLastSequence) {
    v2::replay_window_t w;
    EXPECT_TRUE(w.accept(v2::SEQ_MAX - 1));
    EXPECT_TRUE(w.accept(v2::SEQ_MAX));
    EXPECT_FALSE(w.accept(v2::SEQ_MAX));
    EXPECT_TRUE(w.accept(v2::SEQ_MAX - 2047));
    EXPECT_FALSE(w.accept(v2::SEQ_MAX - 2048));
  }

  TEST(UdpTunnelV2Seq, StartsAtOneAndNeverWraps) {
    v2::seq_counter_t c;
    EXPECT_EQ(c.next(), 1u);
    EXPECT_EQ(c.next(), 2u);
    c.reset();
    EXPECT_EQ(c.next(), 1u);
    v2::seq_counter_t end {v2::SEQ_MAX - 1};
    EXPECT_EQ(end.next(), v2::SEQ_MAX);
    EXPECT_EQ(end.next(), 0u);
    EXPECT_EQ(end.next(), 0u);
  }

  TEST(UdpTunnelV2Seq, ConcurrentSendersNeverShareASequence) {
    v2::seq_counter_t c;
    std::vector<std::uint64_t> got[4];
    std::vector<std::thread> threads;
    for (auto &mine : got) {
      threads.emplace_back([&c, &mine] {
        for (int i = 0; i < 20000; ++i) {
          mine.push_back(c.next());
        }
      });
    }
    for (auto &t : threads) {
      t.join();
    }
    std::vector<std::uint64_t> all;
    for (const auto &mine : got) {
      all.insert(all.end(), mine.begin(), mine.end());
    }
    std::sort(all.begin(), all.end());
    ASSERT_EQ(all.size(), 80000u);
    EXPECT_EQ(all.front(), 1u);
    EXPECT_EQ(all.back(), 80000u);
    EXPECT_EQ(std::adjacent_find(all.begin(), all.end()), all.end());
  }

  TEST(UdpTunnelV2DropLog, FirstImmediatelyThenThrottled) {
    v2::rx_drop_stats_t s;
    const auto t0 = v2::rx_drop_stats_t::clock::time_point {} + std::chrono::hours(1);
    auto r = s.note(true, t0);
    EXPECT_TRUE(r.should_log);
    EXPECT_EQ(r.replayed, 1u);
    EXPECT_EQ(r.rejected, 0u);
    EXPECT_FALSE(s.note(true, t0 + std::chrono::seconds(1)).should_log);
    EXPECT_FALSE(s.note(false, t0 + std::chrono::milliseconds(9999)).should_log);
    r = s.note(true, t0 + std::chrono::seconds(10));
    EXPECT_TRUE(r.should_log);
    EXPECT_EQ(r.replayed, 2u);  // 只算上一行之後的
    EXPECT_EQ(r.rejected, 1u);
    EXPECT_EQ(s.replayed_total(), 3u);
    EXPECT_EQ(s.rejected_total(), 1u);
  }

  const std::string K1 = "000102030405060708090a0b0c0d0e0f";
  const std::string K2 = "101112131415161718191A1B1C1D1E1F";

  std::string v2_msg(const std::string &extra = "", const std::string &send = K1, const std::string &recv = K2) {
    return R"({"type":"udp_tunnel_allocated","flow_id":4660,"relay_udp_host":"relay.example","relay_udp_port":9999,)"
           R"("role":"b","remote_uuid":"tunnel-udp-1","proto":2,"send_token":")" +
           send + R"(","recv_token":")" + recv + "\"" + extra + "}";
  }

  TEST(UdpTunnelAlloc, V1StaysAsBefore) {
    const auto r = parse_allocated(R"({"type": "udp_tunnel_allocated", "request_id": "abc", "flow_id": 7, "token": ")" + K1 +
                                   R"(", "relay_udp_host": "relay.example", "relay_udp_port": 9999, "role": "a", "remote_uuid": "peer"})");
    ASSERT_EQ(r.error, nullptr);
    EXPECT_TRUE(r.flow.valid());
    EXPECT_EQ(r.flow.proto, 1);
    EXPECT_EQ(r.flow.flow_id, 7);
    EXPECT_EQ(r.flow.token, make_token(0));
    EXPECT_EQ(r.flow.relay_udp_host, "relay.example");
    EXPECT_EQ(r.flow.relay_udp_port, 9999);
    EXPECT_EQ(r.flow.remote_uuid, "peer");
    EXPECT_TRUE(r.flow.is_side_a);
  }

  TEST(UdpTunnelAlloc, V2) {
    const auto r = parse_allocated(v2_msg());
    ASSERT_EQ(r.error, nullptr);
    EXPECT_EQ(r.flow.flow_id, 0x1234);
    EXPECT_EQ(r.flow.proto, 2);
    EXPECT_EQ(r.flow.send_token, make_token(0x00));
    EXPECT_EQ(r.flow.recv_token, make_token(0x10));
    EXPECT_EQ(r.flow.token, token_t {});
    EXPECT_FALSE(r.flow.is_side_a);
    EXPECT_EQ(r.flow.remote_uuid, "tunnel-udp-1");
  }

  TEST(UdpTunnelAlloc, V2NeverFallsBackToTheSharedToken) {
    const auto extra = R"(,"token":")" + K1 + "\"";
    const auto ok = parse_allocated(v2_msg(extra));
    ASSERT_EQ(ok.error, nullptr);
    EXPECT_EQ(ok.flow.proto, 2);
    EXPECT_EQ(ok.flow.token, token_t {});
    const auto bad = parse_allocated(v2_msg(extra, "zz"));
    EXPECT_NE(bad.error, nullptr);
    EXPECT_FALSE(bad.flow.valid());
  }

  TEST(UdpTunnelAlloc, InvalidMessagesGiveNoFlow) {
    const std::vector<std::string> bad = {
      "",
      "not json",
      "[1,2]",
      v2_msg("", ""),
      v2_msg("", K1, ""),
      v2_msg("", K1.substr(2)),
      v2_msg("", K1 + "00"),
      v2_msg("", K1, K1),
      R"({"flow_id":1,"role":"a","proto":2,"token":")" + K1 + "\"}",
      R"({"flow_id":1,"role":"a","proto":3,"token":")" + K1 + "\"}",
      R"({"flow_id":1,"role":"a","proto":"2","token":")" + K1 + "\"}",
      R"({"flow_id":1,"role":"a","proto":null,"token":")" + K1 + "\"}",
      R"({"flow_id":1,"role":"c","proto":2,"send_token":")" + K1 + R"(","recv_token":")" + K2 + "\"}",
      R"({"flow_id":0,"token":")" + K1 + "\"}",
      R"({"flow_id":65536,"token":")" + K1 + "\"}",
      R"({"flow_id":-1,"token":")" + K1 + "\"}",
      R"({"token":")" + K1 + "\"}",
      R"({"flow_id":1})",
      // 新格式的金鑰但沒有 proto：不猜版本
      R"({"flow_id":1,"role":"a","send_token":")" + K1 + R"(","recv_token":")" + K2 + "\"}",
    };
    for (const auto &m : bad) {
      const auto r = parse_allocated(m);
      EXPECT_NE(r.error, nullptr) << m;
      EXPECT_FALSE(r.flow.valid()) << m;
    }
  }

  // remote_uuid 是對方自己取的：取成欄位名稱也不可以影響版本或金鑰的判讀
  TEST(UdpTunnelAlloc, PeerNameCannotImpersonateAField) {
    const auto r = parse_allocated(R"({"remote_uuid":"proto","flow_id":2,"token":")" + K1 + R"(","role":"b"})");
    ASSERT_EQ(r.error, nullptr);
    EXPECT_EQ(r.flow.proto, 1);
    EXPECT_EQ(r.flow.flow_id, 2);
    EXPECT_EQ(r.flow.remote_uuid, "proto");
  }
}  // namespace
