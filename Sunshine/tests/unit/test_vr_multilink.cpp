/**
 * @file tests/unit/test_vr_multilink.cpp
 * @brief VipleStream 2.0 §VR-MULTILINK：多連線的純邏輯（去重視窗、飽和偵測、故障注入、LINK_HELLO／LINK_READY）。
 */
#include "../tests_common.h"

#include <src/vr/vr_multilink_logic.h>

namespace ml = vr::multilink;
using namespace std::chrono_literals;

// ── 去重／防重放視窗 ──────────────────────────────────────────────

TEST(VrMultilinkReplay, FirstCopyWinsAndDuplicatesAreRejected) {
  ml::replay_window_t w;
  for (uint32_t seq = 1; seq <= 1000; ++seq) {
    ASSERT_TRUE(w.fresh(seq)) << seq;
    w.mark(seq);
    ASSERT_FALSE(w.fresh(seq)) << seq;  // 另一條連線送來的同一則訊息
  }
}

TEST(VrMultilinkReplay, ReorderedWithinWindowIsAcceptedOnce) {
  ml::replay_window_t w;
  w.mark(100);
  EXPECT_TRUE(w.fresh(99));  // 慢的那條路晚到，但還沒見過
  w.mark(99);
  EXPECT_FALSE(w.fresh(99));
  EXPECT_TRUE(w.fresh(37));  // 視窗 64 格：100-63=37 還在視窗內
  EXPECT_FALSE(w.fresh(36));  // 太舊：一律當重放
  w.mark(37);
  EXPECT_FALSE(w.fresh(37));
}

TEST(VrMultilinkReplay, LargeJumpClearsOldBits) {
  ml::replay_window_t w;
  for (uint32_t seq = 1; seq <= 10; ++seq) {
    w.mark(seq);
  }
  w.mark(1000);
  EXPECT_FALSE(w.fresh(1000));
  EXPECT_TRUE(w.fresh(999));
  EXPECT_FALSE(w.fresh(10));  // 落在視窗外
}

TEST(VrMultilinkReplay, SequenceWrapAround) {
  ml::replay_window_t w;
  w.mark(0xFFFFFFFEu);
  w.mark(0xFFFFFFFFu);
  EXPECT_TRUE(w.fresh(0));
  w.mark(0);
  EXPECT_FALSE(w.fresh(0xFFFFFFFFu));
  EXPECT_FALSE(w.fresh(0));
  EXPECT_TRUE(w.fresh(1));
}

TEST(VrMultilinkReplay, FreshDoesNotMutate) {
  // 解密失敗的偽造封包只會呼叫 fresh()，不能讓之後真的封包被擋
  ml::replay_window_t w;
  w.mark(5);
  EXPECT_TRUE(w.fresh(500));
  EXPECT_TRUE(w.fresh(6));
  w.mark(6);
  EXPECT_FALSE(w.fresh(6));
}

// ── 飽和偵測 ──────────────────────────────────────────────────────

namespace {
  using clk = ml::saturation_t::clock;

  /// 以每 2.5 ms 一個批次餵 duration，回傳被判定飽和的視窗數
  int feed(ml::saturation_t &s, clk::time_point &t, std::chrono::milliseconds duration, int bad_every) {
    int saturated = 0;
    int i = 0;
    for (const auto end = t + duration; t < end; t += 2500us, ++i) {
      const bool ok = bad_every == 0 || (i % bad_every) != 0;
      saturated += s.report(ok, t) ? 1 : 0;
    }
    return saturated;
  }
}  // namespace

TEST(VrMultilinkSaturation, HealthyLinkNeverTriggers) {
  ml::saturation_t s;
  auto t = clk::time_point {} + 1s;
  EXPECT_EQ(feed(s, t, 5s, 0), 0);
  EXPECT_EQ(feed(s, t, 5s, 10), 0);  // 10% 的批次沒送完：低於 40% 門檻
}

TEST(VrMultilinkSaturation, StalledLinkTriggersWithinOneWindow) {
  ml::saturation_t s;
  auto t = clk::time_point {} + 1s;
  feed(s, t, 1s, 0);
  // 之後每個批次都沒送完：下一個 1 s 視窗結束時就要判定
  int n = 0;
  const auto start = t;
  while (!s.report(false, t)) {
    t += 2500us;
    ASSERT_LT(++n, 2000);
  }
  EXPECT_LE(t - start, 2010ms);  // 最壞情況：剛好錯過一個視窗的結尾
  EXPECT_EQ(s.next_hold(), 2000ms);
}

TEST(VrMultilinkSaturation, HoldDoublesUpToCapAndResetsAfterHealthyPeriod) {
  ml::saturation_t s;
  EXPECT_EQ(s.next_hold(), 2000ms);
  EXPECT_EQ(s.next_hold(), 4000ms);
  EXPECT_EQ(s.next_hold(), 8000ms);
  EXPECT_EQ(s.next_hold(), 16000ms);
  EXPECT_EQ(s.next_hold(), 30000ms);
  EXPECT_EQ(s.next_hold(), 30000ms);

  // 健康滿 10 s：退避歸零，下一次又從 2 s 開始
  auto t = clk::time_point {} + 100s;
  EXPECT_EQ(feed(s, t, 11s, 0), 0);
  EXPECT_EQ(s.next_hold(), 2000ms);
}

TEST(VrMultilinkSaturation, TooFewBatchesAreNotJudged) {
  // 影像幾乎沒在送（例如剛起播）：樣本不足不判定
  ml::saturation_t s;
  auto t = clk::time_point {} + 1s;
  for (int i = 0; i < 40; ++i) {
    EXPECT_FALSE(s.report(false, t));
    t += 100ms;  // 每個 1 s 視窗只有約 10 個批次
  }
}

namespace {
  /// 每秒一次 stall 長度的停頓（停頓期間的批次都送不完），其餘正常；回傳被判定飽和的視窗數
  int feed_periodic_stall(ml::saturation_t &s, clk::time_point &t, std::chrono::milliseconds duration, std::chrono::milliseconds stall) {
    int saturated = 0;
    const auto begin = t;
    for (const auto end = t + duration; t < end; t += 2500us) {
      const auto phase = (t - begin) % 1000ms;
      saturated += s.report(phase >= stall, t) ? 1 : 0;
    }
    return saturated;
  }
}  // namespace

TEST(VrMultilinkSaturation, ShortPeriodicStallsDoNotPauseAGoodLink) {
  // 2026-10-07 遊玩位置的適配器鏈路：每秒約一次 50～100 ms（偶爾 150～200 ms）的停頓，整體送達 99.98%。
  // 這種鏈路不能被暫停——暫停它就只剩較差的那一條。
  for (const auto stall : {50ms, 100ms, 150ms, 200ms, 300ms}) {
    ml::saturation_t s;
    auto t = clk::time_point {} + 1s;
    EXPECT_EQ(feed_periodic_stall(s, t, 20s, stall), 0) << stall.count() << " ms";
  }
}

TEST(VrMultilinkSaturation, LongOutagesStillPause) {
  // 每秒有一半以上的時間送不動：1～2 s 內要判定
  ml::saturation_t s;
  auto t = clk::time_point {} + 1s;
  EXPECT_GT(feed_periodic_stall(s, t, 5s, 600ms), 0);
}

// ── 故障注入 ──────────────────────────────────────────────────────

TEST(VrMultilinkFault, ParseAndSchedule) {
  const auto f = ml::fault_t::parse("1:60:40,2:40:60:40");
  ASSERT_TRUE(f.has_value());
  EXPECT_TRUE(f->any());
  // 連線 1：每 100 ms 前 60 ms 通、後 40 ms 斷
  EXPECT_FALSE(f->blocked(1, 0));
  EXPECT_FALSE(f->blocked(1, 59));
  EXPECT_TRUE(f->blocked(1, 60));
  EXPECT_TRUE(f->blocked(1, 99));
  EXPECT_FALSE(f->blocked(1, 100));
  // 連線 2 相位提前 40 ms：每 100 ms 的 60～100 ms 通，和連線 1 互補（任何時刻至少一條通）
  for (int ms = 0; ms < 1000; ++ms) {
    EXPECT_FALSE(f->blocked(1, ms) && f->blocked(2, ms)) << ms;
  }
  // 沒設規則的連線永遠通
  EXPECT_FALSE(f->blocked(3, 70));
  EXPECT_FALSE(f->blocked(0, 70));
  EXPECT_FALSE(f->blocked(99, 70));
}

TEST(VrMultilinkFault, RejectsMalformedSpecs) {
  EXPECT_FALSE(ml::fault_t::parse("1:60").has_value());
  EXPECT_FALSE(ml::fault_t::parse("0:60:40").has_value());  // linkId 從 1 起
  EXPECT_FALSE(ml::fault_t::parse("5:60:40").has_value());
  EXPECT_FALSE(ml::fault_t::parse("1:a:40").has_value());
  EXPECT_FALSE(ml::fault_t::parse("1:60:40:0:9").has_value());
  EXPECT_FALSE(ml::fault_t::parse("1:0:0").has_value());
  EXPECT_TRUE(ml::fault_t::parse("").has_value());  // 空字串＝沒有規則
  EXPECT_FALSE(ml::fault_t::parse("")->any());
}

TEST(VrMultilinkFault, RateCapRule) {
  const auto f = ml::fault_t::parse("r2:20,1:60:40");
  ASSERT_TRUE(f.has_value());
  EXPECT_TRUE(f->any());
  EXPECT_EQ(f->rate_cap(2), 20);
  EXPECT_EQ(f->rate_cap(1), 0);
  EXPECT_EQ(f->rate_cap(99), 0);
  EXPECT_TRUE(f->blocked(1, 70));   // 同一份規則裡的空檔規則照常生效
  EXPECT_FALSE(f->blocked(2, 70));  // 限速不是空檔

  EXPECT_TRUE(ml::fault_t::parse("r1:5")->any());
  EXPECT_FALSE(ml::fault_t::parse("r0:20").has_value());
  EXPECT_FALSE(ml::fault_t::parse("r5:20").has_value());
  EXPECT_FALSE(ml::fault_t::parse("r2:0").has_value());
  EXPECT_FALSE(ml::fault_t::parse("r2").has_value());
  EXPECT_FALSE(ml::fault_t::parse("r2:20x").has_value());
}

TEST(VrMultilinkFault, DelayRule) {
  const auto f = ml::fault_t::parse("d2:8,r1:60");
  ASSERT_TRUE(f.has_value());
  EXPECT_TRUE(f->any());
  EXPECT_EQ(f->delay(2), 8);
  EXPECT_EQ(f->delay(1), 0);
  EXPECT_EQ(f->delay(99), 0);
  EXPECT_EQ(f->rate_cap(1), 60);
  EXPECT_EQ(f->rate_cap(2), 0);  // 延遲不是限速

  EXPECT_TRUE(ml::fault_t::parse("d1:1")->any());
  EXPECT_FALSE(ml::fault_t::parse("d0:8").has_value());
  EXPECT_FALSE(ml::fault_t::parse("d2:0").has_value());
  EXPECT_TRUE(ml::fault_t::parse("d2:40").has_value());
  EXPECT_FALSE(ml::fault_t::parse("d2:41").has_value());  // 上限 40 ms（再久會超過佇列上限，變成丟包）
  EXPECT_FALSE(ml::fault_t::parse("d2").has_value());
}

