/**
 * @file tests/unit/test_vr_link_cap_policy.cpp
 * @brief §VR-LINKCAP：單連線碼率上限只看實測品質（vr/vr_link_cap_policy.h）。
 */
#include "../tests_common.h"

#include <src/vr/vr_abr_fast.h>
#include <src/vr/vr_link_cap_policy.h>

#include <vector>

namespace lc = vr::linkcap;

namespace {
  using namespace std::chrono_literals;
  constexpr int kMax = 178987;  // 12-11 實測場次的設定上限

  lc::link_in_t wired(int slot = 0, int id = 1) {
    return lc::link_in_t {slot, id, true, true, false, 100, 2};  // 0.2 ms
  }

  lc::link_in_t wifi_good(int slot = 1, int id = 2) {
    return lc::link_in_t {slot, id, true, true, false, 100, 30};  // 3 ms
  }

  lc::link_in_t wifi_bad(int slot = 1, int id = 2) {
    return lc::link_in_t {slot, id, true, true, false, 53, 5000};  // 53%、500 ms（J1 的 L2）
  }

  lc::session_in_t loaded(int send_kbps, bool has_links = true) {
    lc::session_in_t s;
    s.max_kbps = kMax;
    s.loss_pct = 0.0f;
    s.send_kbps = send_kbps;
    s.has_links = has_links;
    return s;
  }

  struct sim_t {
    lc::policy_t p;
    lc::steady::time_point t = lc::steady::time_point {} + 1000s;
    int cap = 0;
    std::vector<std::string> log;

    bool has(const std::string &needle) const {
      for (const auto &e : log) {
        if (e.find(needle) != std::string::npos) {
          return true;
        }
      }
      return false;
    }

    /// 以 500 ms 一拍跑 secs 秒；send_kbps < 0＝跟著上限送滿
    int run(double secs, std::vector<lc::link_in_t> links, lc::session_in_t in) {
      const int n = (int) (secs * 2);
      for (int i = 0; i < n; ++i) {
        t += 500ms;
        lc::session_in_t x = in;
        if (x.send_kbps < 0) {
          x.send_kbps = cap > 0 ? cap : lc::k_levels[0];
        }
        auto r = p.update(t, x, links);
        cap = r.cap_kbps;
        for (auto &e : r.events) {
          log.push_back(e);
        }
      }
      return cap;
    }
  };
}  // namespace

TEST(VrLinkCap, WiredSingleLinkRaisesStepByStepWhenLoadedAndClean) {
  sim_t s;
  EXPECT_EQ(s.run(10, {wired()}, loaded(-1)), 75000);
  EXPECT_EQ(s.run(19, {wired()}, loaded(-1)), 75000);  // 29 s：還沒滿 30 s
  EXPECT_EQ(s.run(2, {wired()}, loaded(-1)), 100000);
  EXPECT_EQ(s.run(31, {wired()}, loaded(-1)), 135000);
  EXPECT_EQ(s.run(31, {wired()}, loaded(-1)), kMax);  // 最後一級之後不另設上限
  EXPECT_EQ(s.p.raises(), 3);
  EXPECT_EQ(s.p.drops(), 0);
}

TEST(VrLinkCap, NoRaiseWithoutLoad) {
  // 遊戲載入中只送 1.7 Mbps：再乾淨也不放寬
  sim_t s;
  EXPECT_EQ(s.run(120, {wired()}, loaded(1700)), 75000);
  // 有負載後要再累積滿 30 s（之前沒負載的時間不算）
  EXPECT_EQ(s.run(20, {wired()}, loaded(75000)), 75000);
  EXPECT_EQ(s.run(11, {wired()}, loaded(75000)), 100000);
}

TEST(VrLinkCap, WifiSingleLinkDropsAtOnceOnLossAndBacksOff) {
  sim_t s;
  EXPECT_EQ(s.run(31, {wifi_good(0, 1)}, loaded(-1)), 100000);
  // 人一走動就掉包：同一拍就壓回 75
  auto in = loaded(-1);
  in.loss_pct = 2.5f;
  EXPECT_EQ(s.run(0.5, {wifi_good(0, 1)}, in), 75000);
  EXPECT_EQ(s.p.drops(), 1);
  EXPECT_EQ(s.p.need_s(), 60);  // 下一次要 60 s
  EXPECT_EQ(s.run(45, {wifi_good(0, 1)}, loaded(-1)), 75000);
  EXPECT_EQ(s.run(16, {wifi_good(0, 1)}, loaded(-1)), 100000);
  // 再壓回一次：120 s
  EXPECT_EQ(s.run(0.5, {wifi_good(0, 1)}, in), 75000);
  EXPECT_EQ(s.p.need_s(), 120);
  // 5 分鐘沒再被壓回：恢復 30 s（期間 120 s 一到就已經放寬過，這裡只看需要的時間）
  s.run(301, {wifi_good(0, 1)}, loaded(-1));
  EXPECT_EQ(s.p.need_s(), 30);
}

TEST(VrLinkCap, SmallLossBelowThresholdIsNotADrop) {
  sim_t s;
  auto in = loaded(-1);
  in.loss_pct = 0.4f;  // 控制器也當成沒丟包的零星缺包
  EXPECT_EQ(s.run(31, {wired()}, in), 100000);
}

TEST(VrLinkCap, RttAnomalyOnTheOnlyLinkDrops) {
  sim_t s;
  EXPECT_EQ(s.run(31, {wifi_good(0, 1)}, loaded(-1)), 100000);
  auto l = wifi_good(0, 1);
  l.rtt_ms10 = 450;  // 3 ms → 45 ms：多出 42 ms
  EXPECT_EQ(s.run(0.5, {l}, loaded(-1)), 75000);
  EXPECT_EQ(s.p.drops(), 1);
}

TEST(VrLinkCap, RepairHoldAndControllerCutDrop) {
  sim_t s;
  EXPECT_EQ(s.run(31, {wired()}, loaded(-1)), 100000);
  auto in = loaded(-1);
  in.repair_hold = true;
  EXPECT_EQ(s.run(0.5, {wired()}, in), 75000);
  EXPECT_EQ(s.run(61, {wired()}, loaded(-1)), 100000);
  in = loaded(-1);
  in.controller_cut = true;
  EXPECT_EQ(s.run(0.5, {wired()}, in), 75000);
  EXPECT_EQ(s.p.drops(), 2);
}

