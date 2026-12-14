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
    int applied_fixed = 0;  ///< > 0：控制器停在這個碼率（b3 的 17475），送出量 × 1.3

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

    /// 以 needle 開頭的事件行數（10 秒行的 reason= 裡也可能有同樣的字）
    int count_prefix(const std::string &needle) const {
      int n = 0;
      for (const auto &e : log) {
        n += e.starts_with(needle) ? 1 : 0;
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
        in.applied_kbps = applied_fixed > 0 ? applied_fixed : pressing ? cap : cap / 2;
        in.send_kbps = applied_fixed > 0 ? applied_fixed * 13 / 10 : pressing ? cap * 12 / 10 : cap / 2;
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
  EXPECT_EQ(s.p.budget_kbps(), rb::k_min_kbps) << "不低於下限";
  // §VR-RADIO-BUDGET-EVIDENCE-1214（期望值改了）：降到下限之後空檔照舊＝降了沒用，最後一刀 2＋8 s 後回復到這串之前的值，
  // 而且這串是強證據（綁得住＋上行空檔），遲滯期間連強證據也不再降（交給 radio_dual_t 退回只走一條）
  s.run(20, both_good(), 84);
  EXPECT_EQ(s.p.reverts(), 1);
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
  EXPECT_EQ(s.p.cuts(), 2);
  EXPECT_TRUE(s.has("verify: cut undone 80000 -> 160000 kbps: bad seconds did not drop with less on air"));
  EXPECT_TRUE(s.has("all cuts paused for 60 s"));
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
  // 暫停超過 k_pause_keep：當成真的只剩一條，回到單條規則（§VR-RADIO-BUDGET-STICKY-1214：off 要維持 10 s 才印）
  s.run(8, paused);
  EXPECT_FALSE(s.last.active);
  EXPECT_EQ(s.last.cap_kbps, kMax);
  EXPECT_FALSE(s.has("off: only 1 link carries video"));
  s.run(4, paused);
  EXPECT_TRUE(s.has("off: only 1 link carries video"));
}

// ── §VR-RADIO-BUDGET-STICKY-1214 ─────────────────────────────────

namespace {
  /// b3 的轉接器那條：hub 暫停中（還活著、沒在送影像、不是停送）
  std::vector<rb::link_in_t> l1_paused() {
    auto v = both_good();
    v[0].sending = false;
    v[0].deliv_pct = -1;
    return v;
  }

  /// b3 的轉接器那條剛被放行：自己送不動（送達率 35～79%、往返 +130～357 ms）
  std::vector<rb::link_in_t> l1_rejoined_bad() {
    return {radio_link(0, 1, 50, 1500), radio_link(1, 2, 99, 30, true)};
  }

  /// 先把預算降到下限（08:34:58 那種上行空檔連續幾秒）
  void drive_to_floor(sim_t &s) {
    // §VR-RADIO-BUDGET-EVIDENCE-1214：降到下限、之後真的變乾淨（驗證保留）。原本空檔連 12 s 不停，新規則會判「降了沒用」回復
    s.run(10, both_good());
    s.run(3.5, both_good(), 90);
    ASSERT_EQ(s.p.budget_kbps(), rb::k_min_kbps);
    s.run(12, both_good());
    ASSERT_EQ(s.p.kept(), 1);
    ASSERT_EQ(s.p.budget_kbps(), rb::k_min_kbps);
  }
}  // namespace

TEST(VrRadioBudgetSticky, ReplayB3AdapterPausesEvery10sKeepStateAndRaise) {
  // b3：降到下限後，轉接器每 10～20 秒被 hub 暫停 8 s、放行約 2 s（放行那 2 s 它自己送不動）。原本每次 off／on 把乾淨時間歸零，
  // 整場 clean 0/20、升不回來；現在乾淨時間跨暫停延續，20 s 後就能升（最多升回起始預算）
  sim_t s;
  s.fec = 40;
  drive_to_floor(s);
  const int cuts = s.p.cuts();
  const size_t log0 = s.log.size();
  for (int cycle = 0; cycle < 4; ++cycle) {
    s.run(2, l1_rejoined_bad());
    s.run(8, l1_paused());
  }
  EXPECT_EQ(s.p.cuts(), cuts) << "放行那幾秒是轉接器自己送不動、暫停期間又只扛一份：都不降";
  EXPECT_GE(s.p.raises(), 1) << "乾淨 20 s 後要能升";
  EXPECT_GT(s.p.budget_kbps(), rb::k_min_kbps);
  EXPECT_LE(s.p.budget_kbps(), rb::k_start_kbps) << "含只扛一份的乾淨時間最多升回起始預算";
  int onoff = 0;
  for (size_t i = log0; i < s.log.size(); ++i) {
    onoff += (s.log[i].starts_with("on:") || s.log[i].starts_with("off:")) ? 1 : 0;
  }
  EXPECT_EQ(onoff, 0) << "hub 暫停／恢復不印 on/off";
  EXPECT_TRUE(s.has("flips on/off="));
  // 繼續這樣跑兩分鐘：一路升到起始預算為止，不往上衝
  for (int cycle = 0; cycle < 24; ++cycle) {
    s.run(2, l1_rejoined_bad());
    s.run(8, l1_paused());
  }
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
}

TEST(VrRadioBudgetSticky, BadSecondWhileOneLinkCarriesResetsCleanButDoesNotCut) {
  sim_t s;
  s.run(15, both_good());
  ASSERT_EQ(s.p.cuts(), 0);
  s.run(8, l1_paused());
  EXPECT_GE(s.p.clean_s(), 20) << "暫停期間乾淨的秒數也算";
  s.run(3, l1_paused(), 90);  // 只扛一份時上行空檔 90 ms
  EXPECT_EQ(s.p.cuts(), 0) << "off 期間不降";
  EXPECT_EQ(s.p.clean_s(), 0) << "但乾淨時間歸零";
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
}

TEST(VrRadioBudgetSticky, CooldownAndBackoffCarryAcrossPause) {
  sim_t s;
  s.run(21, both_good());
  ASSERT_EQ(s.p.raises(), 1);
  s.run(1, both_good(), 90);  // 加完很快又降：need 加倍
  ASSERT_EQ(s.p.need_s(), 40);
  const int b = s.p.budget_kbps();
  s.run(0.5, l1_paused());
  s.run(0.5, both_good(), 90);  // 冷卻 2 s 跨暫停延續：不連砍
  EXPECT_EQ(s.p.budget_kbps(), b);
  EXPECT_EQ(s.p.need_s(), 40) << "遲滯跨暫停延續";
}

TEST(VrRadioBudgetSticky, LongPauseRaisesOnlyUpToTheStartBudget) {
  sim_t s;
  s.run(5, both_good());
  s.run(1, both_good(), 90);
  ASSERT_EQ(s.p.budget_kbps(), 112000);
  s.run(300, l1_paused());
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps) << "只扛一份乾淨不證明兩份撐得住更多";
  // 回到兩條都送、乾淨滿 20 s（轉接器剛放行的 3 s 寬限期不算證明）：才往上加
  s.run(20, both_good());
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
  s.run(5, both_good());
  EXPECT_GT(s.p.budget_kbps(), rb::k_start_kbps);
}