TEST(VrMultilinkSaturation, RestartKeepsBackoffButDropsWindowAndHealth) {
  using clock = ml::saturation_t::clock;
  ml::saturation_t s;
  auto t = clock::time_point {} + std::chrono::seconds {100};
  // 一個全壞的視窗 → 飽和，退避 2 s 起算
  bool sat = false;
  for (int i = 0; i < 40; ++i) {
    sat = s.report(false, t) || sat;
    t += std::chrono::milliseconds {30};
  }
  ASSERT_TRUE(sat);
  EXPECT_EQ(s.next_hold(), std::chrono::milliseconds {2000});

  // 探測期間送得出去的批次不該被算成健康期：restart 之後從零開始
  for (int i = 0; i < 10; ++i) {
    s.report(true, t);
    t += std::chrono::milliseconds {30};
  }
  s.restart();
  EXPECT_EQ(s.ok, 0);
  EXPECT_EQ(s.bad, 0);
  EXPECT_FALSE(s.healthy);
  EXPECT_EQ(s.next_hold(), std::chrono::milliseconds {4000});  // 退避照舊加倍
}

// ── automatic：量到夠快才送影像 ──────────────────────────────────

TEST(VrMultilinkProbeGate, NeedsTwoFreshGoodMeasurements) {
  ml::probe_gate_t g;
  const uint32_t need = ml::probe_need_mbps(180);  // 270
  EXPECT_EQ(need, 270u);
  EXPECT_FALSE(g.on_report(1, 600, need));  // 第一次夠快
  EXPECT_FALSE(g.on_report(1, 600, need));  // 同一個量測被 PING 重複回報：不算第二次
  EXPECT_FALSE(g.on_report(1, 600, need));
  EXPECT_TRUE(g.on_report(2, 500, need));   // 第二次新的量測也夠快
}

TEST(VrMultilinkProbeGate, SlowMeasurementResetsTheCount) {
  ml::probe_gate_t g;
  const uint32_t need = ml::probe_need_mbps(180);
  EXPECT_FALSE(g.on_report(1, 600, need));
  EXPECT_FALSE(g.on_report(2, 40, need));   // 慢：歸零
  EXPECT_FALSE(g.on_report(3, 600, need));
  EXPECT_TRUE(g.on_report(4, 600, need));
  g.reset();
  EXPECT_FALSE(g.on_report(5, 600, need));  // 退回探測之後要重新累積
  EXPECT_TRUE(g.on_report(6, 600, need));
}

TEST(VrMultilinkProbeGate, WeakLinkNeverQualifies) {
  // 10-06 實測的弱鏈路：PHY 17～50 Mbps，量到的速率遠低於需求
  ml::probe_gate_t g;
  const uint32_t need = ml::probe_need_mbps(200);
  for (int i = 1; i <= 100; ++i) {
    EXPECT_FALSE(g.on_report((uint8_t) i, (uint32_t) (17 + i % 30), need)) << i;
  }
}

TEST(VrMultilinkProbeGate, NeedHasAFloorAndSequenceWraps) {
  EXPECT_EQ(ml::probe_need_mbps(0), 50u);    // 位元率還沒量到
  EXPECT_EQ(ml::probe_need_mbps(20), 50u);
  EXPECT_EQ(ml::probe_need_mbps(100), 150u);
  ml::probe_gate_t g;
  EXPECT_FALSE(g.on_report(255, 900, 300));
  EXPECT_TRUE(g.on_report(0, 900, 300));     // burstSeq 是 8 bit，繞回也算新的量測
}

// ── LINK_HELLO／LINK_READY ────────────────────────────────────────

namespace {
  std::vector<uint8_t> hello_body(std::initializer_list<VIPLE_VR_LINK_DESC> links) {
    std::vector<uint8_t> b;
    b.push_back((uint8_t) links.size());
    for (const auto &d : links) {
      const auto *p = (const uint8_t *) &d;
      b.insert(b.end(), p, p + sizeof(d));
    }
    return b;
  }

  VIPLE_VR_LINK_DESC desc(uint8_t id, uint16_t vport, uint16_t aport, uint8_t last_octet) {
    VIPLE_VR_LINK_DESC d {};
    d.linkId = id;
    d.clientVideoPort = vport;
    d.clientAudioPort = aport;
    const uint8_t c[4] = {192, 168, 1, last_octet};
    const uint8_t s[4] = {192, 168, 1, 1};
    std::memcpy(d.clientAddr, c, 4);
    std::memcpy(d.serverAddr, s, 4);
    return d;
  }
}  // namespace

TEST(VrMultilinkHello, ParsesTwoLinks) {
  const auto body = hello_body({desc(1, 50000, 50001, 70), desc(2, 50002, 50003, 71)});
  std::vector<ml::hello_link_t> out;
  ASSERT_TRUE(ml::parse_hello(body.data(), body.size(), out));
  ASSERT_EQ(out.size(), 2u);
  EXPECT_EQ(out[0].id, 1);
  EXPECT_EQ(out[0].client_video_port, 50000);
  EXPECT_EQ(out[0].client_audio_port, 50001);
  EXPECT_EQ(out[0].client_addr, (std::array<uint8_t, 4> {192, 168, 1, 70}));
  EXPECT_EQ(out[1].server_addr, (std::array<uint8_t, 4> {192, 168, 1, 1}));
}

TEST(VrMultilinkHello, RejectsBadInput) {
  std::vector<ml::hello_link_t> out;
  EXPECT_FALSE(ml::parse_hello(nullptr, 0, out));

  auto body = hello_body({desc(1, 50000, 50001, 70)});
  EXPECT_FALSE(ml::parse_hello(body.data(), body.size() - 1, out));  // 截斷

  body = hello_body({desc(1, 50000, 50001, 70), desc(1, 50002, 50003, 71)});
  EXPECT_FALSE(ml::parse_hello(body.data(), body.size(), out));  // linkId 重複

  body = hello_body({desc(0, 50000, 50001, 70)});
  EXPECT_FALSE(ml::parse_hello(body.data(), body.size(), out));  // linkId 超出範圍

  body = hello_body({desc(5, 50000, 50001, 70)});
  EXPECT_FALSE(ml::parse_hello(body.data(), body.size(), out));

  body = hello_body({desc(1, 0, 50001, 70)});
  EXPECT_FALSE(ml::parse_hello(body.data(), body.size(), out));  // 埠為 0

  const uint8_t zero[1] = {0};
  EXPECT_FALSE(ml::parse_hello(zero, 1, out));  // count=0
  EXPECT_TRUE(out.empty());
}

// §VR-LINK-RADIO：epoch 之後可選的 radio[count]；沒附（舊 client）或只附 epoch 時都是 0
TEST(VrMultilinkHello, ParsesRadioTrailer) {
  auto body = hello_body({desc(1, 50000, 50001, 70), desc(2, 50002, 50003, 71)});
  std::vector<ml::hello_link_t> out;
  ASSERT_TRUE(ml::parse_hello(body.data(), body.size(), out));
  EXPECT_EQ(out[0].radio, 0);
  EXPECT_EQ(out[1].radio, 0);

  body.insert(body.end(), {3, 4});  // epoch
  ASSERT_TRUE(ml::parse_hello(body.data(), body.size(), out));
  EXPECT_EQ(out[0].epoch, 3);
  EXPECT_EQ(out[1].epoch, 4);
  EXPECT_EQ(out[0].radio, 0);

  body.insert(body.end(), {1, 1});  // radio：兩條都是 phy0
  ASSERT_TRUE(ml::parse_hello(body.data(), body.size(), out));
  EXPECT_EQ(out[0].epoch, 3);
  EXPECT_EQ(out[0].radio, 1);
  EXPECT_EQ(out[1].radio, 1);
  // radio 不影響「描述相同」（同一則 HELLO 重送不算重綁）
  auto changed = out[0];
  changed.radio = 7;
  EXPECT_TRUE(changed == out[0]);
}

TEST(VrMultilinkHello, PrimarySharesRadio) {
  const std::array<uint8_t, 4> prim {192, 168, 1, 70};
  auto mk = [](uint8_t id, uint8_t last, uint8_t radio) {
    ml::hello_link_t h;
    h.id = id;
    h.client_addr = {192, 168, 1, last};
    h.radio = radio;
    return h;
  };
  uint8_t other = 0;
  // 頭盔：家用 Wi-Fi（主連線）與熱點同一個 phy
  EXPECT_TRUE(ml::primary_shares_radio({mk(1, 70, 1), mk(2, 71, 1)}, prim, &other));
  EXPECT_EQ(other, 2);
  // 不同 phy、或任一邊不知道：照舊
  EXPECT_FALSE(ml::primary_shares_radio({mk(1, 70, 1), mk(2, 71, 2)}, prim));
  EXPECT_FALSE(ml::primary_shares_radio({mk(1, 70, 0), mk(2, 71, 0)}, prim));  // 舊 client／Windows
  EXPECT_FALSE(ml::primary_shares_radio({mk(1, 70, 0), mk(2, 71, 1), mk(3, 72, 1)}, prim));  // 共用的兩條都不是主連線
  // 主連線不在清單裡（session 位址不是任何一條）：照舊
  EXPECT_FALSE(ml::primary_shares_radio({mk(1, 80, 1), mk(2, 81, 1)}, prim));
  // 只有一條
  EXPECT_FALSE(ml::primary_shares_radio({mk(1, 70, 1)}, prim));
}

// §VR-LINK-RADIO-PICK：同一顆無線電上依實測狀態挑一條送影像
namespace {
  ml::radio_link_stat_t rs(uint8_t id, bool usable, int up, int first, uint16_t rtt) {
    ml::radio_link_stat_t s;
    s.id = id;
    s.usable = usable;
    s.uplink_pct = up;
    s.first_pct = first;
    s.rtt_ms10 = rtt;
    return s;
  }
  constexpr int64_t kSec = 1'000'000'000;
}  // namespace

TEST(VrMultilinkRadioPick, BetterNeedsAClearMargin) {
  const char *why = "";
  EXPECT_TRUE(ml::radio_link_better(rs(2, true, 99, 50, 30), rs(1, true, 90, 50, 30), &why));  // 丟包明顯少
  EXPECT_STREQ(why, "less uplink loss");
  EXPECT_FALSE(ml::radio_link_better(rs(2, true, 99, 50, 30), rs(1, true, 96, 50, 30)));  // 差 3%：不算
  EXPECT_TRUE(ml::radio_link_better(rs(2, true, 98, 50, 30), rs(1, true, 98, 50, 60), &why));  // 往返 3 ms vs 6 ms
  EXPECT_STREQ(why, "shorter round trip");
  EXPECT_FALSE(ml::radio_link_better(rs(2, true, 98, 50, 30), rs(1, true, 98, 50, 40)));  // 只短 1 ms
  EXPECT_FALSE(ml::radio_link_better(rs(2, true, 90, 90, 10), rs(1, true, 99, 10, 60)));  // 丟包多就不看後面
  EXPECT_TRUE(ml::radio_link_better(rs(2, true, 99, 80, 30), rs(1, true, 99, 20, 32), &why));  // 前兩項相當：誰先到
  EXPECT_STREQ(why, "delivers tracking first more often");
  EXPECT_FALSE(ml::radio_link_better(rs(2, true, -1, -1, VIPLE_VR_LINK_RTT_UNKNOWN), rs(1, true, -1, -1, VIPLE_VR_LINK_RTT_UNKNOWN)));
}

