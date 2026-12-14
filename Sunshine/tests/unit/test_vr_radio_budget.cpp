/**
 * @file tests/unit/test_vr_radio_budget.cpp
 * @brief §VR-RADIO-BUDGET-1214：同一顆無線電兩條都送時兩條合計的線上預算（vr/vr_radio_budget.h）。
 *        重播 12-14 08:32:13（L1 送達率 89%＋救不回的幀）與 08:34:58（上行空檔 84 ms）的情境。
 */
#include "../tests_common.h"

#include <src/vr/vr_radio_budget.h>

#include <string>
#include <vector>

namespace rb = vr::radiobudget;

namespace {
  using namespace std::chrono_literals;
  constexpr int kMax = 178987;  // 12-14 場次的設定上限

  /// 同一顆無線電上的一條連線（rtt 單位 0.1 ms）
  rb::link_in_t radio_link(int slot, int id, int deliv, int rtt_ms10, bool dedicated = false) {
    rb::link_in_t l;
    l.slot = slot;
    l.id = id;
    l.alive = true;
    l.sending = true;
    l.dedicated = dedicated;
    l.deliv_pct = deliv;
    l.rtt_ms10 = rtt_ms10;
    l.shared_radio = true;
    return l;
  }

  std::vector<rb::link_in_t> both_good() {
    return {radio_link(0, 1, 99, 20), radio_link(1, 2, 99, 30, true)};
  }

  struct sim_t {
    rb::policy_t p;
    rb::steady::time_point t = rb::steady::time_point {} + 1000s;
    rb::result_t last;
    std::vector<std::string> log;
    int fec = 20;

    bool has(const std::string &needle) const {
      for (const auto &e : log) {
        if (e.find(needle) != std::string::npos) {
          return true;
        }
      }
      return false;
    }

    int count(const std::string &needle) const {
      int n = 0;
      for (const auto &e : log) {
        n += e.find(needle) != std::string::npos ? 1 : 0;
      }
      return n;
    }

    /// 以 500 ms 一拍跑 secs 秒。控制器頂在上限（applied＝上限、送出＝上限 × 1.2）。gap 跟 hub 一樣每秒才有一個值
    /// （每兩拍的第一拍交，另一拍 −1）
    void run(double secs, const std::vector<rb::link_in_t> &links, int gap_ms = 20, bool frame_lost = false, bool radio_single = false,
             bool pressing = true) {
      const int n = (int) (secs * 2);
      for (int i = 0; i < n; ++i) {
        t += 500ms;
        rb::input_t in;
        in.max_kbps = kMax;
        const int cap = last.cap_kbps > 0 ? last.cap_kbps : kMax;
        in.applied_kbps = pressing ? cap : cap / 2;
        in.send_kbps = pressing ? cap * 12 / 10 : cap / 2;
        in.fec_pct = fec;
        in.radio_single = radio_single;
        in.uplink_gap_ms = i % 2 == 0 ? gap_ms : -1;
        in.frame_lost = frame_lost;
        in.loss_pct = 0.0f;
        last = p.update(t, in, links);
        for (const auto &e : last.events) {
          log.push_back(e);
        }
        if (!last.line10s.empty()) {
          log.push_back(last.line10s);
        }
      }
    }
  };
}  // namespace

TEST(VrRadioBudget, StartsAtHalfTheBudgetPerCopyOnAir) {
  sim_t s;
  s.run(1, both_good());
  EXPECT_TRUE(s.last.active);
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
  // 160000 ÷ 2 ÷ (1.2 × 1.03) ≈ 64724
  EXPECT_EQ(s.last.cap_kbps, rb::policy_t::enc_cap_for(rb::k_start_kbps, 2, 20, kMax));
  EXPECT_NEAR(s.last.cap_kbps, 64724, 2);
  EXPECT_TRUE(s.has("on: video on 2 links of one radio"));
}

TEST(VrRadioBudget, FecIncreaseLowersTheEncoderCap) {
  // 08:33:01～21：上限 75000 但 FEC 30～40%，線上每條 97.5 Mbps。預算是線上量，FEC 升時編碼上限要跟著降
  EXPECT_GT(rb::policy_t::enc_cap_for(160000, 2, 10, kMax), rb::policy_t::enc_cap_for(160000, 2, 40, kMax));
  EXPECT_EQ(rb::policy_t::enc_cap_for(400000, 2, 0, 100000), 100000);  // 不超過 max_kbps
}

