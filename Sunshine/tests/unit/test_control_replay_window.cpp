/**
 * @file tests/unit/test_control_replay_window.cpp
 * @brief §CTRL-REPLAY（R022）：client→host 加密控制訊息的防重放視窗（src/control_replay_window.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_control_replay_window（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/control_replay_window.h>

#include <algorithm>
#include <random>
#include <string>
#include <vector>

namespace cr = ctrl_replay;
using namespace std::chrono_literals;

namespace {
  /// 收一則：能收就記下（等於 stream.cpp 的 IDX_ENCRYPTED：check → 解密成功 → mark）
  bool take(cr::window_t &w, std::uint32_t seq) {
    if (w.check(seq) != cr::verdict_e::fresh) {
      return false;
    }
    w.mark(seq);
    return true;
  }

  /// 模擬一則加密控制訊息。mac 代替 GCM 的 tag：只有知道 key 的人算得出來
  struct packet_t {
    std::uint32_t seq;
    std::string payload;
    std::size_t mac;
  };

  constexpr std::uint64_t k_key = 0x5EC7E7;

  std::size_t mac_of(std::uint32_t iv_seq, const std::string &payload) {
    return std::hash<std::string> {}(std::to_string(k_key) + '/' + std::to_string(iv_seq) + '/' + payload);
  }

  /// V2：整個 seq 都進 IV。legacy：只有低 8 位元進 IV
  std::uint32_t iv_of(std::uint32_t seq, bool v2) {
    return v2 ? seq : (seq & 0xFF);
  }

  packet_t seal(std::uint32_t seq, std::string payload, bool v2 = true) {
    const auto mac = mac_of(iv_of(seq, v2), payload);
    return {seq, std::move(payload), mac};
  }

  /// host 的收件端（照 stream.cpp 的順序）
  struct host_t {
    bool v2 = true;
    bool guard = true;  ///< 改之前＝false
    cr::window_t window;
    std::vector<std::string> executed;
    int decrypt_failures = 0;
    int dropped = 0;

    void receive(const packet_t &p) {
      const bool use_window = guard && v2;
      if (use_window && window.check(p.seq) != cr::verdict_e::fresh) {
        ++dropped;
        return;
      }
      if (mac_of(iv_of(p.seq, v2), p.payload) != p.mac) {
        ++decrypt_failures;
        return;
      }
      if (use_window) {
        window.mark(p.seq);
      }
      executed.push_back(p.payload);
    }
  };
}  // namespace

// ── 重現：錄下的密文再送一次 ──────────────────────────────────────────────

// 改之前：同一段密文再送一次照樣執行（缺陷的重現）。改之後：只執行一次
TEST(CtrlReplay, ReproCapturedKeystrokeIsReplayed) {
  const auto enter = seal(41, "key-down Enter");

  host_t before;
  before.guard = false;
  before.receive(enter);
  before.receive(enter);
  before.receive(enter);
  EXPECT_EQ(before.executed.size(), 3u) << "改之前重放照樣執行";

  host_t after;
  after.receive(enter);
  after.receive(enter);
  after.receive(enter);
  EXPECT_EQ(after.executed.size(), 1u);
  EXPECT_EQ(after.dropped, 2);
  EXPECT_EQ(after.decrypt_failures, 0);  // 重放不會走到解密，不會被當成竄改而收掉場次
}

// 攻擊者沒有金鑰：改 seq 讓它看起來是新的，V2 就解不開，也推不動視窗
TEST(CtrlReplay, ForgedSeqCannotAdvanceWindow) {
  host_t h;
  h.receive(seal(10, "a"));
  auto forged = seal(10, "a");
  forged.seq = 10 + cr::k_window * 3;
  h.receive(forged);
  EXPECT_EQ(h.decrypt_failures, 1);
  EXPECT_EQ(h.window.newest(), 10u);
  h.receive(seal(11, "b"));  // 正常的下一則照收
  EXPECT_EQ(h.executed, (std::vector<std::string> {"a", "b"}));
}

// 為什麼舊式加密不套視窗：seq 的高位元沒有驗證，錄下的密文可以配上任意大的 seq，
// 套了視窗只會被推走、之後正常的訊息全部被當成過舊丟掉
TEST(CtrlReplay, LegacyEncryptionMustNotUseWindow) {
  cr::window_t w;
  const auto captured = seal(0x10, "a", false);
  ASSERT_TRUE(take(w, captured.seq));
  auto moved = captured;
  moved.seq = 0x10 + 0x100 * 4096;  // 低 8 位元相同 → 舊式加密照樣解得開
  ASSERT_EQ(mac_of(iv_of(moved.seq, false), moved.payload), moved.mac);
  ASSERT_TRUE(take(w, moved.seq));
  EXPECT_EQ(w.check(0x11), cr::verdict_e::stale) << "正常的下一則被害成過舊";

  // 照 stream.cpp 的規則（舊式加密不看視窗）：正常訊息不受影響
  host_t legacy;
  legacy.v2 = false;
  legacy.receive(captured);
  legacy.receive(moved);
  legacy.receive(seal(0x11, "b", false));
  EXPECT_EQ(legacy.executed.back(), "b");
  EXPECT_EQ(legacy.dropped, 0);
}

// ── 正常流量不能被誤擋 ────────────────────────────────────────────────────

TEST(CtrlReplay, InOrder) {
  cr::window_t w;
  for (std::uint32_t s = 0; s < 200000; ++s) {
    ASSERT_TRUE(take(w, s)) << s;
  }
  EXPECT_EQ(w.newest(), 199999u);
}

// 第一則不一定是 0（先到的可能是後面那則），晚到的照收
TEST(CtrlReplay, FirstPacketOutOfOrder) {
  cr::window_t w;
  EXPECT_TRUE(take(w, 3));
  EXPECT_TRUE(take(w, 0));
  EXPECT_TRUE(take(w, 2));
  EXPECT_TRUE(take(w, 1));
  EXPECT_FALSE(take(w, 2));
  EXPECT_TRUE(take(w, 4));
}

// QUIC 的輸入 flow：datagram 走不同路徑，亂序與遺失都正常。每一則剛好收一次
TEST(CtrlReplay, QuicReorderAndLoss) {
  std::mt19937 rng {1218};
  std::vector<std::uint32_t> wire;
  for (std::uint32_t s = 5000; s < 25000; ++s) {
    if (rng() % 20 != 0) {  // 5% 遺失
      wire.push_back(s);
    }
  }
  // 局部打亂：每則最多晚到幾百則
  for (std::size_t i = 0; i < wire.size(); ++i) {
    const std::size_t j = std::min(wire.size() - 1, i + rng() % 400);
    std::swap(wire[i], wire[j]);
  }
  cr::window_t w;
  std::size_t accepted = 0;
  for (const auto s : wire) {
    accepted += take(w, s) ? 1 : 0;
  }
  EXPECT_EQ(accepted, wire.size());
  for (const auto s : wire) {
    EXPECT_FALSE(take(w, s)) << s;  // 全部再送一次都是重放
  }
}

// 放開按鍵那一則（可靠、走別的 channel）掉了在重傳：等它的 10 秒裡滑鼠每秒送 2000 則，加手把 1000 則。
// 送到的時候不可以被當成過舊——丟掉的話那個鍵在 host 上就一直按著
TEST(CtrlReplay, LateReliableKeyUpIsNotDropped) {
  cr::window_t w;
  ASSERT_TRUE(take(w, 999));
  const std::uint32_t key_up = 1000;
  const std::uint32_t per_second = 3000;
  std::uint32_t s = key_up + 1;
  for (; s < key_up + 1 + per_second * 10; ++s) {
    ASSERT_TRUE(take(w, s));
  }
  EXPECT_EQ(w.check(key_up), cr::verdict_e::fresh);
  EXPECT_TRUE(take(w, key_up));
  EXPECT_EQ(w.check(key_up), cr::verdict_e::replayed);
}

// ENet 斷線重連、改走 QUIC：client 的 seq 接著數，中間沒送到的跳號。視窗不必重設，斷線前錄下的也擋得住
TEST(CtrlReplay, ReconnectContinuesSequence) {
  cr::window_t w;
  for (std::uint32_t s = 0; s < 500; ++s) {
    ASSERT_TRUE(take(w, s));
  }
  // 斷線期間 client 照樣消耗 seq（送失敗的、丟在舊連線裡的）
  EXPECT_TRUE(take(w, 900));
  EXPECT_TRUE(take(w, 901));
  EXPECT_FALSE(take(w, 499)) << "換了連線之後，舊連線上錄到的一樣是重放";
  // 沒送到的那幾則之後若從慢的那條路徑到，照收
  EXPECT_TRUE(take(w, 700));
}

// ── 視窗邊界 ──────────────────────────────────────────────────────────────

TEST(CtrlReplay, WindowEdge) {
  cr::window_t w;
  const std::uint32_t top = cr::k_window * 2 + 123;
  ASSERT_TRUE(take(w, 5));
  ASSERT_TRUE(take(w, top));
  EXPECT_EQ(w.check(top - cr::k_window + 1), cr::verdict_e::fresh);  // 視窗裡最舊的一格
  EXPECT_EQ(w.check(top - cr::k_window), cr::verdict_e::stale);  // 剛好出視窗
  EXPECT_EQ(w.check(5), cr::verdict_e::stale);
  EXPECT_EQ(w.check(top), cr::verdict_e::replayed);
  EXPECT_EQ(w.check(top + 1), cr::verdict_e::fresh);
}

// 環上同一格代表的舊 seq 要清掉：不可把一整圈以前收過的當成這一圈的重放
TEST(CtrlReplay, RingSlotIsClearedWhenWindowMoves) {
  cr::window_t w;
  ASSERT_TRUE(take(w, 100));
  ASSERT_TRUE(take(w, 99 + cr::k_window));  // 100 + k_window 那一格還留著 100 的紀錄
  EXPECT_TRUE(take(w, 101 + cr::k_window));  // 跳過 100 + k_window
  EXPECT_TRUE(take(w, 100 + cr::k_window));  // 晚到的它要能收
  EXPECT_FALSE(take(w, 100 + cr::k_window));
}

// 一次跳超過整個視窗（長時間沒收到）：舊紀錄全部作廢
TEST(CtrlReplay, JumpBeyondWindow) {
  cr::window_t w;
  for (std::uint32_t s = 0; s < 100; ++s) {
    ASSERT_TRUE(take(w, s));
  }
  const std::uint32_t far = cr::k_window * 5;
  ASSERT_TRUE(take(w, far));
  for (std::uint32_t s = far - 99; s < far; ++s) {
    EXPECT_TRUE(take(w, s)) << s;
  }
  EXPECT_EQ(w.check(50), cr::verdict_e::stale);
}

// 2^32 迴繞
TEST(CtrlReplay, SequenceWrap) {
  cr::window_t w;
  ASSERT_TRUE(take(w, 0xFFFFFFFEu));
  ASSERT_TRUE(take(w, 0xFFFFFFFFu));
  ASSERT_TRUE(take(w, 0u));
  ASSERT_TRUE(take(w, 1u));
  EXPECT_EQ(w.newest(), 1u);
  EXPECT_FALSE(take(w, 0xFFFFFFFFu));
  EXPECT_FALSE(take(w, 0u));
  EXPECT_TRUE(take(w, 0xFFFFFF00u));  // 迴繞前的晚到封包
  EXPECT_TRUE(take(w, 2u));
}

// check 不改狀態：解密失敗（沒有 mark）的 seq 之後仍要能收
TEST(CtrlReplay, CheckDoesNotConsume) {
  cr::window_t w;
  ASSERT_TRUE(take(w, 7));
  EXPECT_EQ(w.check(9), cr::verdict_e::fresh);
  EXPECT_EQ(w.check(9), cr::verdict_e::fresh);
  EXPECT_EQ(w.newest(), 7u);
  EXPECT_TRUE(take(w, 9));
  EXPECT_TRUE(take(w, 8));
}

// ── log 限頻 ──────────────────────────────────────────────────────────────

TEST(CtrlReplayLog, FirstImmediatelyThenRateLimited) {
  const auto t0 = std::chrono::steady_clock::time_point {} + 100s;
  cr::drop_log_t l;
  auto r = l.note(t0);
  EXPECT_TRUE(r.log);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.total, 1u);
  for (int i = 1; i <= 500; ++i) {
    EXPECT_FALSE(l.note(t0 + i * 10ms).log);
  }
  r = l.note(t0 + cr::drop_log_t::k_log_gap);
  EXPECT_TRUE(r.log);
  EXPECT_EQ(r.count, 501u);
  EXPECT_EQ(r.total, 502u);
  // 時間倒退：直接印
  EXPECT_TRUE(l.note(t0 - 50s).log);
}

TEST(CtrlReplayLog, Names) {
  EXPECT_STREQ(cr::name(cr::verdict_e::fresh), "fresh");
  EXPECT_STREQ(cr::name(cr::verdict_e::replayed), "replayed");
  EXPECT_STREQ(cr::name(cr::verdict_e::stale), "stale");
}