TEST(VrMultilinkRadioPick, SwitchesOnlyAfterHoldAndNeverFlapsOnTies) {
  ml::radio_pick_t p;
  p.reset(1);  // 起點：主連線
  int64_t t = 0;
  // 兩條差不多：一直留在 1
  for (int i = 0; i < 10; ++i, t += kSec) {
    const auto r = p.update({rs(1, true, 98, 50, 31), rs(2, true, 99, 50, 29)}, t);
    EXPECT_EQ(r.pick, 1);
    EXPECT_FALSE(r.changed);
  }
  // 2 明顯較好，但中間有一秒不成立：重新起算
  EXPECT_FALSE(p.update({rs(1, true, 90, 30, 31), rs(2, true, 99, 70, 30)}, t += kSec).changed);
  EXPECT_FALSE(p.update({rs(1, true, 90, 30, 31), rs(2, true, 99, 70, 30)}, t += kSec).changed);
  EXPECT_FALSE(p.update({rs(1, true, 98, 50, 31), rs(2, true, 99, 50, 30)}, t += kSec).changed);
  EXPECT_FALSE(p.update({rs(1, true, 90, 30, 31), rs(2, true, 99, 70, 30)}, t += kSec).changed);
  EXPECT_FALSE(p.update({rs(1, true, 90, 30, 31), rs(2, true, 99, 70, 30)}, t += kSec).changed);
  EXPECT_FALSE(p.update({rs(1, true, 90, 30, 31), rs(2, true, 99, 70, 30)}, t += kSec).changed);
  // 連續 3 秒都明顯較好：換到 2
  const auto r = p.update({rs(1, true, 90, 30, 31), rs(2, true, 99, 70, 30)}, t += kSec);
  EXPECT_TRUE(r.changed);
  EXPECT_EQ(r.pick, 2);
  EXPECT_STREQ(r.reason, "less uplink loss");
  // 換過去之後兩條又差不多：不換回來
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(p.update({rs(1, true, 99, 50, 30), rs(2, true, 98, 50, 31)}, t += kSec).pick, 2);
  }
}

TEST(VrMultilinkRadioPick, SwitchesAtOnceWhenCurrentStopsWorking) {
  ml::radio_pick_t p;
  p.reset(1);
  auto r = p.update({rs(1, false, -1, -1, VIPLE_VR_LINK_RTT_UNKNOWN), rs(2, true, 99, 99, 30)}, kSec);
  EXPECT_TRUE(r.changed);
  EXPECT_EQ(r.pick, 2);
  EXPECT_STREQ(r.reason, "current link not usable");
  // 兩條都不能用：維持原來的選擇（交給保底規則），不亂換
  r = p.update({rs(1, false, -1, -1, 30), rs(2, false, -1, -1, 30)}, 2 * kSec);
  EXPECT_FALSE(r.changed);
  EXPECT_EQ(r.pick, 2);
  // 還沒選過：取能用的裡面最好的
  ml::radio_pick_t q;
  r = q.update({rs(1, true, 90, 10, 60), rs(2, true, 99, 90, 30)}, kSec);
  EXPECT_EQ(r.pick, 2);
  EXPECT_STREQ(r.reason, "first pick");
}

TEST(VrMultilinkHello, ReadyTlvLayout) {
  std::vector<ml::ready_link_t> links(2);
  links[0].id = 1;
  links[0].status = VIPLE_VR_LINK_READY_OK;
  links[0].server_video_port = 0x1234;
  links[0].server_audio_port = 0x5678;
  links[1].id = 2;  // 預設 status＝REFUSED
  const auto tlv = ml::format_ready_tlv(links);
  ASSERT_EQ(tlv.size(), 2u + 1u + 2u * sizeof(VIPLE_VR_LINK_PORTS));
  EXPECT_EQ(tlv[0], VIPLE_VR_S2C_LINK_READY);
  EXPECT_EQ(tlv[1], tlv.size() - 2);
  EXPECT_EQ(tlv[2], 2);
  VIPLE_VR_LINK_PORTS p;
  std::memcpy(&p, tlv.data() + 3, sizeof(p));
  EXPECT_EQ(p.linkId, 1);
  EXPECT_EQ(p.status, VIPLE_VR_LINK_READY_OK);
  EXPECT_EQ(p.serverVideoPort, 0x1234);
  EXPECT_EQ(p.serverAudioPort, 0x5678);
  std::memcpy(&p, tlv.data() + 3 + sizeof(p), sizeof(p));
  EXPECT_EQ(p.linkId, 2);
  EXPECT_EQ(p.status, VIPLE_VR_LINK_READY_REFUSED);
}

TEST(VrMultilinkHello, FeatureBitsRoundTrip) {
  // client 在 LINK_DESC.flags 宣告支援的功能；server 在 LINK_READY 尾端回同意啟用的
  auto d1 = desc(1, 50000, 50001, 70);
  auto d2 = desc(2, 50002, 50003, 71);
  d1.flags = VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR;
  d2.flags = VIPLE_VR_LINK_F_CTRL;
  const auto body = hello_body({d1, d2});
  std::vector<ml::hello_link_t> out;
  ASSERT_TRUE(ml::parse_hello(body.data(), body.size(), out));
  EXPECT_EQ(out[0].flags, VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR);
  EXPECT_EQ(out[1].flags, VIPLE_VR_LINK_F_CTRL);

  std::vector<ml::ready_link_t> links(1);
  links[0].id = 1;
  links[0].status = VIPLE_VR_LINK_READY_OK;
  links[0].server_video_port = 1;
  links[0].server_audio_port = 2;
  // 沒有功能：位元組與舊版完全相同（舊 client 看到的 LINK_READY 不變）
  const auto plain = ml::format_ready_tlv(links);
  EXPECT_EQ(ml::format_ready_tlv(links, 0), plain);
  // 有功能：陣列之後多一個 byte，TLV 長度跟著加一
  const auto with = ml::format_ready_tlv(links, VIPLE_VR_LINK_F_CTRL);
  ASSERT_EQ(with.size(), plain.size() + 1);
  EXPECT_EQ(with[1], plain[1] + 1);
  EXPECT_EQ(with.back(), VIPLE_VR_LINK_F_CTRL);
  EXPECT_TRUE(std::equal(plain.begin() + 2, plain.end(), with.begin() + 2));
}

TEST(VrMultilinkFault, CtrlRule) {
  // c:<on>:<off>[:<phase>]：off 期間 ENet 上的 VR 即時訊息全部丟掉；不影響任何一條連線
  const auto f = ml::fault_t::parse("c:60:40,1:10:10");
  ASSERT_TRUE(f.has_value());
  EXPECT_TRUE(f->any());
  EXPECT_FALSE(f->ctrl_blocked(0));
  EXPECT_FALSE(f->ctrl_blocked(59));
  EXPECT_TRUE(f->ctrl_blocked(60));
  EXPECT_TRUE(f->ctrl_blocked(99));
  EXPECT_FALSE(f->ctrl_blocked(100));
  EXPECT_TRUE(f->blocked(1, 15));  // 同一份規則裡的連線空檔照常生效
  EXPECT_FALSE(f->blocked(2, 70));

  const auto always = ml::fault_t::parse("c:0:1000");
  ASSERT_TRUE(always.has_value());
  EXPECT_TRUE(always->ctrl_blocked(0));
  EXPECT_TRUE(always->ctrl_blocked(123456));

  EXPECT_FALSE(ml::fault_t::parse("1:60:40")->ctrl_blocked(70));  // 沒有 c: 規則
  EXPECT_FALSE(ml::fault_t::parse("c:60").has_value());
  EXPECT_FALSE(ml::fault_t::parse("c:0:0").has_value());
  EXPECT_FALSE(ml::fault_t::parse("c:a:40").has_value());
  EXPECT_FALSE(ml::fault_t::parse("c:60:40:0:9").has_value());
}

// ── §VR-LINK-REPAIR ──────────────────────────────────────────────

namespace {
  std::vector<uint8_t> nack_body(uint32_t frame, uint8_t block, uint8_t need, uint8_t total, uint8_t attempt, const ml::shard_bits_t &have) {
    VIPLE_VR_TLV_NACK n {};
    n.frame = frame;
    n.block = block;
    n.need = need;
    n.total = total;
    n.attempt = attempt;
    std::vector<uint8_t> b((const uint8_t *) &n, (const uint8_t *) &n + sizeof(n));
    b.insert(b.end(), have.begin(), have.begin() + (total + 7) / 8);
    return b;
  }

  ml::shard_bits_t all_but(unsigned total, std::initializer_list<unsigned> missing) {
    ml::shard_bits_t b {};
    for (unsigned i = 0; i < total; ++i) {
      ml::bit_set(b, i);
    }
    for (unsigned i : missing) {
      b[i >> 3] &= (uint8_t) ~(1u << (i & 7));
    }
    return b;
  }

  ml::shard_bits_t first_n(unsigned n) {
    ml::shard_bits_t b {};
    for (unsigned i = 0; i < n; ++i) {
      ml::bit_set(b, i);
    }
    return b;
  }
}  // namespace

TEST(VrMultilinkRepair, NackRoundTrip) {
  const auto have = all_but(216, {3, 100, 215});
  const auto body = nack_body(1234, 1, 2, 216, 1, have);
  ASSERT_EQ(body.size(), sizeof(VIPLE_VR_TLV_NACK) + 27u);
  ml::nack_t n;
  ASSERT_TRUE(ml::parse_nack(body.data(), body.size(), n));
  EXPECT_EQ(n.frame, 1234u);
  EXPECT_EQ(n.block, 1);
  EXPECT_EQ(n.total, 216);
  EXPECT_TRUE(ml::bit_get(n.have, 0));
  EXPECT_FALSE(ml::bit_get(n.have, 3));
  EXPECT_FALSE(ml::bit_get(n.have, 100));
  EXPECT_FALSE(ml::bit_get(n.have, 215));
  EXPECT_FALSE(ml::bit_get(n.have, 216));  // 超出 total 的位元不算

  EXPECT_FALSE(ml::parse_nack(body.data(), body.size() - 1, n));  // 位元圖被截斷
  EXPECT_FALSE(ml::parse_nack(body.data(), sizeof(VIPLE_VR_TLV_NACK) - 1, n));
  EXPECT_FALSE(ml::parse_nack(nullptr, 0, n));

  // total＝0：client 什麼都沒收到，沒有位元圖
  const auto empty = nack_body(77, 0, 0, 0, 1, {});
  ASSERT_EQ(empty.size(), sizeof(VIPLE_VR_TLV_NACK));
  ASSERT_TRUE(ml::parse_nack(empty.data(), empty.size(), n));
  EXPECT_EQ(n.total, 0);

  // 最後一個 byte 裡超出 total 的位元要清掉（client 填了也不採信）
  ml::shard_bits_t dirty {};
  dirty.fill(0xFF);
  const auto d = nack_body(1, 0, 0, 10, 1, dirty);
  ASSERT_TRUE(ml::parse_nack(d.data(), d.size(), n));
  EXPECT_TRUE(ml::bit_get(n.have, 9));
  EXPECT_FALSE(ml::bit_get(n.have, 10));
}

TEST(VrMultilinkRepair, ResendsJustEnoughToDecodeDataFirst) {
  // 180 data＋36 parity，掉了 40 個（38 個 data、2 個 parity）：FEC 補不回來（只能補 36 個），還差 4 個。
  // client 一湊滿 180 個就還原，多送的全是浪費 → 只補 4 個＋2 個餘裕，挑缺的 data（序號小的在前）
  ml::shard_bits_t have = first_n(216);
  for (unsigned i = 50; i < 88; ++i) {
    have[i >> 3] &= (uint8_t) ~(1u << (i & 7));
  }
  have[200 >> 3] &= (uint8_t) ~(1u << (200 & 7));
  have[201 >> 3] &= (uint8_t) ~(1u << (201 & 7));
  ml::nack_t n;
  n.total = 216;
  n.have = have;
  unsigned needed = 99;
  const auto plan = ml::plan_repair(n, 180, 216, first_n(216), nullptr, &needed);
  ASSERT_EQ(plan.size(), 6u);
  EXPECT_EQ(plan.front(), 50);
  EXPECT_EQ(plan.back(), 55);
  EXPECT_EQ(needed, 4u);  // 記 ABR 的帳用：實際缺的是 4 個，另外 2 個是餘裕
}