TEST(VrLinkCap, WiredPlusBadWifiIsSingleLink) {
  // J1／G6 的形狀：有線很好、Wi-Fi 送達率 53%、往返 500 ms。原本算兩條、一開場就放到 179
  sim_t s;
  EXPECT_EQ(s.run(10, {wired(0, 1), wifi_bad(1, 2)}, loaded(-1)), 75000);
  EXPECT_FALSE(s.p.multi());
  EXPECT_EQ(s.p.held_count(), 0);  // 開環：hold_allowed 沒開（sim 的預設），不停送
  // Wi-Fi 偶爾好個幾秒（J1 的 10 秒樣本裡有 100%／2.7 ms）也不算數
  for (int k = 0; k < 6; ++k) {
    s.run(5, {wired(0, 1), wifi_good(1, 2)}, loaded(-1));
    s.run(5, {wired(0, 1), wifi_bad(1, 2)}, loaded(-1));
  }
  EXPECT_FALSE(s.p.multi());
  EXPECT_EQ(s.p.counted(), 1);  // 只有有線算數
  // 有線一開場就算數，Wi-Fi 變差不打斷單連線的乾淨累積：照單連線規則放寬（70 s：兩級）
  EXPECT_EQ(s.cap, 135000);
  EXPECT_EQ(s.run(31, {wired(0, 1), wifi_bad(1, 2)}, loaded(-1)), kMax);
  EXPECT_EQ(s.p.drops(), 0);
}

TEST(VrLinkCap, TwoGoodLinksNoCapFromTheStart) {
  // 使用者決定（12-13 第二輪）：兩條活著、在送、沒被量到變差 -> 開場就不設上限，不等 30 秒負載乾淨
  sim_t s;
  auto w = wired(0, 1), f = wifi_good(1, 2);
  w.deliv_pct = f.deliv_pct = -1;  // 載入中只送 1.7 Mbps：送達率還不知道，也不算變差
  EXPECT_EQ(s.run(0.5, {w, f}, loaded(1700)), kMax);
  EXPECT_TRUE(s.p.multi());
  EXPECT_EQ(s.run(60, {wired(0, 1), wifi_good(1, 2)}, loaded(-1)), kMax);
  // 其中一條變差：立刻回單連線規則、從 75 開始
  EXPECT_EQ(s.run(0.5, {wired(0, 1), wifi_bad(1, 2)}, loaded(-1)), 75000);
  EXPECT_FALSE(s.p.multi());
}

TEST(VrLinkCap, LinkNotYetConfirmedAtStartIsNotDegraded) {
  // 12-13 CachyOS R1：開場第一拍連線還沒確認（alive=false），不可以當成斷線而要等 30 s
  sim_t s;
  auto w0 = wired(0, 1), f0 = wifi_good(1, 2);
  w0.alive = f0.alive = w0.sending = f0.sending = false;
  w0.deliv_pct = f0.deliv_pct = w0.rtt_ms10 = f0.rtt_ms10 = -1;
  EXPECT_EQ(s.run(0.5, {w0, f0}, loaded(0)), 75000);
  EXPECT_EQ(s.run(0.5, {wired(0, 1), wifi_good(1, 2)}, loaded(-1)), kMax);
  EXPECT_TRUE(s.p.multi());
  // 確認過之後斷線：才算變差
  auto dead = wifi_good(1, 2);
  dead.alive = false;
  EXPECT_EQ(s.run(0.5, {wired(0, 1), dead}, loaded(-1)), 75000);
  EXPECT_EQ(s.run(5, {wired(0, 1), wifi_good(1, 2)}, loaded(-1)), 75000);  // 要重新好滿 30 s
}

TEST(VrLinkCap, LinkThatWentBadCountsAgainOnlyAfter30sClean) {
  sim_t s;
  EXPECT_EQ(s.run(5, {wired(0, 1), wifi_good(1, 2)}, loaded(-1)), kMax);
  auto slow = wifi_good(1, 2);
  slow.rtt_ms10 = 450;  // 往返多出 42 ms：變差（還不到停送的 100 ms）
  // §VR-LINKCAP-DUP-1214：有線在撐同一份影像，3 s 內先容忍（照樣算數）；連續超過 3 s 才不算數
  EXPECT_EQ(s.run(3, {wired(0, 1), slow}, loaded(-1)), kMax);
  EXPECT_EQ(s.p.counted(), 2);
  EXPECT_EQ(s.run(0.5, {wired(0, 1), slow}, loaded(-1)), 75000);
  EXPECT_EQ(s.p.counted(), 1);
  // 好回來了：要連續好滿 30 秒才再算數
  EXPECT_EQ(s.run(29, {wired(0, 1), wifi_good(1, 2)}, loaded(-1)), 75000);
  EXPECT_FALSE(s.p.multi());
  // 中間送達率 92%（不到變差、也不算好）：累積暫停、不歸零
  auto meh = wifi_good(1, 2);
  meh.deliv_pct = 92;
  EXPECT_EQ(s.run(5, {wired(0, 1), meh}, loaded(-1)), 100000);  // 這段期間單連線規則已放寬一級
  EXPECT_EQ(s.run(1.5, {wired(0, 1), wifi_good(1, 2)}, loaded(-1)), kMax);
  EXPECT_TRUE(s.p.multi());
  EXPECT_EQ(s.p.held_count(), 0);  // 只是變差、沒有「很差」：不停送
}

TEST(VrLinkCap, LinkThatIsNotCarryingVideoDoesNotCount) {
  // 自動模式下第二條在探測（不送影像）：沒有冗餘，不算兩條
  sim_t s;
  auto probing = wifi_good(1, 2);
  probing.sending = false;
  probing.deliv_pct = -1;
  EXPECT_EQ(s.run(60, {wired(0, 1), probing}, loaded(-1)), 100000);
  EXPECT_FALSE(s.p.multi());
}