TEST(VrRadioBudgetSticky, RejoinedLinkGetsAGraceButSustainedBadDeliveryStillCuts) {
  sim_t s;
  s.run(10, both_good());
  s.run(8, l1_paused());
  s.run(2.5, l1_rejoined_bad());
  EXPECT_EQ(s.p.cuts(), 0) << "剛放行的那條 3 s 內不拿它的送達率判";
  s.run(2, l1_rejoined_bad());
  EXPECT_EQ(s.p.cuts(), 1) << "過了寬限期還是很差：照降";
  // 開場兩條一起開始不算重新加入：第一秒就差照樣降
  sim_t f;
  f.run(1.5, l1_rejoined_bad());
  EXPECT_EQ(f.p.cuts(), 1);
}

TEST(VrRadioBudgetSticky, SustainedOffIsLoggedOnceAndHeldIsLoggedAtOnce) {
  sim_t s;
  s.run(5, both_good());
  s.run(30, l1_paused());
  EXPECT_EQ(s.count_prefix("off: only 1 link carries video"), 1);
  s.run(3, both_good());
  EXPECT_EQ(s.count_prefix("on: video on 2 links"), 1) << "只有開場那一行；回來還沒滿 10 s";
  s.run(10, both_good());
  EXPECT_EQ(s.count_prefix("on: video on 2 links"), 2);
  EXPECT_TRUE(s.has("carried over"));
}