TEST(VrMultilinkRepair, AlreadyDecodableNeedsNothing) {
  // 掉了 36 個：剛好還能用 FEC 還原，client 不該回報；真的收到就什麼都不補
  ml::nack_t n;
  n.total = 216;
  n.have = first_n(180);
  unsigned needed = 99;
  EXPECT_TRUE(ml::plan_repair(n, 180, 216, first_n(216), nullptr, &needed).empty());
  EXPECT_EQ(needed, 0u);
}

TEST(VrMultilinkRepair, ManyMissingOnlyTopsUpToDecodable) {
  // 只收到前 60 個 data：還差 120 個 → 補到夠還原再多八分之一（120＋15），data 用完了才輪到 parity
  ml::nack_t n;
  n.total = 216;
  n.have = first_n(60);
  const auto plan = ml::plan_repair(n, 180, 216, first_n(216));
  EXPECT_EQ(plan.size(), 120u + 15u);
  EXPECT_EQ(plan.front(), 60);
  for (size_t i = 1; i < plan.size(); ++i) {
    EXPECT_EQ(plan[i], plan[i - 1] + 1);  // data 在前，依序
  }
}

TEST(VrMultilinkRepair, NothingReceivedResendsEnoughToDecode) {
  // total＝0（整個 block 沒到）：server 用自己的紀錄，補到夠還原
  ml::nack_t n;
  unsigned needed = 0;
  const auto plan = ml::plan_repair(n, 180, 216, first_n(216), nullptr, &needed);
  EXPECT_EQ(plan.size(), 180u + 22u);
  EXPECT_EQ(needed, 180u);
  // client 的 total 和 server 的對不上：位元圖不可信，同樣當成全部都缺
  ml::nack_t bad;
  bad.total = 100;
  bad.have = first_n(100);
  EXPECT_EQ(ml::plan_repair(bad, 180, 216, first_n(216)).size(), 202u);
}

TEST(VrMultilinkRepair, OnlyStoredShardsAreResent) {
  // 回報到的時候後半個 block 還沒送出（倉裡只有前 100 個）：沒送出的不算缺，也補不了
  ml::nack_t n;
  n.total = 216;
  n.have = all_but(100, {10, 20});  // 前 100 個裡缺 2 個；100 以後的位元都是 0
  const auto plan = ml::plan_repair(n, 180, 216, first_n(100));
  ASSERT_EQ(plan.size(), 2u);
  EXPECT_EQ(plan[0], 10);
  EXPECT_EQ(plan[1], 20);
  // 不合理的參數
  EXPECT_TRUE(ml::plan_repair(n, 0, 216, first_n(216)).empty());
  EXPECT_TRUE(ml::plan_repair(n, 217, 216, first_n(216)).empty());
}

TEST(VrMultilinkRepair, ShardsStillInFlightAreNotResentAgain) {
    // client 等不及、補包還沒到就再報一次：位元圖和上一份一樣。剛補過的那些當成會收到，不再補第二次
  ml::shard_bits_t have = first_n(216);
  for (unsigned i = 50; i < 88; ++i) {
    have[i >> 3] &= (uint8_t) ~(1u << (i & 7));
  }
  ml::nack_t n;
  n.total = 216;
  n.have = have;  // 缺 38 個 data（parity 都到了：還差 2 個）
  const auto first = ml::plan_repair(n, 180, 216, first_n(216));
  ASSERT_EQ(first.size(), 4u);  // 2 個＋2 個餘裕
  ml::shard_bits_t resent {};
  for (const uint8_t s : first) {
    ml::bit_set(resent, s);
  }
  EXPECT_TRUE(ml::plan_repair(n, 180, 216, first_n(216), &resent).empty());
  // 路上的只有一部分（上一輪只補了前 10 個），而且連 parity 也沒收到（補上那 10 個還差 28 個）：補其餘的 data，
  // 餘裕（3 個）用 parity
  ml::nack_t worse;
  worse.total = 216;
  worse.have = first_n(180);  // parity 全沒到
  for (unsigned i = 50; i < 88; ++i) {
    worse.have[i >> 3] &= (uint8_t) ~(1u << (i & 7));
  }
  ml::shard_bits_t part {};
  for (unsigned i = 50; i < 60; ++i) {
    ml::bit_set(part, i);
  }
  unsigned needed = 0;
  const auto rest = ml::plan_repair(worse, 180, 216, first_n(216), &part, &needed);
  ASSERT_EQ(rest.size(), 31u);
  EXPECT_EQ(needed, 28u);
  EXPECT_EQ(rest.front(), 60);
  EXPECT_EQ(rest[27], 87);
  EXPECT_EQ(rest[28], 180);
  EXPECT_EQ(rest.back(), 182);
  // parity 有收到時，路上那 10 個到了就夠還原（142＋36＋10 ≥ 180）：不必再補
  EXPECT_TRUE(ml::plan_repair(n, 180, 216, first_n(216), &part).empty());
  // 超過往返時間還缺（呼叫端不再給 in_flight）：重新補一次
  EXPECT_EQ(ml::plan_repair(n, 180, 216, first_n(216), nullptr).size(), 4u);
}

TEST(VrMultilinkRepair, StoreKeepsRecentBlocksAndOverwritesOldest) {
  ml::packet_store_t store;
  std::vector<uint8_t> pkts(8 * 100);
  const auto put = [&](uint32_t frame, uint8_t block, uint16_t first, size_t count, uint8_t fill) {
    std::fill(pkts.begin(), pkts.end(), fill);
    ml::video_meta_t m;
    m.frame = frame;
    m.block = block;
    m.first_shard = first;
    m.data_shards = 6;
    m.total_shards = 8;
    return store.put(m, pkts.data(), 100, count, 1000);
  };
  // 一個 block 分兩批進來
  ASSERT_TRUE(put(10, 0, 0, 5, 0xA1));
  ASSERT_TRUE(put(10, 0, 5, 3, 0xA2));
  auto *b = store.find(10, 0);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->total, 8);
  EXPECT_EQ(b->data, 6);
  EXPECT_TRUE(ml::bit_get(b->stored, 0));
  EXPECT_TRUE(ml::bit_get(b->stored, 7));
  EXPECT_EQ(b->pkt(4)[0], 0xA1);
  EXPECT_EQ(b->pkt(5)[99], 0xA2);
  // 同一幀的第二個 block 是另一格
  ASSERT_TRUE(put(10, 1, 0, 8, 0xB0));
  EXPECT_NE(store.find(10, 1), store.find(10, 0));
  // 只進來一部分：stored 只標那幾個
  ASSERT_TRUE(put(11, 0, 0, 3, 0xC0));
  EXPECT_TRUE(ml::bit_get(store.find(11, 0)->stored, 2));
  EXPECT_FALSE(ml::bit_get(store.find(11, 0)->stored, 3));
  // 再塞滿一圈之後最舊的被覆寫
  for (uint32_t f = 100; f < 100 + ml::packet_store_t::kBlocks; ++f) {
    ASSERT_TRUE(put(f, 0, 0, 8, 0xD0));
  }
  EXPECT_EQ(store.find(10, 0), nullptr);
  EXPECT_EQ(store.find(11, 0), nullptr);
  EXPECT_NE(store.find(100 + ml::packet_store_t::kBlocks - 1, 0), nullptr);
  // 不存的：total > 255（不做 FEC 的超大幀）、批次超出 block、空的
  ml::video_meta_t big;
  big.frame = 500;
  big.data_shards = 300;
  big.total_shards = 300;
  EXPECT_FALSE(store.put(big, pkts.data(), 100, 8, 0));
  EXPECT_EQ(store.find(500, 0), nullptr);
  EXPECT_FALSE(put(600, 0, 6, 3, 0));  // 6＋3 > 8
  EXPECT_FALSE(put(601, 0, 0, 0, 0));
}

TEST(VrMultilinkRepair, BudgetRefillsWithVideoRate) {
  ml::repair_budget_t b;
  const double pps = 16000;  // 約 180 Mbps
  int64_t t = 1'000'000'000;
  const unsigned burst = (unsigned) ml::repair_budget_t::kBurst;
  EXPECT_TRUE(b.take(burst / 2, pps, t));   // 一開始是滿的
  EXPECT_TRUE(b.take(burst / 2, pps, t));
  EXPECT_FALSE(b.take(1, pps, t));    // 用完了
  t += 50'000'000;                    // 50 ms：補進 16000×15%×0.05＝120
  EXPECT_FALSE(b.take(121, pps, t));
  EXPECT_TRUE(b.take(119, pps, t));
  t += 10'000'000'000;                // 很久之後也只會補到上限
  EXPECT_TRUE(b.take(burst, pps, t));
  EXPECT_FALSE(b.take(1, pps, t));
}

TEST(VrMultilinkRepair, BudgetCoversTwoWholeFramesInARow) {
  // 鏈路斷一小段、連續兩整幀沒到：72 Hz 預設位元率時一幀 213 個 data，整幀補一次是 213＋26＝239 個。
  // 兩幀相隔一個往返（6 ms）都要補得起；第三次（再 6 ms 後）才擋下來
  ml::repair_budget_t b;
  const double pps = 16000;
  int64_t t = 1'000'000'000;
  EXPECT_TRUE(b.take(239, pps, t));
  t += 6'000'000;
  EXPECT_TRUE(b.take(239, pps, t));
  t += 6'000'000;
  EXPECT_FALSE(b.take(239, pps, t));
}

TEST(VrMultilinkFault, BurstRule) {
  const auto f = ml::fault_t::parse("b1:100:40,c:0:1000");
  ASSERT_TRUE(f.has_value());
  EXPECT_TRUE(f->any());
  EXPECT_EQ(f->burst_rule(1).period_ms, 100);
  EXPECT_EQ(f->burst_rule(1).pkts, 40);
  EXPECT_EQ(f->burst_rule(2).pkts, 0);
  EXPECT_EQ(f->burst_rule(99).pkts, 0);
  EXPECT_TRUE(f->ctrl_blocked(5));
  EXPECT_TRUE(ml::fault_t::parse("b2:10:1")->any());
  EXPECT_FALSE(ml::fault_t::parse("b0:100:40").has_value());
  EXPECT_FALSE(ml::fault_t::parse("b1:5:40").has_value());     // 週期至少 10 ms
  EXPECT_FALSE(ml::fault_t::parse("b1:100:0").has_value());
  EXPECT_FALSE(ml::fault_t::parse("b1:100").has_value());
  EXPECT_FALSE(ml::fault_t::parse("b1:100:40:1").has_value());
}

// ── 審查與首次頭盔實測之後補的規則 ────────────────────────────────