TEST(VrLinkCap, DedicatedAdapterLinkKeepsNoCapUntilMeasuredBad) {
  sim_t s;
  auto adapter = wifi_good(0, 1);
  adapter.dedicated = true;
  adapter.deliv_pct = -1;  // 剛開始還沒量到
  EXPECT_EQ(s.run(1, {adapter}, loaded(1700)), kMax);
  adapter.deliv_pct = 100;
  EXPECT_EQ(s.run(20, {adapter}, loaded(-1)), kMax);
  adapter.deliv_pct = 70;
  EXPECT_EQ(s.run(0.5, {adapter}, loaded(-1)), 75000);
}

TEST(VrLinkCap, SessionWithoutMultiLinkUsesSessionSignals) {
  sim_t s;
  auto in = loaded(-1, false);
  in.rtt_ms = 1.0;
  in.rtt_base_ms = 1.0;
  EXPECT_EQ(s.run(31, {}, in), 100000);
  in.rtt_ms = 45.0;
  EXPECT_EQ(s.run(0.5, {}, in), 75000);
}

TEST(VrLinkCap, LowerConfiguredBitrateIsNeverRaised) {
  sim_t s;
  auto in = loaded(-1);
  in.max_kbps = 60000;
  EXPECT_EQ(s.run(200, {wired()}, in), 60000);
}

TEST(VrLinkCap, HubSlotWithNewIdStartsOver) {
  sim_t s;
  s.run(31, {wired(0, 1), wifi_good(1, 2)}, loaded(-1));
  EXPECT_TRUE(s.p.multi());
  s.run(0.5, {wired(0, 1), wifi_bad(1, 2)}, loaded(-1));
  EXPECT_FALSE(s.p.multi());
  // 熱加入把 slot 1 換成另一條連線：舊連線的「變差」不帶過去，新的那條沒被量到變差就算數
  EXPECT_EQ(s.run(0.5, {wired(0, 1), wifi_good(1, 3)}, loaded(-1)), kMax);
  EXPECT_TRUE(s.p.multi());
}

// 放寬上限之後，控制器真的會往上爬（tick() 的 1c：healthy 而且低於上限 -> RAMP）；壓回時同一拍夾到 75
TEST(VrLinkCap, RealControllerRampsWhenCapIsRaisedAndClampsWhenDropped) {
  vr::abr::fast_controller_t c(kMax);
  sim_t s;
  auto t = s.t;
  int applied = kMax;
  auto step = [&](std::vector<lc::link_in_t> links, lc::session_in_t in, double secs) {
    for (int i = 0; i < (int) (secs * 10); ++i) {
      t += 100ms;
      c.on_rtt(1, t);
      c.on_rates(applied, applied, t);
      in.send_kbps = applied;
      in.controller_cut = false;
      auto r = s.p.update(t, in, links);
      c.set_cap_kbps(r.cap_kbps);
      c.set_applied_kbps(applied, t);
      if (auto v = c.tick(t)) {
        applied = *v;
      }
    }
  };
  step({wired()}, loaded(0), 5);
  EXPECT_EQ(applied, 75000);
  step({wired()}, loaded(0), 31);
  EXPECT_EQ(s.p.level(), 1);
  step({wired()}, loaded(0), 8);  // 區網每秒約 8%：75 -> 100 不到 5 秒
  EXPECT_EQ(applied, 100000);
  auto bad = loaded(0);
  bad.loss_pct = 3.0f;
  step({wired()}, bad, 0.1);
  EXPECT_EQ(applied, 75000);
}

// 從一開始就慢的連線（送達率 100%、往返 800 ms）：只跟自己比看不出來，要跟最快的那條比
TEST(VrLinkCap, LinkSlowFromTheStartDoesNotCount) {
  sim_t s;
  auto slow = wifi_good(1, 2);
  slow.rtt_ms10 = 8000;
  EXPECT_EQ(s.run(60, {wired(0, 1), slow}, loaded(-1)), 100000);
  EXPECT_FALSE(s.p.multi());
  EXPECT_EQ(s.p.counted(), 1);
}

// 高碼率時掉二十幾包就救不回一幀，比例只有 0.3%：控制器記到救不回的幀就壓回
TEST(VrLinkCap, UnrecoveredFrameDropsEvenWhenLossRatioIsSmall) {
  sim_t s;
  EXPECT_EQ(s.run(31, {wired()}, loaded(-1)), 100000);
  auto in = loaded(-1);
  in.loss_pct = 0.3f;
  in.frame_lost = true;
  EXPECT_EQ(s.run(0.5, {wired()}, in), 75000);
  EXPECT_EQ(s.p.drops(), 1);
}

// ---------------------------------------------------------------------------------------------------------------
// §VR-LINKCAP-HOLD：品質差的連線停送（閉環：政策說停送的那條，下一拍就只剩探測流量、送達率不知道）
namespace {
  struct link_nature_t {
    lc::link_in_t when_sending;  ///< 在送影像時回報的樣子
    double probe_ratio = 1.0;  ///< 停送中探測封包送到的比例
    bool alive = true;
  };

  struct cl_sim_t {
    lc::policy_t p;
    lc::steady::time_point t = lc::steady::time_point {} + 1000s;
    int cap = 0;
    std::vector<std::string> log;
    std::vector<lc::hold_change_t> changes;
    std::vector<uint64_t> tx;
    std::vector<uint32_t> rx;

    bool has(const std::string &needle) const {
      for (const auto &e : log) {
        if (e.find(needle) != std::string::npos) {
          return true;
        }
      }
      return false;
    }

    /// 0.5 s 一拍跑 secs 秒；回傳最後的上限
    int run(double secs, std::vector<link_nature_t> nat, lc::session_in_t in) {
      tx.resize(std::max(tx.size(), nat.size()));
      rx.resize(std::max(rx.size(), nat.size()));
      in.hold_allowed = true;
      const int n = (int) (secs * 2);
      for (int i = 0; i < n; ++i) {
        t += 500ms;
        std::vector<lc::link_in_t> links;
        for (size_t k = 0; k < nat.size(); ++k) {
          lc::link_in_t l = nat[k].when_sending;
          l.slot = (int) k;
          l.alive = nat[k].alive;
          l.held = p.held((int) k);
          if (l.held) {
            // 停送：退回探測，每秒一批約 110 包，不夠算送達率
            l.sending = false;
            l.deliv_pct = -1;
            tx[k] += 55;
            rx[k] += (uint32_t) (55 * nat[k].probe_ratio);
          } else if (l.alive) {
            tx[k] += 7500;  // 180 Mbps
            rx[k] += (uint32_t) (7500 * std::max(0, l.deliv_pct) / 100);
          }
          if (!l.alive) {
            l.sending = false;
          }
          l.tx_pkts = tx[k];
          l.rx_pkts = rx[k];
          links.push_back(l);
        }
        lc::session_in_t x = in;
        if (x.send_kbps < 0) {
          x.send_kbps = cap > 0 ? cap : lc::k_levels[0];
        }
        auto r = p.update(t, x, links);
        cap = r.cap_kbps;
        for (auto &e : r.events) {
          log.push_back(e);
        }
        for (auto &c : r.holds) {
          changes.push_back(c);
        }
      }
      return cap;
    }
  };