TEST(VrRadioBudget, Replay0832LowDeliveryPlusLostFrameCutsAtOnce) {
  sim_t s;
  s.run(10, both_good());
  ASSERT_EQ(s.p.cuts(), 0);
  // 08:32:13：L1 送達率 89%、救不回的幀（同一秒兩個輕微訊號＝嚴重），上行空檔只有 30 ms
  s.run(1, {radio_link(0, 1, 89, 15), radio_link(1, 2, 98, 41, true)}, 30, true);
  EXPECT_EQ(s.p.cuts(), 1);
  EXPECT_EQ(s.p.budget_kbps(), (int) (rb::k_start_kbps * rb::k_cut_factor));
  EXPECT_TRUE(s.has("L1 delivery 89%"));
  EXPECT_TRUE(s.has("a frame could not be recovered"));
}

TEST(VrRadioBudget, Replay0834UplinkGapCutsFastAndRepeatsAfterCooldown) {
  sim_t s;
  s.run(10, both_good());
  // 08:34:58：上行空檔 84 ms（嚴重）連續幾秒
  s.run(1, both_good(), 84);
  EXPECT_EQ(s.p.cuts(), 1);
  EXPECT_TRUE(s.has("uplink gap 84 ms"));
  s.run(1, both_good(), 84);
  EXPECT_EQ(s.p.cuts(), 1) << "冷卻 2 s 內同一串事件不連砍";
  s.run(2, both_good(), 84);
  EXPECT_EQ(s.p.cuts(), 2);
  s.run(20, both_good(), 84);
  EXPECT_EQ(s.p.budget_kbps(), rb::k_min_kbps) << "不低於下限";
}

TEST(VrRadioBudget, SingleMildSecondDoesNotCutButTwoInFiveDo) {
  sim_t s;
  s.run(10, both_good());
  s.run(1, both_good(), 55);  // 一秒輕微空檔
  s.run(4, both_good(), 20);
  EXPECT_EQ(s.p.cuts(), 0);
  s.run(1, both_good(), 55);
  s.run(1, both_good(), 20);
  s.run(1, both_good(), 60);  // 5 秒內第二個輕微的秒＝成串
  EXPECT_EQ(s.p.cuts(), 1);
  EXPECT_TRUE(s.has("2 of the last 5 s bad"));
}

TEST(VrRadioBudget, RttSpikeBlipIsNotACutButBadSegmentIs) {
  sim_t s;
  s.run(10, both_good());
  s.run(1, {radio_link(0, 1, 99, 20), radio_link(1, 2, 100, 376, true)});  // 08:32:56 的 37.6 ms 尖峰
  EXPECT_EQ(s.p.cuts(), 0);
  s.run(1, {radio_link(0, 1, 93, 3894), radio_link(1, 2, 99, 39, true)});  // 08:33:11 的 389 ms
  EXPECT_EQ(s.p.cuts(), 1);
}

TEST(VrRadioBudget, CleanAndPressingRaisesSlowly) {
  sim_t s;
  s.run(19, both_good());
  EXPECT_EQ(s.p.raises(), 0);
  s.run(2, both_good());
  EXPECT_EQ(s.p.raises(), 1);
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps + (int) (rb::k_start_kbps * rb::k_raise_frac));
  // 沒頂到上限（載入畫面）：乾淨也不累積
  sim_t q;
  q.run(60, both_good(), 20, false, false, false);
  EXPECT_EQ(q.p.raises(), 0);
}

TEST(VrRadioBudget, RaiseThatFailsQuicklyDoublesTheWait) {
  sim_t s;
  s.run(21, both_good());
  ASSERT_EQ(s.p.raises(), 1);
  s.run(1, both_good(), 90);
  EXPECT_EQ(s.p.cuts(), 1);
  EXPECT_EQ(s.p.need_s(), 40);
  s.run(39, both_good());
  EXPECT_EQ(s.p.raises(), 1);
  s.run(2, both_good());
  EXPECT_EQ(s.p.raises(), 2);
  // 很久沒再被降：need 回 20 s
  s.run(300, both_good());
  EXPECT_EQ(s.p.need_s(), 20);
}