// 2026-10-07 配戴實測：掉包中的鏈路照樣量得出 151 Mbps。速率合格還不夠，探測期間送出的封包要有 85% 以上送到
TEST(VrMultilinkProbeGate, FastButLossyProbesDoNotPass) {
  ml::probe_gate_t g;
  g.reset(0, 1000, 900);
  // 兩批各 64 個、只到一半：速率夠、送達不夠 → 不放行，而且成績歸零
  EXPECT_FALSE(g.on_report(1, 150, 100, 1, 2, 1064, 932));
  EXPECT_FALSE(g.on_report(2, 150, 100, 2, 2, 1128, 964));
  // 之後鏈路好了：從重新起算的基準開始，要再兩批都送到才放行
  EXPECT_FALSE(g.on_report(3, 150, 100, 3, 2, 1192, 1028));
  EXPECT_TRUE(g.on_report(4, 150, 100, 4, 2, 1256, 1092));
}

TEST(VrMultilinkProbeGate, DeliveredProbesPassAndTinySamplesAreNotJudged) {
  ml::probe_gate_t g;
  g.reset(0, 5000, 4000);
  EXPECT_FALSE(g.on_report(1, 150, 100, 1, 2, 5064, 4063));
  EXPECT_TRUE(g.on_report(2, 150, 100, 2, 2, 5128, 4126));  // 128 送、126 到
  ml::probe_gate_t h;  // 沒有計數（舊呼叫方式）或樣本太少：不擋
  EXPECT_FALSE(h.on_report(1, 150, 100, 1));
  EXPECT_TRUE(h.on_report(2, 150, 100, 2));
}

TEST(VrMultilinkProbeGate, QuickFailuresNeedMoreGoodProbes) {
  EXPECT_EQ(ml::probe_need_good(0), 2);
  EXPECT_EQ(ml::probe_need_good(1), 4);
  EXPECT_EQ(ml::probe_need_good(2), 8);
  EXPECT_EQ(ml::probe_need_good(9), 8);
  ml::probe_gate_t g;
  for (uint8_t i = 1; i <= 3; ++i) {
    EXPECT_FALSE(g.on_report(i, 150, 100, i, ml::probe_need_good(1)));
  }
  EXPECT_TRUE(g.on_report(4, 150, 100, 4, ml::probe_need_good(1)));
}

// 斷訊時位元率被砍到很低，門檻不能跟著掉：用近 30 秒的峰值
TEST(VrMultilinkProbeGate, NeedFollowsTheRecentPeakBitrate) {
  ml::peak_rate_t p;
  const int64_t s = 1'000'000'000;
  EXPECT_EQ(p.update(180, 1 * s), 180u);
  EXPECT_EQ(p.update(11, 5 * s), 180u);
  EXPECT_EQ(ml::probe_need_mbps(p.update(92, 20 * s)), 270u);
  EXPECT_EQ(p.update(92, 32 * s), 92u);  // 峰值過了 30 秒：改用現在的
  EXPECT_EQ(p.update(120, 33 * s), 120u);
}

TEST(VrMultilinkProbeGate, GoodMeasurementsMustBeConsecutiveProbes) {
  // 兩次「夠快」中間有探測沒量到（封包沒到齊，client 不會回報）：不算連續
  ml::probe_gate_t g;
  EXPECT_FALSE(g.on_report(1, 600, 300, 10));  // 第 10 批探測量到夠快
  EXPECT_FALSE(g.on_report(2, 600, 300, 14));  // 中間 3 批都沒量到：重新算第一次
  EXPECT_TRUE(g.on_report(3, 600, 300, 15));   // 緊接著的下一批：連續第二次
}

TEST(VrMultilinkProbeGate, StaleResultDoesNotPassOnRepeatedReports) {
  // 量到兩次夠快之後鏈路變差：之後的探測都沒量到，PING 一直重複回報同一個 seq——不能拿舊成績放行
  ml::probe_gate_t g;
  EXPECT_FALSE(g.on_report(1, 600, 300, 1));
  EXPECT_TRUE(g.on_report(2, 600, 300, 2));
  EXPECT_TRUE(g.on_report(2, 600, 300, 3));   // 還在容許範圍
  EXPECT_TRUE(g.on_report(2, 600, 300, 4));
  EXPECT_FALSE(g.on_report(2, 600, 300, 5));  // 又送了 3 批都沒有新的量測：作廢
  EXPECT_FALSE(g.on_report(2, 600, 300, 9));
  EXPECT_FALSE(g.on_report(3, 600, 300, 10));  // 要重新累積兩次
  EXPECT_TRUE(g.on_report(4, 600, 300, 11));
}

TEST(VrMultilinkProbeGate, ResetAlignsToCurrentMeasurement) {
  // 退回探測時：退回之前（還在送影像）量到的那一筆不能算第一次
  ml::probe_gate_t g;
  g.reset(7);
  EXPECT_FALSE(g.on_report(7, 900, 300, 0));  // 還是退回前的那一筆
  EXPECT_FALSE(g.on_report(8, 900, 300, 1));  // 第一次新的量測
  EXPECT_TRUE(g.on_report(9, 900, 300, 2));
}

TEST(VrMultilinkSaturation, ReportsHowMuchWasActuallySent) {
  ml::saturation_t s;
  auto t = clk::time_point {} + 1s;
  feed(s, t, 3s, 4);  // 每 4 批有 1 批沒送完
  EXPECT_NEAR(s.last_ok_pct, 75, 2);
}

TEST(VrMultilinkDelivery, RatioPerSecondFromCumulativeCounters) {
  ml::delivery_t d;
  const int64_t s = 1'000'000'000;
  d.on_ping(0, 0, 0);
  EXPECT_EQ(d.pct, -1);
  d.on_ping(5000, 4900, s / 2);  // 還不到 1 s：不結算
  EXPECT_EQ(d.pct, -1);
  d.on_ping(20000, 14000, s);    // 這 1 s 送 20000、頭盔收到 14000
  EXPECT_EQ(d.pct, 70);
  d.on_ping(40000, 33800, 2 * s);
  EXPECT_EQ(d.pct, 99);
  d.on_ping(40100, 33900, 3 * s);  // 幾乎沒送（待命或暫停）：不知道
  EXPECT_EQ(d.pct, -1);
}

TEST(VrMultilinkDelivery, ClientCounterWrapAndOvershoot) {
  ml::delivery_t d;
  const int64_t s = 1'000'000'000;
  d.on_ping(1000, 0xFFFFFF00u, 0);
  d.on_ping(21000, 0x00004D20u, s);  // 32 bit 繞回：實際收到 20000
  EXPECT_EQ(d.pct, 100);
  d.on_ping(41000, 0x00004D20u + 30000u, 2 * s);  // 回報落後補上來，超過 100% 就夾住
  EXPECT_EQ(d.pct, 100);
}

// ── §VR-UPLINK-DELAY：上行變慢不可以看成影像沒送到、往返變長 ──────────────

TEST(VrMultilinkDelivery, UplinkDelayIsNotMistakenForLostVideo) {
  // 每 250 ms 一個 PING、每秒 10000 包全部送達；第 3 秒起上行慢 250 ms，第 6 秒恢復
  for (const bool stamped : {true, false}) {
    ml::delivery_t d;
    int lowest = 100;
    for (int k = 0; k < 40; ++k) {
      const int64_t sent_ms = 1000 + k * 250;
      const int64_t late = sent_ms >= 4000 && sent_ms < 7000 ? 250 : 0;
      const int64_t at_ms = sent_ms + late;
      d.on_ping((uint64_t) at_ms * 10, (uint32_t) (sent_ms * 10), at_ms * 1'000'000, stamped ? (uint32_t) (sent_ms * 1000 + 777) : 0);
      if (d.pct >= 0) {
        lowest = std::min(lowest, d.pct);
      }
    }
    if (stamped) {
      EXPECT_GE(lowest, 98);
    } else {
      EXPECT_LE(lowest, 82) << "沒有時戳時維持原本的算法";
    }
  }
}