  link_nature_t n_wired() {
    return {wired(0, 1)};
  }

  link_nature_t n_wifi_bad(double probe_ratio = 0.5) {
    return {wifi_bad(1, 2), probe_ratio};
  }

  link_nature_t n_wifi_good() {
    return {wifi_good(1, 2), 1.0};
  }
}  // namespace

TEST(VrLinkCapHold, PoorLinkIsHeldAfter10sThenProbedAndResumed) {
  cl_sim_t s;
  s.run(9.5, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_FALSE(s.p.held(1));  // 不到 10 s
  s.run(1, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_TRUE(s.p.held(1));
  EXPECT_FALSE(s.p.held(0));  // 好的那條絕不停送
  EXPECT_TRUE(s.has("mute L2 reason=poor for 10 s while L1 is good"));
  ASSERT_EQ(s.changes.size(), 1u);
  EXPECT_TRUE(s.changes[0].hold);
  // 停送中探測只送到一半、往返仍 500 ms：一直停著
  s.run(60, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_TRUE(s.p.held(1));
  // 往返回到 3 ms、探測全到：要連續乾淨滿 20 s 才恢復（探測送達率要先結算出一個好的視窗，約 9 s），
  // 恢復後回到一般探測（不是立刻送）
  auto recovered = n_wifi_bad(1.0);
  recovered.when_sending.rtt_ms10 = 30;
  s.run(20, {n_wired(), recovered}, loaded(-1));
  EXPECT_TRUE(s.p.held(1));
  s.run(12, {n_wired(), recovered}, loaded(-1));
  EXPECT_FALSE(s.p.held(1));
  EXPECT_TRUE(s.has("unmute L2 reason=clean for 20 s"));
  ASSERT_EQ(s.changes.size(), 2u);
  EXPECT_FALSE(s.changes[1].hold);
  EXPECT_FALSE(s.changes[1].immediate);
}

TEST(VrLinkCapHold, ProbeLossKeepsItHeldEvenWhenRttLooksClean) {
  // 停送後沒有負載，差的 Wi-Fi 往返會回到幾 ms；探測封包仍掉一半 -> 不恢復
  cl_sim_t s;
  s.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  auto quiet = n_wifi_bad(0.5);
  quiet.when_sending.rtt_ms10 = 30;
  s.run(120, {n_wired(), quiet}, loaded(-1));
  EXPECT_TRUE(s.p.held(1));
}

TEST(VrLinkCapHold, OccasionalGoodSampleDoesNotResetTheTimer) {
  // J1 的差 Wi-Fi 每隔幾十秒有一個 100%／2.7 ms 的瞬間值：不連續好滿 3 s 不歸零
  cl_sim_t s;
  for (int k = 0; k < 4 && !s.p.held(1); ++k) {
    s.run(3, {n_wired(), n_wifi_bad()}, loaded(-1));
    s.run(1, {n_wired(), n_wifi_good()}, loaded(-1));
  }
  EXPECT_TRUE(s.p.held(1));
  // 對照：連續好 3 s 就歸零，永遠累積不到 10 s
  cl_sim_t c;
  for (int k = 0; k < 10; ++k) {
    c.run(6, {n_wired(), n_wifi_bad()}, loaded(-1));
    c.run(3, {n_wired(), n_wifi_good()}, loaded(-1));
  }
  EXPECT_FALSE(c.p.held(1));
}

TEST(VrLinkCapHold, LossOnTheRemainingLinkUnmutesAtOnce) {
  cl_sim_t s;
  s.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  auto in = loaded(-1);
  in.loss_pct = 2.0f;
  s.run(0.5, {n_wired(), n_wifi_bad()}, in);
  EXPECT_FALSE(s.p.held(1));
  ASSERT_FALSE(s.changes.empty());
  EXPECT_FALSE(s.changes.back().hold);
  EXPECT_TRUE(s.changes.back().immediate);
  EXPECT_TRUE(s.has("unmute L2 reason=the stream is not clean (loss 2.0%)"));
  // 救不回的幀也一樣
  cl_sim_t f;
  f.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
  ASSERT_TRUE(f.p.held(1));
  in = loaded(-1);
  in.frame_lost = true;
  f.run(0.5, {n_wired(), n_wifi_bad()}, in);
  EXPECT_FALSE(f.p.held(1));
  EXPECT_TRUE(f.changes.back().immediate);
}

TEST(VrLinkCapHold, RemainingLinkRttOrDeliveryOrDeathUnmutesAtOnce) {
  for (int mode = 0; mode < 3; ++mode) {
    cl_sim_t s;
    s.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
    ASSERT_TRUE(s.p.held(1));
    auto w = n_wired();
    if (mode == 0) {
      w.when_sending.rtt_ms10 = 450;  // 往返多出 45 ms
    } else if (mode == 1) {
      w.when_sending.deliv_pct = 85;
    } else {
      w.alive = false;
    }
    s.run(0.5, {w, n_wifi_bad()}, loaded(-1));
    EXPECT_FALSE(s.p.held(1)) << "mode " << mode;
    EXPECT_TRUE(s.changes.back().immediate) << "mode " << mode;
    EXPECT_TRUE(s.has("unmute L2 reason=")) << "mode " << mode;
  }
}

TEST(VrLinkCapHold, QuickReholdDoublesTheCleanTimeNeeded) {
  cl_sim_t s;
  s.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  EXPECT_EQ(s.p.unhold_need_s(1), 20);
  auto quiet = n_wifi_bad(1.0);
  quiet.when_sending.rtt_ms10 = 30;
  s.run(21, {n_wired(), quiet}, loaded(-1));
  ASSERT_FALSE(s.p.held(1));
  // 一送影像又變差：10 s 後再停送，下一次要 40 s
  s.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  EXPECT_EQ(s.p.unhold_need_s(1), 40);
  s.run(21, {n_wired(), quiet}, loaded(-1));
  EXPECT_TRUE(s.p.held(1));
  s.run(20, {n_wired(), quiet}, loaded(-1));
  EXPECT_FALSE(s.p.held(1));
  // 再失敗兩次：80、160（封頂）
  s.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_EQ(s.p.unhold_need_s(1), 80);
  s.run(81, {n_wired(), quiet}, loaded(-1));
  s.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_EQ(s.p.unhold_need_s(1), 160);
}

TEST(VrLinkCapHold, NoHoldWithoutAGoodPartnerDirtyStreamOrPermission) {
  // 兩條都差：沒有別條撐得住，不停送
  cl_sim_t a;
  auto bad1 = n_wifi_bad();
  bad1.when_sending.slot = 0;
  bad1.when_sending.id = 1;
  a.run(60, {bad1, n_wifi_bad()}, loaded(-1));
  EXPECT_EQ(a.p.held_count(), 0);
  // 場次一直不乾淨（缺包）：不停送
  cl_sim_t b;
  auto in = loaded(-1);
  in.loss_pct = 3.0f;
  b.run(60, {n_wired(), n_wifi_bad()}, in);
  EXPECT_EQ(b.p.held_count(), 0);
  // 呼叫端不允許（不是 auto、或同一顆無線電）：不停送
  sim_t c;
  c.run(60, {wired(0, 1), wifi_bad(1, 2)}, loaded(-1));
  EXPECT_EQ(c.p.held_count(), 0);
  // 另一條變差過、還沒重新好滿 30 s：不算「確定是好的」
  cl_sim_t d;
  auto shaky = n_wired();
  shaky.when_sending.deliv_pct = 85;
  d.run(1, {shaky, n_wifi_bad()}, loaded(-1));
  d.run(20, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_EQ(d.p.held_count(), 0);
  d.run(21, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_EQ(d.p.held_count(), 1);
}

TEST(VrLinkCapHold, SingleLinkRulesApplyWhileOneIsHeld) {
  cl_sim_t s;
  s.run(11, {n_wired(), n_wifi_bad()}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  EXPECT_EQ(s.cap, 75000);
  EXPECT_FALSE(s.p.multi());
  EXPECT_EQ(s.p.counted(), 1);
  // 只剩有線在送：照單連線規則一級一級放寬（開場的 11 s 已經算在乾淨時間裡）
  EXPECT_EQ(s.run(20, {n_wired(), n_wifi_bad()}, loaded(-1)), 100000);
  auto in = loaded(-1);
  in.loss_pct = 2.0f;
  EXPECT_EQ(s.run(0.5, {n_wired(), n_wifi_bad()}, in), 75000);  // 有線掉包：壓回 75、同一拍恢復雙送
  EXPECT_FALSE(s.p.held(1));
}

TEST(VrLinkCapHold, DedicatedAdapterException) {
  // 轉接器熱點好、家用 Wi-Fi 很差被停送：熱點那條照樣當成兩條，不設上限
  cl_sim_t s;
  link_nature_t adapter {wifi_good(0, 1)};
  adapter.when_sending.dedicated = true;
  EXPECT_EQ(s.run(11, {adapter, n_wifi_bad()}, loaded(-1)), kMax);
  EXPECT_TRUE(s.p.held(1));
  EXPECT_EQ(s.run(30, {adapter, n_wifi_bad()}, loaded(-1)), kMax);
  // 反過來：熱點很差被停送、只剩家用 Wi-Fi -> 單連線規則
  cl_sim_t r;
  link_nature_t bad_adapter {wifi_bad(0, 1), 0.5};
  bad_adapter.when_sending.dedicated = true;
  link_nature_t home {wifi_good(1, 2)};
  EXPECT_EQ(r.run(11, {bad_adapter, home}, loaded(-1)), 75000);
  EXPECT_TRUE(r.p.held(0));
  EXPECT_FALSE(r.p.multi());
}

// 12-11 J1 的 L2（10 秒一次的瞬間值，照順序重播，每個值撐 10 s）：L2 要被停送、L1 絕不停送
TEST(VrLinkCapHold, ReplayJ1) {
  struct smp_t {
    int deliv;
    int rtt10;
  };
  const smp_t l2[] = {{91, 1246}, {83, 5320}, {53, 4771}, {100, 8155}, {64, 10443}, {99, 66}, {93, 3242}, {100, 3149}, {100, 27}, {29, 4449},
                      {100, 5888}, {87, 6872}, {76, 8364}, {52, 12595}, {66, 8055}, {85, 9600}, {100, 45}};
  const int l1_rtt[] = {2, 16, 9, 2, 11, 2, 4, 7, 2, 2, 2, 2, 2, 2, 3, 2, 2};
  cl_sim_t s;
  int held_at = -1;
  for (size_t i = 0; i < std::size(l2); ++i) {
    link_nature_t a {wired(0, 1)};
    a.when_sending.rtt_ms10 = l1_rtt[i];
    a.when_sending.deliv_pct = 99;
    link_nature_t b {lc::link_in_t {1, 2, true, true, false, l2[i].deliv, l2[i].rtt10}, 0.6};
    s.run(10, {a, b}, loaded(-1));
    EXPECT_FALSE(s.p.held(0));
    if (held_at < 0 && s.p.held(1)) {
      held_at = (int) i;
    }
  }
  EXPECT_GE(held_at, 0);
  EXPECT_LE(held_at, 2);  // 最晚第 3 個 10 秒內停送
  EXPECT_TRUE(s.p.held(1));  // 探測一直掉 40%：整段沒恢復
}

// 12-13 CachyOS R3b：差的那條在送時，每 7～10 s 就有一張救不回的幀。偶爾不乾淨只暫停累積，照樣停送
TEST(VrLinkCapHold, SparseFrameLossOnlyPausesTheTimer) {
  cl_sim_t s;
  auto lost = loaded(-1);
  lost.frame_lost = true;
  for (int k = 0; k < 4 && !s.p.held(1); ++k) {
    s.run(4.5, {n_wired(), n_wifi_bad()}, loaded(-1));
    if (!s.p.held(1)) {
      s.run(0.5, {n_wired(), n_wifi_bad()}, lost);
    }
  }
  EXPECT_TRUE(s.p.held(1));
}

// 緊急恢復之後，下一次要很差更久才停（10 -> 20 -> 40 s），免得每十幾秒停送、恢復一次
TEST(VrLinkCapHold, EmergencyUnmuteDoublesTheNextHoldTime) {
  cl_sim_t s;
  auto lost = loaded(-1);
  lost.loss_pct = 2.0f;
  s.run(10.5, {n_wired(), n_wifi_bad()}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  s.run(0.5, {n_wired(), n_wifi_bad()}, lost);
  ASSERT_FALSE(s.p.held(1));
  s.run(15, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_FALSE(s.p.held(1));  // 現在要 20 s
  s.run(6, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_TRUE(s.p.held(1));
  EXPECT_TRUE(s.has("mute L2 reason=poor for 20 s"));
  s.run(0.5, {n_wired(), n_wifi_bad()}, lost);
  ASSERT_FALSE(s.p.held(1));
  s.run(35, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_FALSE(s.p.held(1));  // 現在要 40 s
  s.run(6, {n_wired(), n_wifi_bad()}, loaded(-1));
  EXPECT_TRUE(s.p.held(1));
}

// ---------------------------------------------------------------------------------------------------------------
// §VR-ML-ADAPTER-1214：同一顆無線電＋轉接器熱點（12-14 使用者要求：轉接器在時兩條都送）
namespace {
  /// 同一顆無線電上的轉接器熱點那條
  link_nature_t n_radio_adapter(int deliv = 100, int slot = 1, int id = 2) {
    link_nature_t n {lc::link_in_t {slot, id, true, true, true, deliv, 40}};
    n.when_sending.shared_radio = true;
    return n;
  }

  /// 同一顆無線電上的家用 Wi-Fi（session link）
  link_nature_t n_radio_home(int deliv = 100, int slot = 0, int id = 1) {
    link_nature_t n {lc::link_in_t {slot, id, true, true, false, deliv, 30}};
    n.when_sending.shared_radio = true;
    return n;
  }
}  // namespace

// 12-14 07:10 的場次：轉接器那條活著、沒在送影像（還在探測）、送達率不知道 -> 例外照樣成立，不套 75 Mbps
TEST(VrLinkCapRadio, AdapterAliveButNotSendingStillLiftsTheCap) {
  sim_t s;
  auto home = wifi_good(0, 1);
  home.deliv_pct = 96;
  home.shared_radio = true;
  auto adapter = wifi_good(1, 2);
  adapter.dedicated = true;
  adapter.sending = false;
  adapter.deliv_pct = -1;
  adapter.shared_radio = true;
  EXPECT_EQ(s.run(30, {home, adapter}, loaded(-1)), kMax);
  EXPECT_TRUE(s.p.multi());
  // 轉接器那條斷線（確認過之後）-> 變差、例外取消，單連線規則從 75 開始
  adapter.alive = false;
  EXPECT_EQ(s.run(0.5, {home, adapter}, loaded(-1)), 75000);
  EXPECT_FALSE(s.p.multi());
}

// 兩條都好（同一顆無線電、兩條都送）：一開場就不設上限，也不停送任何一條
TEST(VrLinkCapRadio, BothGoodNoCapAndNoHold) {
  cl_sim_t s;
  EXPECT_EQ(s.run(60, {n_radio_home(98), n_radio_adapter(99)}, loaded(-1)), kMax);
  EXPECT_EQ(s.p.held_count(), 0);
  EXPECT_EQ(s.p.counted(), 2);
}

// 轉接器那條變差（< 80%）、家用 Wi-Fi 被它拖到 91%（10-06 的樣子）：一般規則的「另一條 ≥ 95%」不成立，同一顆無線電時照樣停送
TEST(VrLinkCapRadio, PoorAdapterIsHeldEvenThoughHomeIsDraggedTo91) {
  cl_sim_t s;
  auto home = n_radio_home(91);
  auto adapter = n_radio_adapter(70);
  s.run(9.5, {home, adapter}, loaded(-1));
  EXPECT_FALSE(s.p.held(1));
  s.run(1, {home, adapter}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  EXPECT_FALSE(s.p.held(0));
  EXPECT_TRUE(s.has("mute L2 reason=poor for 10 s while L1 is good"));
  // 轉接器變差 -> 例外取消、只剩家用 Wi-Fi：單連線規則
  EXPECT_EQ(s.cap, 75000);
  // 停送後頭兩秒家用 Wi-Fi 還在 88%、場次缺包 2%：寬限期內不算緊急
  auto lost = loaded(-1);
  lost.loss_pct = 2.0f;
  s.run(2, {n_radio_home(88), adapter}, lost);
  EXPECT_TRUE(s.p.held(1));
  // 家用 Wi-Fi 回到 99%：繼續停送
  s.run(10, {n_radio_home(99), adapter}, loaded(-1));
  EXPECT_TRUE(s.p.held(1));
  // 寬限期過了，場次缺包 -> 立刻恢復雙送
  s.run(0.5, {n_radio_home(99), adapter}, lost);
  EXPECT_FALSE(s.p.held(1));
}

// 寬限期內另一條掉到 80% 以下或斷線照樣立刻恢復
TEST(VrLinkCapRadio, GraceDoesNotCoverACollapsingPartner) {
  cl_sim_t s;
  auto adapter = n_radio_adapter(70);
  s.run(10.5, {n_radio_home(91), adapter}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  s.run(0.5, {n_radio_home(60), adapter}, loaded(-1));
  EXPECT_FALSE(s.p.held(1));
}

// 家用 Wi-Fi 變差、轉接器好：停送家用 Wi-Fi，轉接器那條撐著 -> 不設上限
TEST(VrLinkCapRadio, PoorHomeIsHeldAdapterKeepsNoCap) {
  cl_sim_t s;
  EXPECT_EQ(s.run(11, {n_radio_home(65), n_radio_adapter(92)}, loaded(-1)), kMax);
  EXPECT_TRUE(s.p.held(0));
  EXPECT_FALSE(s.p.held(1));
  EXPECT_EQ(s.run(30, {n_radio_home(65), n_radio_adapter(97)}, loaded(-1)), kMax);
}

// 放寬只限同一顆無線電：不同無線電時另一條 91% 不算「確定是好的」，照舊不停送
TEST(VrLinkCapRadio, RelaxedPartnerRuleOnlyOnASharedRadio) {
  cl_sim_t s;
  link_nature_t a {lc::link_in_t {0, 1, true, true, false, 91, 30}};
  link_nature_t b {lc::link_in_t {1, 2, true, true, false, 70, 40}};
  s.run(30, {a, b}, loaded(-1));
  EXPECT_EQ(s.p.held_count(), 0);
  // 兩條都差（同一顆無線電、另一條沒高出 10 個百分點）也不停送
  cl_sim_t r;
  r.run(30, {n_radio_home(78), n_radio_adapter(72)}, loaded(-1));
  EXPECT_EQ(r.p.held_count(), 0);
}

// ---------------------------------------------------------------------------------------------------------------
// §VR-LINKCAP-DUP-1214：影像在兩條上全複製時，單條的短暫抖動（往返尖峰、單秒送達率 87～89%）由另一條補上，不踢出算數
namespace {
  /// 12-14 08:31～08:37 的兩條：L1＝家用 Wi-Fi（session link）、L2＝轉接器熱點，同一顆無線電、兩條都送
  lc::link_in_t d_link(int slot, int id, int deliv, int rtt10, bool adapter) {
    lc::link_in_t l {slot, id, true, true, adapter, deliv, rtt10};
    l.shared_radio = true;
    return l;
  }

  struct dup_pair_t {
    bool adapter = true;  ///< L2 是不是轉接器（false＝兩條都是一般連線，看「合起來」規則本身，不靠轉接器例外）
    link_nature_t l1(int deliv = 99, int rtt10 = 20) const {
      return {d_link(0, 1, deliv, rtt10, false)};
    }
    link_nature_t l2(int deliv = 99, int rtt10 = 30) const {
      return {d_link(1, 2, deliv, rtt10, adapter)};
    }
  };
}  // namespace

// 照 log 的順序重播：08:32:13 L1 89%、08:32:56 L2 37.6 ms、08:34:03 L2 46.9 ms、08:35:03 L2 54.5 ms（兩拍）、
// 08:36:07 L2 87%／13.4 ms（兩拍）、08:37:15 L2 45.1 ms。另一條每次都是 97～100%、往返 2～4 ms
TEST(VrLinkCapDup, Replay1214SpikesNeverDropTheCap) {
  for (const bool adapter : {true, false}) {
    dup_pair_t d {adapter};
    cl_sim_t s;
    auto good = [&](double secs) {
      return s.run(secs, {d.l1(99, 20), d.l2(99, 30)}, loaded(-1));
    };
    EXPECT_EQ(good(20), kMax) << adapter;
    EXPECT_EQ(s.run(1, {d.l1(89, 15), d.l2(98, 41)}, loaded(-1)), kMax) << adapter;  // 08:32:13
    EXPECT_EQ(good(40), kMax) << adapter;
    EXPECT_EQ(s.run(0.5, {d.l1(100, 30), d.l2(100, 376)}, loaded(-1)), kMax) << adapter;  // 08:32:56
    EXPECT_EQ(good(60), kMax) << adapter;
    EXPECT_EQ(s.run(0.5, {d.l1(99, 33), d.l2(99, 469)}, loaded(-1)), kMax) << adapter;  // 08:34:03
    EXPECT_EQ(good(60), kMax) << adapter;
    EXPECT_EQ(s.run(1, {d.l1(99, 37), d.l2(100, 545)}, loaded(-1)), kMax) << adapter;  // 08:35:03
    EXPECT_EQ(good(60), kMax) << adapter;
    EXPECT_EQ(s.run(1, {d.l1(97, 20), d.l2(87, 134)}, loaded(-1)), kMax) << adapter;  // 08:36:07
    EXPECT_EQ(good(60), kMax) << adapter;
    EXPECT_EQ(s.run(0.5, {d.l1(99, 21), d.l2(100, 451)}, loaded(-1)), kMax) << adapter;  // 08:37:15
    EXPECT_EQ(good(10), kMax) << adapter;
    EXPECT_EQ(s.p.counted(), 2) << adapter;
    EXPECT_FALSE(s.has("no longer counts")) << adapter;
    EXPECT_TRUE(s.has("link 2 blip tolerated while L1 carries the same video")) << adapter;
    EXPECT_TRUE(s.has("link 1 blip tolerated while L2 carries the same video")) << adapter;
    EXPECT_EQ(s.p.held_count(), 0) << adapter;
    EXPECT_EQ(s.p.drops(), 0) << adapter;
  }
}

// 開場送達率還不知道（載入中）時，另一條往返正常也算撐得住（08:33:52 L1 39.2 ms、兩條 deliv=-）
TEST(VrLinkCapDup, SpikeAtStartWhileDeliveryUnknownIsTolerated) {
  dup_pair_t d {false};
  cl_sim_t s;
  EXPECT_EQ(s.run(1, {d.l1(-1, 35), d.l2(-1, 23)}, loaded(1000)), kMax);
  EXPECT_EQ(s.run(0.5, {d.l1(-1, 392), d.l2(-1, 23)}, loaded(1000)), kMax);
  EXPECT_EQ(s.p.counted(), 2);
}

// 兩條同時變差：沒有一條在撐 -> 立刻不算數、壓回 75
TEST(VrLinkCapDup, BothBadAtOnceDropsTheCap) {
  for (const bool adapter : {true, false}) {
    dup_pair_t d {adapter};
    cl_sim_t s;
    EXPECT_EQ(s.run(20, {d.l1(), d.l2()}, loaded(-1)), kMax);
    EXPECT_EQ(s.run(0.5, {d.l1(99, 450), d.l2(87, 30)}, loaded(-1)), 75000) << adapter;
    EXPECT_EQ(s.p.counted(), 0) << adapter;
    EXPECT_FALSE(s.p.multi()) << adapter;
    EXPECT_FALSE(s.has("blip tolerated")) << adapter;
  }
}

// 一條撐了一陣子、另一條才也出事：容忍中的那條也立刻不算數
TEST(VrLinkCapDup, ToleranceEndsWhenTheCarrierAlsoGoesBad) {
  dup_pair_t d {false};
  cl_sim_t s;
  EXPECT_EQ(s.run(20, {d.l1(), d.l2()}, loaded(-1)), kMax);
  EXPECT_EQ(s.run(1, {d.l1(), d.l2(99, 450)}, loaded(-1)), kMax);
  EXPECT_EQ(s.run(0.5, {d.l1(88, 20), d.l2(99, 450)}, loaded(-1)), 75000);
  EXPECT_EQ(s.p.counted(), 0);
  EXPECT_TRUE(s.has("link 2 no longer counts"));
  EXPECT_TRUE(s.has("blip went on for"));
}

// 尖峰持續超過 3 s：照舊不算數（之後要好滿 30 s）。一般連線 -> 只剩一條算數、單連線規則；L2 是轉接器時 L1 不算數不影響例外
TEST(VrLinkCapDup, SpikeLastingOver3sStillDegrades) {
  {
    dup_pair_t d {false};
    cl_sim_t s;
    EXPECT_EQ(s.run(20, {d.l1(), d.l2()}, loaded(-1)), kMax);
    EXPECT_EQ(s.run(3, {d.l1(), d.l2(99, 450)}, loaded(-1)), kMax);
    EXPECT_EQ(s.run(0.5, {d.l1(), d.l2(99, 450)}, loaded(-1)), 75000);
    EXPECT_EQ(s.p.counted(), 1);
    EXPECT_TRUE(s.has("link 2 no longer counts"));
    EXPECT_EQ(s.run(29, {d.l1(), d.l2()}, loaded(1000)), 75000);  // 要好滿 30 s 才再算數
    EXPECT_EQ(s.run(1.5, {d.l1(), d.l2()}, loaded(1000)), kMax);
  }
  {
    dup_pair_t d {true};
    cl_sim_t s;
    EXPECT_EQ(s.run(20, {d.l1(), d.l2()}, loaded(-1)), kMax);
    EXPECT_EQ(s.run(5, {d.l1(99, 450), d.l2()}, loaded(-1)), kMax);  // L1 不算數，轉接器那條撐著
    EXPECT_EQ(s.p.counted(), 1);
  }
}

// 很差（送達率 < 80% 或往返多出 ≥ 100 ms）不是抖動：不容忍（08:36:46 L1 78%／171.7 ms）
TEST(VrLinkCapDup, PoorIsNotABlip) {
  dup_pair_t d {false};
  cl_sim_t s;
  EXPECT_EQ(s.run(20, {d.l1(), d.l2()}, loaded(-1)), kMax);
  EXPECT_EQ(s.run(0.5, {d.l1(78, 1717), d.l2(96, 21)}, loaded(-1)), 75000);
  EXPECT_EQ(s.p.counted(), 1);
  cl_sim_t r;
  EXPECT_EQ(r.run(20, {d.l1(), d.l2()}, loaded(-1)), kMax);
  EXPECT_EQ(r.run(0.5, {d.l1(100, 1300), d.l2()}, loaded(-1)), 75000);  // 送達率 100% 也一樣
}

// 從沒好過的連線（一開場就 85%）沒有寬限：J1 的差 Wi-Fi 不可以靠寬限混進算數
TEST(VrLinkCapDup, LinkNeverGoodGetsNoGrace) {
  sim_t s;
  auto meh = wifi_good(1, 2);
  meh.deliv_pct = 85;
  EXPECT_EQ(s.run(10, {wired(0, 1), meh}, loaded(1000)), 75000);
  EXPECT_EQ(s.p.counted(), 1);
}

// 同一顆無線電退回只走一條（radio_single）：轉接器那條待命，例外不成立、照單連線規則（從 75 開始一級一級放寬）；
// 回到兩條都送就恢復
TEST(VrLinkCapDup, RadioFallbackToOneLinkUsesSingleLinkRules) {
  sim_t s;
  auto home = d_link(0, 1, 99, 20, false);
  auto adapter = d_link(1, 2, -1, 30, true);
  adapter.sending = false;  // 退回只走一條：轉接器那條待命
  auto in = loaded(-1);
  in.radio_single = true;
  EXPECT_EQ(s.run(10, {home, adapter}, in), 75000);
  EXPECT_FALSE(s.p.multi());
  EXPECT_EQ(s.run(21, {home, adapter}, in), 100000);
  // 只走轉接器那條也一樣
  auto home_sb = home;
  home_sb.sending = false;
  home_sb.deliv_pct = -1;
  auto adapter_on = d_link(1, 2, 99, 30, true);
  sim_t r;
  EXPECT_EQ(r.run(10, {home_sb, adapter_on}, in), 75000);
  EXPECT_EQ(r.p.counted(), 1);
  // 只走一條時另一條待命，沒有人在撐：單條的往返尖峰照樣立刻不算數
  auto spike = adapter_on;
  spike.rtt_ms10 = 450;
  EXPECT_EQ(r.run(0.5, {home_sb, spike}, in), 75000);
  EXPECT_EQ(r.p.counted(), 0);
  EXPECT_FALSE(r.has("blip tolerated"));
  // 回到兩條都送
  in.radio_single = false;
  EXPECT_EQ(s.run(0.5, {home, d_link(1, 2, 99, 30, true)}, in), kMax);
  EXPECT_TRUE(s.p.multi());
}

// 一條被停送、另一條尖峰：沒有人在撐，不容忍；停送的保護照舊立刻恢復雙送
TEST(VrLinkCapDup, SpikeOnTheOnlyCarrierWhileTheOtherIsHeld) {
  dup_pair_t d {false};
  cl_sim_t s;
  s.run(11, {d.l1(), d.l2(65, 30)}, loaded(-1));
  ASSERT_TRUE(s.p.held(1));
  EXPECT_EQ(s.cap, 75000);
  s.run(0.5, {d.l1(99, 450), d.l2(65, 30)}, loaded(-1));
  EXPECT_FALSE(s.p.held(1));
  EXPECT_TRUE(s.changes.back().immediate);
  EXPECT_FALSE(s.has("blip tolerated"));
  EXPECT_EQ(s.cap, 75000);
}