TEST(VrRadioBudget, BadSecondResetsCleanTime) {
  sim_t s;
  s.run(15, both_good());
  s.run(1, both_good(), 55);  // 輕微、不降，但乾淨時間歸零
  s.run(15, both_good());
  EXPECT_EQ(s.p.raises(), 0);
  EXPECT_EQ(s.p.cuts(), 0);
}

TEST(VrRadioBudget, HeldLinkMeansNoBudgetAndBudgetIsKept) {
  sim_t s;
  s.run(5, both_good());
  s.run(1, both_good(), 90);
  ASSERT_EQ(s.p.cuts(), 1);
  const int kept = s.p.budget_kbps();
  // 停送一條（§VR-LINKCAP-HOLD）：不是全複製了，回到單條規則、不設限
  auto held = both_good();
  held[0].held = true;
  held[0].sending = false;
  s.run(3, held, 200);
  EXPECT_FALSE(s.last.active);
  EXPECT_EQ(s.last.cap_kbps, kMax);
  EXPECT_EQ(s.p.budget_kbps(), kept) << "停送期間不調整";
  EXPECT_TRUE(s.has("off: muted by the quality policy: L1"));
  // 回到兩條都送：接著用記住的預算
  s.run(1, both_good());
  EXPECT_TRUE(s.last.active);
  EXPECT_EQ(s.p.budget_kbps(), kept);
}

TEST(VrRadioBudget, RadioFallbackAndNonSharedLinksAreNotBudgeted) {
  sim_t s;
  s.run(3, both_good(), 20, false, true);  // hub 退回只走一條
  EXPECT_FALSE(s.last.active);
  EXPECT_EQ(s.last.cap_kbps, kMax);
  // 不同無線電（有線＋Wi-Fi）：不套用
  sim_t w;
  auto links = both_good();
  links[0].shared_radio = links[1].shared_radio = false;
  w.run(12, links, 200);
  EXPECT_FALSE(w.last.active);
  EXPECT_EQ(w.last.cap_kbps, kMax);
  EXPECT_EQ(w.count("[VIPLE"), 0);
  EXPECT_EQ(w.log.size(), 0u) << "沒有同一顆無線電的連線時不印 10 秒行";
}

TEST(VrRadioBudget, TenSecondLineHasBudgetAndReason) {
  sim_t s;
  s.run(5, both_good());
  s.run(1, both_good(), 90);
  s.run(6, both_good());
  EXPECT_TRUE(s.has("10s: budget=112000 perCopy=56000"));
  EXPECT_TRUE(s.has("reason=cut (uplink gap 90 ms)"));
}

TEST(VrRadioBudget, UnknownGapAndDeliveryAreClean) {
  sim_t s;
  s.run(30, {radio_link(0, 1, -1, -1), radio_link(1, 2, -1, -1, true)}, -1);
  EXPECT_EQ(s.p.cuts(), 0);
  EXPECT_EQ(s.p.raises(), 1);
}

TEST(VrRadioBudget, HubPauseOfOneLinkKeepsTheTwoCopyCap) {
  // 08:32:14.599：hub 的飽和偵測把 L2 暫停至少 2 s（sending=false、held=false）。這段不可以放成不設限
  sim_t s;
  s.run(5, both_good());
  const int cap = s.last.cap_kbps;
  ASSERT_LT(cap, kMax);
  auto paused = both_good();
  paused[1].sending = false;
  s.run(3, paused);
  EXPECT_TRUE(s.last.active);
  EXPECT_EQ(s.last.cap_kbps, cap);
  s.run(1, both_good());
  EXPECT_EQ(s.last.cap_kbps, cap);
  // 暫停超過 k_pause_keep：當成真的只剩一條，回到單條規則
  s.run(8, paused);
  EXPECT_FALSE(s.last.active);
  EXPECT_EQ(s.last.cap_kbps, kMax);
  EXPECT_TRUE(s.has("off: only 1 link carries video"));
}