TEST(VrMultilinkDelivery, RealLossIsStillSeenWithTimestamps) {
  ml::delivery_t d;
  d.on_ping(0, 0, 1'000'000'000, 5'000'000);
  d.on_ping(10000, 7000, 2'000'000'000, 6'000'000);
  EXPECT_EQ(d.pct, 70);
}

TEST(VrMultilinkUplinkDelay, SplitsTheRoundTrip) {
  ml::uplink_delay_t u;
  const uint32_t c0 = 0xFFFFFF00u;  // client 時戳馬上繞回
  int64_t ms = 0;
  auto ping = [&](int late_ms, int rtt_ms10) {
    ms += 250;
    u.on_ping(c0 + (uint32_t) (ms * 1000), (ms + 90'000 + late_ms) * 1'000'000);
    return u.down_rtt_ms10(rtt_ms10);
  };
  for (int i = 0; i < 8; ++i) {
    EXPECT_EQ(ping(1, 20), 20);
  }
  // 上行慢 250 ms：先到的 PING 還帶著舊的往返時間，不可以扣到低於平常
  EXPECT_EQ(ping(251, 20), 20);
  EXPECT_NEAR(u.excess_ms(), 250.0, 1.0);
  EXPECT_NEAR(ping(251, 2520), 20, 10);
  // 塞五分鐘也不會被當成平常
  for (int i = 0; i < 1200; ++i) {
    ping(251, 2520);
  }
  EXPECT_LT(u.down_rtt_ms10(2520), 400);
  // 恢復：PING 帶的往返時間還是舊的，這一小段照樣扣
  EXPECT_LT(ping(1, 2520), 400);
  for (int i = 0; i < 8; ++i) {
    ping(1, 20);
  }
  // 影像方向塞住：往返照樣看得到
  EXPECT_GT(ping(1, 3000), 2900);
  EXPECT_EQ(u.down_rtt_ms10(-1), -1);
}

TEST(VrMultilinkUplinkDelay, ClientSleepStartsOver) {
  ml::uplink_delay_t u;
  u.on_ping(1'000'000, 1'000'000'000);
  u.on_ping(2'000'000, 62'000'000'000);  // client 的時鐘停了一分鐘
  EXPECT_EQ(u.excess_ms(), 0.0);
  EXPECT_EQ(u.down_rtt_ms10(300), 300);
}

// ── §VR-REPAIR-RTT：server 這一端的三條規則 ─────────────────────────

TEST(VrMultilinkRepairRtt, NackFlagsAreParsed) {
  VIPLE_VR_TLV_NACK n {};
  n.frame = 500;
  n.block = 1;
  n.flags = 0x90;  // VIPLE_VR_NACK_F_RTT｜eta 16 ms
  n.attempt = 2;
  ml::nack_t out;
  ASSERT_TRUE(ml::parse_nack((const uint8_t *) &n, sizeof(n), out));
  EXPECT_EQ(out.flags, 0x90);
  EXPECT_EQ(out.frame, 500u);
  EXPECT_EQ(out.block, 1);
  EXPECT_EQ(out.attempt, 2);
  EXPECT_EQ(ml::nack_eta_ms(out.flags), 16u);

  // 舊 client（或這一刻走原本規則的 client）不填 flags：解析出來是 0，其餘欄位不受影響
  const auto legacy = nack_body(77, 0, 3, 9, 1, first_n(4));
  ASSERT_TRUE(ml::parse_nack(legacy.data(), legacy.size(), out));
  EXPECT_EQ(out.flags, 0);
  EXPECT_EQ(out.need, 3);
  EXPECT_EQ(out.total, 9);
  EXPECT_EQ(ml::nack_eta_ms(out.flags), 0u);
}

TEST(VrMultilinkRepairRtt, FlagOnlyCountsWhenNegotiated) {
  const uint8_t all = VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR | VIPLE_VR_LINK_F_REPAIR_RTT;
  EXPECT_TRUE(ml::nack_rtt_mode(all, 0x90));
  EXPECT_FALSE(ml::nack_rtt_mode(VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR, 0x90));  // 沒協商：旗標不看
  EXPECT_FALSE(ml::nack_rtt_mode(all, 0x10));  // 沒帶旗標（低 7 bit 有值也一樣）
  EXPECT_FALSE(ml::nack_rtt_mode(all, 0x00));
}

TEST(VrMultilinkRepairRtt, MaxAge) {
  // 原本：三個幀週期（video_max_age 是兩個，×3/2）
  EXPECT_EQ(ml::repair_max_age_ns(false, 16'666'000), 24'999'000);
  EXPECT_EQ(ml::repair_max_age_ns(false, 33'333'000), 49'999'500);
  EXPECT_EQ(ml::repair_max_age_ns(false, 22'222'000), 33'333'000);
  // 帶旗標的回報：160 ms（§VR-REPAIR-WAN 之前是 100 ms），和更新率無關
  EXPECT_EQ(ml::repair_max_age_ns(true, 16'666'000), 160'000'000);
  EXPECT_EQ(ml::repair_max_age_ns(true, 40'000'000), 160'000'000);
}

TEST(VrMultilinkRepairRtt, InFlightGap) {
  EXPECT_EQ(ml::repair_in_flight_gap_ns(false, 16, 12'000'000), 12'000'000);  // 沒帶旗標：原本的值原樣回來
  // 沒協商（或沒帶旗標）時低 7 bit 就算有值也不看（上一行的 16×0.75 剛好也是 12 ms，分不出來）
  EXPECT_EQ(ml::repair_in_flight_gap_ns(false, 28, 9'000'000), 9'000'000);
  EXPECT_EQ(ml::repair_in_flight_gap_ns(false, 127, 4'000'000), 4'000'000);
  EXPECT_EQ(ml::repair_in_flight_gap_ns(false, 3, 12'000'000), 12'000'000);
  EXPECT_EQ(ml::repair_in_flight_gap_ns(true, 0, 9'000'000), 9'000'000);  // 帶了旗標但沒有 eta：也用原本的
  EXPECT_EQ(ml::repair_in_flight_gap_ns(true, 16, 12'000'000), 12'000'000);  // eta 的四分之三
  EXPECT_EQ(ml::repair_in_flight_gap_ns(true, 15, 12'000'000), 11'250'000);
  EXPECT_EQ(ml::repair_in_flight_gap_ns(true, 3, 12'000'000), 4'000'000);  // 下限 4 ms
  EXPECT_EQ(ml::repair_in_flight_gap_ns(true, 6, 5'000'000), 4'500'000);
  EXPECT_EQ(ml::repair_in_flight_gap_ns(true, 28, 12'000'000), 21'000'000);
  EXPECT_EQ(ml::repair_in_flight_gap_ns(true, 127, 12'000'000), 60'000'000);  // 上限 60 ms
}

TEST(VrMultilinkRepairRtt, FeatureNegotiation) {
  // (client 提出的, ctrl, repair, repair_rtt, hotadd)：REPAIR 要 CTRL 成立、REPAIR_RTT 要 REPAIR 成立
  EXPECT_EQ(ml::negotiate_link_features(0x07, true, true, true, false), 0x07);
  EXPECT_EQ(ml::negotiate_link_features(0x03, true, true, true, false), 0x03);  // 舊 client 沒提：不啟用
  EXPECT_EQ(ml::negotiate_link_features(0x07, true, true, false, false), 0x03);  // server 的開關關著（預設）
  EXPECT_EQ(ml::negotiate_link_features(0x07, true, false, true, false), 0x01);  // 補包沒開：RTT 也不成立
  EXPECT_EQ(ml::negotiate_link_features(0x07, false, true, true, false), 0x00);
  EXPECT_EQ(ml::negotiate_link_features(0x05, true, true, true, false), 0x01);  // client 提了 RTT 卻沒提 REPAIR
  EXPECT_EQ(ml::negotiate_link_features(0x06, true, true, true, false), 0x00);
  EXPECT_EQ(ml::negotiate_link_features(0xFF, true, true, true, false), 0x07);  // 不認得的位元不回
  // 沒有 RTT 的三種組合和原本寫在 on_hello 裡的判斷相同
  EXPECT_EQ(ml::negotiate_link_features(0x03, true, false, false, false), 0x01);
  EXPECT_EQ(ml::negotiate_link_features(0x03, false, false, false, false), 0x00);
  EXPECT_EQ(ml::negotiate_link_features(0x01, true, true, false, false), 0x01);
  EXPECT_EQ(ml::negotiate_link_features(0x02, true, true, false, false), 0x00);
  EXPECT_EQ(ml::negotiate_link_features(0x00, true, true, true, false), 0x00);
  // §VR-REPAIR-WAN：repair_rtt 關著、repair_far 開著時，client 有提 REPAIR_FAR（0x20）才給 REPAIR_RTT｜REPAIR_FAR
  EXPECT_EQ(ml::negotiate_link_features(0x27, true, true, false, false, true), 0x27);
  EXPECT_EQ(ml::negotiate_link_features(0x07, true, true, false, false, true), 0x03);  // 舊 client 沒提 0x20：照舊拿不到 RTT 規則
  EXPECT_EQ(ml::negotiate_link_features(0x23, true, true, false, false, true), 0x03);  // 只提 0x20 沒提 RTT
  EXPECT_EQ(ml::negotiate_link_features(0x27, true, true, true, false, true), 0x07);  // repair_rtt 明確開著：到處都用，不帶 0x20
  EXPECT_EQ(ml::negotiate_link_features(0x27, true, true, false, false, false), 0x03);  // 兩個都關
  EXPECT_EQ(ml::negotiate_link_features(0x27, true, false, false, false, true), 0x01);  // 補包沒開
  EXPECT_EQ(ml::negotiate_link_features(0x27, false, true, false, false, true), 0x00);
}

// ── §VR-MULTILINK-HOTADD ─────────────────────────────────────────

TEST(VrMultilinkHotadd, HelloEpochTrailer) {
  auto body = hello_body({desc(1, 50000, 50001, 70), desc(2, 50002, 50003, 71)});
  std::vector<ml::hello_link_t> out;

  // 舊 client：沒有尾端 epoch，兩條都當 0
  ASSERT_TRUE(ml::parse_hello(body.data(), body.size(), out));
  ASSERT_EQ(out.size(), 2u);
  EXPECT_EQ(out[0].epoch, 0);
  EXPECT_EQ(out[1].epoch, 0);

  // 只多一個 byte（不足 count 個）：整批當 legacy，不讀半套
  auto partial = body;
  partial.push_back(7);
  ASSERT_TRUE(ml::parse_hello(partial.data(), partial.size(), out));
  EXPECT_EQ(out[0].epoch, 0);
  EXPECT_EQ(out[1].epoch, 0);

  // 完整的 epoch[count]
  body.push_back(3);
  body.push_back(9);
  ASSERT_TRUE(ml::parse_hello(body.data(), body.size(), out));
  EXPECT_EQ(out[0].epoch, 3);
  EXPECT_EQ(out[1].epoch, 9);

  // epoch 不影響「描述相同」的比較（同 id 重送時仍回原埠，不算 rebind）
  auto h = out[0];
  h.epoch = 99;
  EXPECT_TRUE(h == out[0]);
}

TEST(VrMultilinkHotadd, LinkAddrsTlv) {
  const std::vector<std::array<uint8_t, 4>> addrs {
    {192, 168, 1, 1},
    {10, 0, 0, 2},
  };
  const auto tlv = ml::format_addrs_tlv(addrs);
  ASSERT_EQ(tlv.size(), 2u + 1u + 2u * 4u);
  EXPECT_EQ(tlv[0], VIPLE_VR_S2C_LINK_ADDRS);
  EXPECT_EQ(tlv[1], tlv.size() - 2);
  EXPECT_EQ(tlv[2], 2);
  EXPECT_EQ(tlv[3], 192);
  EXPECT_EQ(tlv[6], 1);
  EXPECT_EQ(tlv[7], 10);
  EXPECT_EQ(tlv[10], 2);

  // 超過上限只送前 VIPLE_VR_LINK_ADDR_MAX 個
  std::vector<std::array<uint8_t, 4>> many(VIPLE_VR_LINK_ADDR_MAX + 3, std::array<uint8_t, 4> {1, 2, 3, 4});
  const auto capped = ml::format_addrs_tlv(many);
  ASSERT_EQ(capped.size(), 2u + 1u + VIPLE_VR_LINK_ADDR_MAX * 4u);
  EXPECT_EQ(capped[2], VIPLE_VR_LINK_ADDR_MAX);
  EXPECT_EQ(sizeof(VIPLE_VR_LINK_ADDRS), 33u);
}

TEST(VrMultilinkHotadd, RebindAndReclaimDeadlines) {
  const int64_t now = 100'000'000'000;
  // 還活著、或 2 s 內有 PING：不准重綁（防搶佔）
  EXPECT_FALSE(ml::hotadd_rebind_allowed(now, now - 1'000'000'000, now - 1'000'000'000));
  EXPECT_FALSE(ml::hotadd_rebind_allowed(now, 0, now - 1'000'000'000));
  // alive() 過了（CONFIRMED 超過 2 s）、但 PING 還在：仍不准
  EXPECT_FALSE(ml::hotadd_rebind_allowed(now, now - 3'000'000'000, now - 1'000'000'000));
  // 兩個都超過 2 s：可以重綁
  EXPECT_TRUE(ml::hotadd_rebind_allowed(now, now - 3'000'000'000, now - 3'000'000'000));
  // 從來沒有動靜：視為死亡
  EXPECT_TRUE(ml::hotadd_rebind_allowed(now, 0, 0));

  // slot 回收另外要求 10 s
  EXPECT_FALSE(ml::hotadd_reclaim_allowed(now, now - 3'000'000'000, now - 3'000'000'000));
  EXPECT_TRUE(ml::hotadd_reclaim_allowed(now, now - 11'000'000'000, now - 11'000'000'000));
  EXPECT_FALSE(ml::hotadd_reclaim_allowed(now, now - 11'000'000'000, now - 1'000'000'000));
}

TEST(VrMultilinkHotadd, FeatureIsIndependent) {
  // HOTADD 不依賴 CTRL／REPAIR：只要兩邊都支援就成立
  EXPECT_EQ(ml::negotiate_link_features(VIPLE_VR_LINK_F_HOTADD, false, false, false, true), VIPLE_VR_LINK_F_HOTADD);
  // 2026-11-15：這一項原本只提 HOTADD｜CTRL 卻期望拿到 REPAIR 與 REPAIR_RTT（測試寫錯，從加進來就沒過）。
  // 要驗的是「全部都提、全部都開時四個都成立」，以及「只提 HOTADD｜CTRL 時就只有這兩個」
  EXPECT_EQ(ml::negotiate_link_features(VIPLE_VR_LINK_F_HOTADD | VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR | VIPLE_VR_LINK_F_REPAIR_RTT, true, true, true, true),
            VIPLE_VR_LINK_F_HOTADD | VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR | VIPLE_VR_LINK_F_REPAIR_RTT);
  EXPECT_EQ(ml::negotiate_link_features(VIPLE_VR_LINK_F_HOTADD | VIPLE_VR_LINK_F_CTRL, true, true, true, true), VIPLE_VR_LINK_F_HOTADD | VIPLE_VR_LINK_F_CTRL);
  // server 的開關關著、或舊 client 沒提：都不回
  EXPECT_EQ(ml::negotiate_link_features(VIPLE_VR_LINK_F_HOTADD, true, true, true, false), 0x00);
  EXPECT_EQ(ml::negotiate_link_features(0x00, true, true, true, true), 0x00);
}

// ── §VR-GAME-MV（docs/specs/vr_game_motion_vectors.md §8）────────────

TEST(VrMultilinkGameMv, FeatureIsIndependent) {
  // GAME_MV 也不依賴 CTRL／REPAIR：server 的開關開著、client 有提才成立
  EXPECT_EQ(ml::negotiate_link_features(VIPLE_VR_LINK_F_GAME_MV, false, false, false, false, false, false, true),
            VIPLE_VR_LINK_F_GAME_MV);
  EXPECT_EQ(ml::negotiate_link_features(VIPLE_VR_LINK_F_GAME_MV | VIPLE_VR_LINK_F_CTRL, true, false, false, false, false, false, true),
            VIPLE_VR_LINK_F_GAME_MV | VIPLE_VR_LINK_F_CTRL);
  // server 的 vr_game_mv = disabled、舊 client 沒提：都不回
  EXPECT_EQ(ml::negotiate_link_features(VIPLE_VR_LINK_F_GAME_MV, true, true, true, true, false, false, false), 0x00);
  EXPECT_EQ(ml::negotiate_link_features(0x00, true, true, true, true, false, false, true), 0x00);
  // 平面（2D）場次只回補包三件組，不含 GAME_MV（§8.1：MV 只走 VR 多連線）
  EXPECT_EQ(ml::negotiate_link_features(VIPLE_VR_LINK_F_GAME_MV | VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR |
                                          VIPLE_VR_LINK_F_REPAIR_FLAT, true, true, false, false, false, true, true),
            VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR | VIPLE_VR_LINK_F_REPAIR_FLAT);
}

TEST(VrMultilinkGameMv, ChunkLayout) {
  const uint32_t chunkMax = VIPLE_VR_MV_CHUNK_MAX;
  const uint32_t maxChunks = VIPLE_VR_MV_MAX_CHUNKS;
  // 資料報版面：LINK_HDR(12) + tag(16) + CHUNK_HDR(16) + payload(CHUNK_MAX) == DGRAM_MAX（VipleVr.h 另有 STATIC_ASSERT）
  EXPECT_EQ(sizeof(VIPLE_VR_MV_CHUNK_HDR), (size_t) 16);
  EXPECT_EQ(sizeof(VIPLE_VR_LINK_HDR) + 16 + sizeof(VIPLE_VR_MV_CHUNK_HDR) + (size_t) chunkMax, (size_t) VIPLE_VR_MV_DGRAM_MAX);

  // 切塊算式（server 的 hub_t::send_mv 與 client 的驗證都照這個）：第 i 塊在壓縮流中的位移固定是 i × CHUNK_MAX，
  // 總塊數無條件進位；超過 MAX_CHUNKS 整幀不送。挑邊界值：剛好一塊、一塊多 1 byte、剛好 64 塊、64 塊多 1 byte。
  const uint32_t lens[] = {
    1u,
    chunkMax,
    chunkMax + 1u,
    maxChunks * chunkMax,
    maxChunks * chunkMax + 1u,
  };
  for (uint32_t len : lens) {
    const uint32_t chunks = (len + chunkMax - 1u) / chunkMax;
    const bool fits = chunks <= maxChunks;
    EXPECT_EQ(fits, len <= maxChunks * chunkMax) << len;
    if (!fits) {
      continue;
    }
    // 每一塊的位移與長度都要落在整段之內；最後一塊允許短於 CHUNK_MAX
    for (uint32_t i = 0; i < chunks; ++i) {
      const uint32_t off = i * chunkMax;
      const uint32_t n = len - off < chunkMax ? len - off : chunkMax;
      EXPECT_GT(n, 0u) << len << " chunk " << i;
      EXPECT_LE(off + n, len) << len << " chunk " << i;
    }
  }
}


// ── §CTRL-HOST-GONE：PONG 的選用本體 ──────────────────────────────

TEST(VrMultilinkCtrlGone, PongWithoutFlagIsTheLegacyTwelveBytes) {
  VIPLE_VR_LINK_HDR ping {};
  ping.magic[0] = VIPLE_VR_LINK_MAGIC0;
  ping.magic[1] = VIPLE_VR_LINK_MAGIC1;
  ping.type = VIPLE_VR_LINK_T_PING;
  ping.linkId = 2;
  ping.seq = 0x01020304u;
  ping.arg = 0xA0B0C0D0u;
  std::array<uint8_t, ml::kPongMaxLen> out;
  const size_t n = ml::build_pong(ping, false, out);
  ASSERT_EQ(n, sizeof(VIPLE_VR_LINK_HDR));  // 舊版就是 12 B 的標頭：位元組零差異
  VIPLE_VR_LINK_HDR pong;
  std::memcpy(&pong, out.data(), sizeof(pong));
  EXPECT_EQ(pong.type, VIPLE_VR_LINK_T_PONG);
  EXPECT_EQ(pong.magic[0], VIPLE_VR_LINK_MAGIC0);
  EXPECT_EQ(pong.magic[1], VIPLE_VR_LINK_MAGIC1);
  EXPECT_EQ(pong.linkId, 2);
  EXPECT_EQ(pong.seq, 0x01020304u);
  EXPECT_EQ(pong.arg, 0xA0B0C0D0u);  // client 的時戳原樣帶回（client 用它算往返）
}

TEST(VrMultilinkCtrlGone, PongWithFlagAppendsFourByteBody) {
  VIPLE_VR_LINK_HDR ping {};
  ping.magic[0] = VIPLE_VR_LINK_MAGIC0;
  ping.magic[1] = VIPLE_VR_LINK_MAGIC1;
  ping.type = VIPLE_VR_LINK_T_PING;
  ping.linkId = 1;
  ping.seq = 7;
  ping.arg = 12345;
  std::array<uint8_t, ml::kPongMaxLen> out;
  const size_t n = ml::build_pong(ping, true, out);
  ASSERT_EQ(n, (size_t) 16);
  // 舊 client：長度 < VIPLE_VR_LINK_CTRL_MAX_LEN 才當連線控制，只讀前 12 B——仍是一個合法的 PONG
  EXPECT_LT(n, (size_t) VIPLE_VR_LINK_CTRL_MAX_LEN);
  VIPLE_VR_LINK_HDR pong;
  std::memcpy(&pong, out.data(), sizeof(pong));
  EXPECT_EQ(pong.type, VIPLE_VR_LINK_T_PONG);
  EXPECT_EQ(pong.seq, 7u);
  EXPECT_EQ(pong.arg, 12345u);
  EXPECT_EQ(out[12], VIPLE_VR_LINK_PONG_F_CTRL_GONE);
  EXPECT_EQ(out[13], 0);  // reserved
  EXPECT_EQ(out[14], 0);
  EXPECT_EQ(out[15], 0);
}

// §VR-ML-ADAPTER-1214：同一顆無線電上有轉接器熱點那條 -> 兩條都送
TEST(VrMultilinkRadioDual, GroupHasAdapter) {
  const std::array<uint8_t, 4> prim {192, 168, 1, 70};
  auto mk = [](uint8_t id, uint8_t last, uint8_t radio, bool adapter) {
    ml::hello_link_t h;
    h.id = id;
    h.client_addr = {192, 168, 1, last};
    h.radio = radio;
    h.flags = adapter ? VIPLE_VR_LINK_F_DEDICATED : 0;
    return h;
  };
  EXPECT_TRUE(ml::radio_group_has_adapter({mk(1, 70, 1, false), mk(2, 71, 1, true)}, prim));  // 12-14 的頭盔
  EXPECT_TRUE(ml::radio_group_has_adapter({mk(1, 70, 1, true), mk(2, 71, 1, false)}, prim));  // 主連線就是轉接器
  EXPECT_FALSE(ml::radio_group_has_adapter({mk(1, 70, 1, false), mk(2, 71, 1, false)}, prim));  // 兩個一般的 AP：照舊只走一條
  EXPECT_FALSE(ml::radio_group_has_adapter({mk(1, 70, 1, false), mk(2, 71, 2, true)}, prim));  // 轉接器在別顆無線電
  EXPECT_FALSE(ml::radio_group_has_adapter({mk(1, 70, 0, false), mk(2, 71, 0, true)}, prim));  // 不知道無線電
}

namespace {
  ml::radio_dual_window_t dw(bool both, int gap, int deliv) {
    ml::radio_dual_window_t w;
    w.both_sending = both;
    w.uplink_gap_ms = gap;
    w.best_deliv = deliv;
    return w;
  }
}  // namespace

// 兩條都好、偶發一兩秒停頓：一直兩條都送
TEST(VrMultilinkRadioDual, StaysDualWhenClean) {
  ml::radio_dual_t d;
  int64_t t = 1000 * kSec;
  for (int i = 0; i < 300; ++i) {
    t += kSec;
    const bool blip = i % 20 == 0;
    const auto r = d.update(dw(true, blip ? 70 : 21, blip ? 85 : 98), t);
    EXPECT_FALSE(r.changed);
    EXPECT_TRUE(r.dual);
  }
}

// 12-07 的樣子：兩條都送時上行每秒停頓 56～92 ms -> 第 6 秒退回只走一條
TEST(VrMultilinkRadioDual, UplinkStallsFallBackToOneLink) {
  ml::radio_dual_t d;
  int64_t t = 1000 * kSec;
  for (int i = 0; i < 5; ++i) {
    t += kSec;
    EXPECT_FALSE(d.update(dw(true, 80, 97), t).changed);
  }
  t += kSec;
  const auto r = d.update(dw(true, 80, 97), t);
  EXPECT_TRUE(r.changed);
  EXPECT_FALSE(r.dual);
  EXPECT_NE(r.reason.find("6 of the last 6 s bad"), std::string::npos);
}

// 只有一條在送（另一條被政策停送）時不算：不會因為那條自己的狀況退回
TEST(VrMultilinkRadioDual, OnlyCountsWhileBothAreSending) {
  ml::radio_dual_t d;
  int64_t t = 1000 * kSec;
  for (int i = 0; i < 30; ++i) {
    t += kSec;
    EXPECT_FALSE(d.update(dw(false, 120, 60), t).changed);
  }
  // 兩條的送達率一起掉到 90% 以下（上行正常）也算
  ml::radio_dual_t e;
  bool fell = false;
  for (int i = 0; i < 10 && !fell; ++i) {
    t += kSec;
    fell = e.update(dw(true, 20, 84), t).changed;
  }
  EXPECT_TRUE(fell);
}

// 只走一條滿 60 s 再試兩條都送；再試後很快又不行 -> 退避加倍；兩條都送撐過 300 s -> 恢復 60 s
TEST(VrMultilinkRadioDual, RetryAfterBackoffAndDoubleOnQuickFail) {
  ml::radio_dual_t d;
  int64_t t = 1000 * kSec;
  auto run = [&](int secs, ml::radio_dual_window_t w) {
    std::vector<ml::radio_dual_t::result_t> ch;
    for (int i = 0; i < secs; ++i) {
      t += kSec;
      auto r = d.update(w, t);
      if (r.changed) {
        ch.push_back(r);
      }
    }
    return ch;
  };
  ASSERT_EQ(run(6, dw(true, 90, 97)).size(), 1u);
  EXPECT_FALSE(d.dual);
  // 只走一條時乾淨
  auto ch = run(60, dw(false, 20, 99));
  ASSERT_EQ(ch.size(), 1u);
  EXPECT_TRUE(ch[0].dual);
  EXPECT_NE(ch[0].reason.find("retry video on both links after 60 s"), std::string::npos);
  // 再試後馬上又停頓 -> 這次只走一條 120 s
  ch = run(6, dw(true, 90, 97));
  ASSERT_EQ(ch.size(), 1u);
  EXPECT_NE(ch[0].reason.find("one link only for 120 s"), std::string::npos);
  EXPECT_TRUE(run(119, dw(false, 20, 99)).empty());
  ASSERT_EQ(run(1, dw(false, 20, 99)).size(), 1u);
  EXPECT_TRUE(d.dual);
  // 兩條都送撐過 300 s -> 下一次退回又是 60 s
  EXPECT_TRUE(run(300, dw(true, 20, 98)).empty());
  ch = run(6, dw(true, 90, 97));
  ASSERT_EQ(ch.size(), 1u);
  EXPECT_NE(ch[0].reason.find("one link only for 60 s"), std::string::npos);
}

// 只走一條也一樣差（不是互搶造成的）：20 s 後回到兩條都送，之後 120 s 內不再退回
TEST(VrMultilinkRadioDual, OneLinkNoBetterGoesBackToDualAndSuppresses) {
  ml::radio_dual_t d;
  int64_t t = 1000 * kSec;
  for (int i = 0; i < 6; ++i) {
    t += kSec;
    d.update(dw(true, 20, 80), t);
  }
  ASSERT_FALSE(d.dual);
  bool back = false;
  int secs = 0;
  std::string why;
  while (!back && secs < 60) {
    t += kSec;
    ++secs;
    auto r = d.update(dw(false, 20, 82), t);
    back = r.changed && r.dual;
    why = r.reason;
  }
  EXPECT_TRUE(back);
  EXPECT_EQ(secs, 20);
  EXPECT_NE(why.find("one link is no better"), std::string::npos);
  // 120 s 內一樣差也不再退回
  for (int i = 0; i < 119; ++i) {
    t += kSec;
    EXPECT_FALSE(d.update(dw(true, 20, 80), t).changed);
  }
  t += kSec;
  EXPECT_TRUE(d.update(dw(true, 20, 80), t).changed);
}

// 不知道的視窗（上行資料太少、送達率還沒量到）不算不好
TEST(VrMultilinkRadioDual, UnknownWindowsAreNotBad) {
  ml::radio_dual_t d;
  int64_t t = 1000 * kSec;
  for (int i = 0; i < 30; ++i) {
    t += kSec;
    EXPECT_FALSE(d.update(dw(true, -1, -1), t).changed);
  }
}

// ── §VR-RADIO-BUDGET-STICKY-1214：量不出速率時的盲目放行 ──────────────

TEST(VrMultilinkProbeBlind, WaitGrowsWithQuickFailuresWhenAnotherLinkCarries) {
  // b3：每份 17～25 Mbps、每批不到 32 個封包，轉接器那條每次 2 s 後盲目放行、1～4 s 內又送不動，固定約 11 秒一輪
  EXPECT_EQ(ml::probe_blind_wait_ns(0, true), 2'000'000'000);
  EXPECT_EQ(ml::probe_blind_wait_ns(1, true), 8'000'000'000);
  EXPECT_EQ(ml::probe_blind_wait_ns(2, true), 32'000'000'000);
  EXPECT_EQ(ml::probe_blind_wait_ns(9, true), 32'000'000'000) << "strikes 封頂";
  // 沒有別條可用：要靠它，照舊 2 s
  EXPECT_EQ(ml::probe_blind_wait_ns(2, false), 2'000'000'000);
  EXPECT_EQ(ml::probe_blind_wait_ns(-1, true), 2'000'000'000);
}

// ── §VR-RADIO-BUDGET-EVIDENCE-1214：strikes 不再因為撐 10～60 s 就歸零 ──────────────

TEST(VrMultilinkProbeStrikes, QuickFailAddsMidStintKeepsLongStintResets) {
  constexpr int64_t s = 1'000'000'000;
  EXPECT_EQ(ml::probe_strikes_after_fail(0, 3 * s), 1);
  EXPECT_EQ(ml::probe_strikes_after_fail(1, 1 * s), 2);
  EXPECT_EQ(ml::probe_strikes_after_fail(2, 1 * s), 2) << "封頂";
  EXPECT_EQ(ml::probe_strikes_after_fail(2, 15 * s), 2) << "撐 15 s 又失敗：不算好了，不歸零";
  EXPECT_EQ(ml::probe_strikes_after_fail(1, 59 * s), 1);
  EXPECT_EQ(ml::probe_strikes_after_fail(2, 60 * s), 0) << "撐過 60 s 才歸零";
  EXPECT_EQ(ml::probe_strikes_after_fail(2, -1), 0) << "沒有放行時刻（第一次）：歸零";
}

TEST(VrMultilinkProbeStrikes, ReplayAponSBlindStartsNoLongerAlwaysSeeZero) {
  // apon_s 11:10～11:12 的 link 2：measured 11:10:17 → 送不動 11:10:32（15 s）→ 盲目放行 11:10:36（印 strikes 0）→ 11:10:37（1 s）
  // → measured 11:10:52 → 11:10:55（3 s）→ measured 11:11:20 → 11:11:46（26 s）→ 盲目放行 11:11:50（又印 strikes 0）
  constexpr int64_t s = 1'000'000'000;
  int k = 0;
  k = ml::probe_strikes_after_fail(k, 15 * s);
  EXPECT_EQ(k, 0);
  EXPECT_EQ(ml::probe_blind_wait_ns(k, true), 2 * s);
  k = ml::probe_strikes_after_fail(k, 1 * s);
  k = ml::probe_strikes_after_fail(k, 3 * s);
  EXPECT_EQ(k, 2);
  k = ml::probe_strikes_after_fail(k, 26 * s);
  EXPECT_EQ(k, 2) << "原本這裡歸零，11:11:50 的盲目放行又只等 2 s";
  EXPECT_EQ(ml::probe_blind_wait_ns(k, true), 32 * s);
  EXPECT_EQ(ml::probe_need_good(k), 8);
}

// §ML-PHANTOM-LOSS：兩條連線、一條很差時的假缺包（數字取自 2026-12-23 一條丟 80% 的實測）
TEST(VrMultilinkPhantomLoss, ReorderBetweenLinksIsNotLoss) {
  const int64_t ms = 1'000'000;
  ml::phantom_loss_t p;
  EXPECT_TRUE(p.update(2, 99, 19, 2480, 1000 * ms));
  EXPECT_TRUE(p.update(2, 97, 43, 1200, 1500 * ms));
  EXPECT_FALSE(p.update(2, 99, 0, 1200, 1600 * ms)) << "沒有缺包就沒有東西要濾";
}

TEST(VrMultilinkPhantomLoss, RealLossStillCounts) {
  const int64_t ms = 1'000'000;
  ml::phantom_loss_t p;
  EXPECT_FALSE(p.update(2, 90, 19, 2480, 1000 * ms)) << "兩條都掉";
  EXPECT_FALSE(p.update(2, -1, 19, 2480, 1100 * ms)) << "送達率不知道";
  EXPECT_FALSE(p.update(2, 99, 800, 2480, 1200 * ms)) << "缺三成以上：好的那條剛斷，送達率還沒更新";
  EXPECT_FALSE(p.update(2, 99, 19, 0, 1300 * ms));
}

TEST(VrMultilinkPhantomLoss, PacketsTheHostNeverSentCountAgainstTheLink) {
  const int64_t ms = 1'000'000;
  ml::local_drop_t d;
  EXPECT_EQ(d.pct(1, 100, 1000, 0, 0), -1) << "還沒有比較的起點";
  EXPECT_EQ(d.pct(1, 100, 2000, 0, 500 * ms), 100);
  EXPECT_EQ(d.pct(1, 100, 3000, 0, 1000 * ms), 100);
  EXPECT_EQ(d.pct(1, 100, 3850, 150, 2000 * ms), 85) << "client 收到了全部送出去的，但主機自己丟了一成五";
  EXPECT_EQ(d.pct(1, 100, 4850, 150, 3000 * ms), 100) << "已經恢復";
  EXPECT_EQ(d.pct(1, -1, 5850, 150, 3500 * ms), -1);
  EXPECT_EQ(d.pct(2, 100, 5900, 150, 3600 * ms), -1) << "換成另一條連線";
  EXPECT_EQ(d.pct(2, 100, 10, 0, 3700 * ms), -1) << "計數器歸零";
}

TEST(VrMultilinkOneLink, MovesToOneOtherLinkAndComesBack) {
  const int64_t ms = 1'000'000;
  using L = ml::one_link_t;
  L p;
  L::cand_t c[3] = {{1, true, true, false, 100 * ms, 10}, {2, false, true, false, 100 * ms, 30}, {3, false, true, false, 100 * ms, 20}};
  EXPECT_EQ(p.update(c, 0, 900 * ms), 0) << "還沒有連線";
  EXPECT_EQ(p.update(c, 3, 1000 * ms), 1);
  c[0].ping_age_ns = 390 * ms;
  EXPECT_EQ(p.update(c, 3, 1300 * ms), 1);
  c[0].ping_age_ns = 410 * ms;
  EXPECT_EQ(p.update(c, 3, 1320 * ms), 3) << "換到往返最短的那一條";
  EXPECT_TRUE(p.lost);
  c[1].rtt_ms10 = 5;
  EXPECT_EQ(p.update(c, 3, 1400 * ms), 3) << "選定後不因為別條快一點就跳";
  c[0].ping_age_ns = 10 * ms;
  EXPECT_EQ(p.update(c, 3, 3000 * ms), 3);
  EXPECT_EQ(p.update(c, 3, 4990 * ms), 3) << "主線要連續正常 2 秒";
  EXPECT_EQ(p.update(c, 3, 5000 * ms), 1);
  EXPECT_FALSE(p.lost) << "換回主線沒有掉東西，不必補關鍵幀";
}

TEST(VrMultilinkOneLink, StaysWhenNothingBetterExists) {
  const int64_t ms = 1'000'000;
  using L = ml::one_link_t;
  L p;
  L::cand_t c[2] = {{1, true, true, false, 0, 10}, {2, false, true, false, 0, 30}};
  EXPECT_EQ(p.update(c, 2, 1000 * ms), 1);
  c[0].ping_age_ns = c[1].ping_age_ns = 600 * ms;
  EXPECT_EQ(p.update(c, 2, 1600 * ms), 1) << "client 卡住、兩條一起沒聲音";
  c[1].ping_age_ns = 50 * ms;
  c[1].muted = true;
  EXPECT_EQ(p.update(c, 2, 1700 * ms), 1);
  c[1].muted = false;
  c[0].ping_age_ns = 0;
  c[0].muted = true;
  EXPECT_EQ(p.update(c, 2, 1800 * ms), 2) << "主線送不動也換";
  c[0].alive = c[1].alive = false;
  EXPECT_EQ(p.update(c, 2, 5000 * ms), 0);
}

TEST(VrMultilinkPhantomLoss, SingleLinkKeepsOldRule) {
  const int64_t ms = 1'000'000;
  ml::phantom_loss_t one;
  EXPECT_FALSE(one.update(1, 99, 19, 2480, 1000 * ms)) << "從來沒有兩條一起送";
  ml::phantom_loss_t p;
  EXPECT_TRUE(p.update(2, 99, 19, 2480, 1000 * ms));
  EXPECT_TRUE(p.update(1, 99, 19, 2480, 2000 * ms)) << "差的那條剛被判沒回應，視窗裡還有它的封包";
  EXPECT_FALSE(p.update(1, 99, 19, 2480, 2600 * ms)) << "已經只剩一條：缺的就是真的";
}