TEST(VrRadioBudgetSticky, ReplayB3WithTheRealLoadStillRecoversToTheStartBudget) {
  // b3 10:31:44 起：fec 40、預算 80000（每份上限 27739），控制器停在 17475（低於 27739 × 0.9），轉接器每 10 s 暫停／放行。
  // 不要求頂到上限時才回得去起始預算；超過起始預算照舊要頂到上限
  sim_t s;
  s.fec = 40;
  drive_to_floor(s);
  s.applied_fixed = 17475;
  for (int cycle = 0; cycle < 3; ++cycle) {
    s.run(2, l1_rejoined_bad());
    s.run(8, l1_paused());
  }
  EXPECT_GE(s.p.raises(), 1);
  for (int cycle = 0; cycle < 30; ++cycle) {
    s.run(2, l1_rejoined_bad());
    s.run(8, l1_paused());
  }
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
  s.run(120, both_good());
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps) << "沒頂到上限：不超過起始預算";
}

// ── §VR-RADIO-BUDGET-EVIDENCE-1214 ─────────────────────────────────

namespace {
  /// 轉接器（L2）被 hub 暫停中；家用那條（L1）送達率 l1_deliv
  std::vector<rb::link_in_t> l2_paused(int l1_deliv = 99, int l1_rtt_ms10 = 20) {
    auto v = std::vector<rb::link_in_t> {radio_link(0, 1, l1_deliv, l1_rtt_ms10), radio_link(1, 2, -1, 30, true)};
    v[1].sending = false;
    return v;
  }

  /// 兩條都送，L2 差（apon_s2 11:24:31：79%、+279 ms；apon_d2 11:35:29：87%、+103 ms）
  std::vector<rb::link_in_t> l2_bad(int deliv, int rtt_ms10) {
    return {radio_link(0, 1, 99, 20), radio_link(1, 2, deliv, rtt_ms10, true)};
  }
}  // namespace

TEST(VrRadioBudgetEvidence, ReplayAponS2ControllerBelowTheCapDoesNotCut) {
  // apon_s2 11:24:31：L2 剛放行 4.7 s，送達率 79%、往返 +279 ms；控制器自己停在 29835（fec 40%），兩份上線量約 86 Mbps，
  // 遠低於 160000——降到 38834 也還在 applied 之上，降了等於沒降
  sim_t s;
  s.fec = 40;
  s.applied_fixed = 29835;
  s.run(10, both_good());
  s.run(8, l2_paused());
  s.run(4, both_good());
  s.run(1, l2_bad(79, 2810));
  EXPECT_EQ(s.p.cuts(), 0);
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
  EXPECT_GE(s.p.skipped_unbound(), 1);
  EXPECT_TRUE(s.has("the budget is not what limits them"));
  // 同一串連著幾秒：說明行最多 10 s 一行
  s.run(3, l2_bad(79, 2810));
  EXPECT_EQ(s.count("not cut ("), 1);
}

TEST(VrRadioBudgetEvidence, ReplayAponS2CutThenStillBadWithOneLinkIsUndone) {
  // 同 11:24:31，但假設預算綁得住（控制器頂在上限）：降了之後 0.3 s hub 就暫停 L2，只扛一份的 L1 照樣每 3 秒一個壞秒
  // （s2 整場 off 期間 bad 3/9、4/9、4/7；熱點關掉的 apoff 也一樣）→ 只扛一份也一樣壞＝不是量太大，回復（間接證據，不進遲滯）
  sim_t s;
  s.fec = 40;
  s.run(10, both_good());
  s.run(1, l2_bad(79, 2810));
  ASSERT_EQ(s.p.cuts(), 1);
  ASSERT_EQ(s.p.budget_kbps(), 112000);
  EXPECT_TRUE(s.p.verifying());
  for (int i = 0; i < 4; ++i) {
    s.run(1, l2_paused(86));
    s.run(2, l2_paused());
  }
  EXPECT_EQ(s.p.reverts(), 1);
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
  EXPECT_TRUE(s.has("bad seconds go on with one link carrying"));
  EXPECT_FALSE(s.has("cuts paused for"));
  EXPECT_FALSE(s.p.suppressed(s.t));
  // 不進遲滯：真的又綁得住又壞，照樣可以降
  s.run(10, both_good());
  s.run(1, l2_bad(79, 2810));
  EXPECT_EQ(s.p.cuts(), 2);
}

TEST(VrRadioBudgetEvidence, ReplayRb4DAftermathRightAfterThePauseIsNotEvidence) {
  // 12-14 rb4_d（部署後真頭盔）：12:22:36 兩份上線量 159798／160000、救不回的幀 → 降；12:22:38.9 hub 暫停 L2；
  // 12:22:41.9～42.3 救不回的幀＋缺包 8.95%＋上行空檔 82 ms 是同一串的餘波。第一版把這 2 個壞秒當成「只扛一份也壞」、
  // 8 s 就回復並進遲滯。現在暫停後 5 s 內只扛一份的秒不算；之後乾淨＝沒有反證，等兩條都送的秒或逾時
  sim_t s;
  s.run(10, both_good());
  s.run(1, both_good(), 30, true);
  s.run(1, both_good(), 30, true);
  ASSERT_EQ(s.p.cuts(), 1);
  s.run(2, both_good());
  s.run(3, l2_paused(), 82, true);  // 餘波
  s.run(8, l2_paused());
  EXPECT_EQ(s.p.reverts(), 0) << "餘波不算只扛一份的反證";
  EXPECT_TRUE(s.p.verifying());
  s.run(40, l2_paused());
  EXPECT_EQ(s.p.reverts(), 1) << "一直沒有兩條都送的秒：逾時，沒證明有效 → 回復";
  EXPECT_TRUE(s.has("no proof it helped"));
  EXPECT_FALSE(s.p.suppressed(s.t));
}

TEST(VrRadioBudgetEvidence, ReplayAponD2CutsThatDoNotHelpWithBothLinksAreUndone) {
  // apon_d2 11:35:23（2 of 5 bad，L2 89%）、11:35:29（L2 +103 ms、87%）降到 80000 之後，兩條都送的 11:35:30～40 照樣 bad 2/9
  // （送達率 68%、往返 +136 ms）→ 兩條都送的壞秒沒有變少，回復到這串之前的 160000
  sim_t s;
  s.fec = 40;
  s.run(10, both_good());
  s.run(1, l2_bad(89, 30));
  s.run(1, both_good());
  s.run(1, l2_bad(89, 30));
  ASSERT_EQ(s.p.cuts(), 1);
  s.run(3, both_good());
  s.run(1, l2_bad(87, 1060));
  ASSERT_EQ(s.p.cuts(), 2);
  ASSERT_EQ(s.p.budget_kbps(), rb::k_min_kbps);
  for (int i = 0; i < 4; ++i) {
    s.run(1, l2_bad(89, 30));
    s.run(2, both_good());
  }
  EXPECT_EQ(s.p.reverts(), 1);
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps) << "整串回復到這串開始前的值";
  EXPECT_TRUE(s.has("bad seconds did not drop with less on air"));
  // 回復後同樣的單條壞秒不再降
  const int cuts = s.p.cuts();
  for (int i = 0; i < 5; ++i) {
    s.run(1, l2_bad(87, 1060));
    s.run(2, both_good());
  }
  EXPECT_EQ(s.p.cuts(), cuts);
}

TEST(VrRadioBudgetEvidence, BothLinksDegradingTogetherAndCutHelpsIsKept) {
  // 兩條同一秒一起變差（指向同一顆無線電的空中時間），降了之後乾淨 → 保留
  sim_t s;
  s.run(10, both_good());
  const std::vector<rb::link_in_t> both_bad {radio_link(0, 1, 85, 20), radio_link(1, 2, 86, 30, true)};
  s.run(2, both_bad);
  ASSERT_EQ(s.p.cuts(), 1);
  EXPECT_TRUE(s.has("2 link(s) degraded this second (strong)"));
  s.run(12, both_good());
  EXPECT_EQ(s.p.kept(), 1);
  EXPECT_EQ(s.p.reverts(), 0);
  EXPECT_EQ(s.p.budget_kbps(), 112000);
  EXPECT_TRUE(s.has("verify: cut kept at 112000 kbps (was 160000 before the cut) - it helped"));
}

TEST(VrRadioBudgetEvidence, StrongEvidenceStillCutsDuringSingleLinkHysteresis) {
  // 先照 apon_d2 進遲滯（那串只有 L2 差＝弱證據 → 只擋單條的訊號）
  sim_t s;
  s.fec = 40;
  s.run(10, both_good());
  s.run(1, l2_bad(89, 30));
  s.run(1, both_good());
  s.run(1, l2_bad(89, 30));
  s.run(3, both_good());
  s.run(1, l2_bad(87, 1060));
  for (int i = 0; i < 4; ++i) {
    s.run(1, l2_bad(89, 30));
    s.run(2, both_good());
  }
  ASSERT_EQ(s.p.reverts(), 1);
  ASSERT_TRUE(s.p.suppressed(s.t));
  EXPECT_TRUE(s.has("single-link cuts paused for 60 s"));
  s.run(10, both_good());
  s.run(1, l2_bad(79, 2810));
  EXPECT_EQ(s.p.cuts(), 2) << "遲滯期間單條變差不降";
  EXPECT_GE(s.p.skipped_suppressed(), 1);
  s.run(10, both_good());
  s.run(2, {radio_link(0, 1, 85, 20), radio_link(1, 2, 86, 30, true)});
  EXPECT_EQ(s.p.cuts(), 3) << "兩條一起變差仍然可以降";
}

TEST(VrRadioBudgetEvidence, NoProofAfterTheCutIsUndoneWithoutHysteresis) {
  sim_t s;
  s.run(5, both_good());
  s.run(1, both_good(), 90);
  ASSERT_EQ(s.p.cuts(), 1);
  auto held = both_good();
  held[0].held = true;
  held[0].sending = false;
  s.run(50, held);
  EXPECT_EQ(s.p.reverts(), 1);
  EXPECT_EQ(s.p.budget_kbps(), rb::k_start_kbps);
  EXPECT_FALSE(s.p.suppressed(s.t)) << "沒證明有效不等於證明無效：不進遲滯";
  EXPECT_TRUE(s.has("no proof it helped"));
}

TEST(VrRadioBudgetEvidence, UndoRestoresTheBackoffDoubling) {
  sim_t s;
  s.run(21, both_good());
  ASSERT_EQ(s.p.raises(), 1);
  s.run(1, both_good(), 90);  // 加完很快又降：need 加倍
  ASSERT_EQ(s.p.need_s(), 40);
  s.run(20, both_good(), 90);  // 降了沒用（連降到下限，最後一刀後 2＋8 s 判定）
  EXPECT_EQ(s.p.reverts(), 1);
  EXPECT_EQ(s.p.need_s(), 20) << "那一刀造成的加倍一起還原";
}

TEST(VrRadioBudgetEvidence, TenSecondLineShowsTheVerifyState) {
  sim_t s;
  s.run(5, both_good());
  s.run(1, both_good(), 90);
  s.run(6, both_good());
  EXPECT_TRUE(s.has("verify=checking("));
  EXPECT_TRUE(s.has("notCut(unbound/paused)=0/0"));
}
