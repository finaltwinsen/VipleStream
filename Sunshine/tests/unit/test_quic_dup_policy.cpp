/**
 * @file tests/unit/test_quic_dup_policy.cpp
 * @brief §Q-DUP：複製集篩選、逐路徑上限與過期、真的丟的判斷、delivered 口徑。
 */
#include "../tests_common.h"

#include <src/quic_dup_policy.h>

namespace {
  quic_dup_policy::path_t path_at(int index, bool verified = true) {
    quic_dup_policy::path_t p;
    p.index = index;
    p.id = 100 + (std::uint64_t) index;
    p.verified = verified;
    p.cwin = 200000;
    return p;
  }
}  // namespace

TEST(QuicDupPolicyTest, EligibleNeedsVerifiedNotDemotedNotBackupAndCwin) {
  EXPECT_TRUE(quic_dup_policy::eligible(path_at(1)));
  EXPECT_TRUE(quic_dup_policy::eligible(path_at(0, false)));  // 握手路徑不看驗證

  auto unverified = path_at(1, false);
  EXPECT_FALSE(quic_dup_policy::eligible(unverified));

  auto demoted = path_at(1);
  demoted.demoted = true;
  EXPECT_FALSE(quic_dup_policy::eligible(demoted));

  auto backup = path_at(1);
  backup.backup = true;
  EXPECT_FALSE(quic_dup_policy::eligible(backup));

  auto cold = path_at(1);
  cold.cwin = 0;
  EXPECT_FALSE(quic_dup_policy::eligible(cold));
}

TEST(QuicDupPolicyTest, CollectsOnlyEligibleIndices) {
  auto demoted_last = path_at(2);
  demoted_last.demoted = true;
  auto backup_mid = path_at(1);
  backup_mid.backup = true;
  const quic_dup_policy::path_t paths[] = {path_at(0, false), backup_mid, path_at(3), demoted_last};
  const auto got = quic_dup_policy::eligible_indices(paths);
  ASSERT_EQ(got.size(), 2u);
  EXPECT_EQ(got[0], 0);
  EXPECT_EQ(got[1], 3);
  EXPECT_TRUE(quic_dup_policy::eligible_indices({}).empty());
}

TEST(QuicDupPolicyTest, CapIsTimeBasedWithAFloor) {
  EXPECT_EQ(quic_dup_policy::cap_for_rate(0), 240);
  EXPECT_EQ(quic_dup_policy::cap_for_rate(480), 240);        // 480/s 的 150ms 只有 72，取下限
  EXPECT_EQ(quic_dup_policy::cap_for_rate(5280), 792);       // 5280/s（40 Mbps 加補償）→ 150ms 份
  EXPECT_EQ(quic_dup_policy::cap_for_rate(-100), 240);       // 不產出時取下限，不變成負的
  EXPECT_TRUE(quic_dup_policy::accept_at_depth(791, 792));
  EXPECT_FALSE(quic_dup_policy::accept_at_depth(792, 792));
}

TEST(QuicDupPolicyTest, ExpirySkipsKeyFramesAndUnknownAges) {
  const std::uint64_t enqueued = 10'000'000;
  EXPECT_FALSE(quic_dup_policy::expired(enqueued + quic_dup_policy::EXPIRE_US, enqueued, false));
  EXPECT_TRUE(quic_dup_policy::expired(enqueued + quic_dup_policy::EXPIRE_US + 1, enqueued, false));
  EXPECT_FALSE(quic_dup_policy::expired(enqueued + 10 * quic_dup_policy::EXPIRE_US, enqueued, true));   // 完整畫面豁免
  EXPECT_FALSE(quic_dup_policy::expired(enqueued + 10 * quic_dup_policy::EXPIRE_US, 0, false));          // 不知道時刻不丟
  EXPECT_FALSE(quic_dup_policy::expired(enqueued - 1, enqueued, false));                                  // 時鐘倒退不丟
}

TEST(QuicDupPolicyTest, OnlyAllPathsMissingCountsAsDropped) {
  EXPECT_TRUE(quic_dup_policy::all_dropped(2, 0));
  EXPECT_TRUE(quic_dup_policy::all_dropped(1, 0));
  EXPECT_FALSE(quic_dup_policy::all_dropped(2, 1));   // 一條排進去就算送達
  EXPECT_FALSE(quic_dup_policy::all_dropped(0, 0));   // 沒有合格路徑時不由這裡判（走既有備援路）
}

TEST(QuicDupPolicyTest, StaleJudgementLooksAtTheFreestPath) {
  const std::int64_t depths[] = {900, 12, 400};
  EXPECT_EQ(quic_dup_policy::min_depth(depths, 3), 12);
  EXPECT_EQ(quic_dup_policy::min_depth(depths, 0), 0);
  const std::int64_t one[] = {0};
  EXPECT_EQ(quic_dup_policy::min_depth(one, 1), 0);
}

// 送達量：兩條同時送時不加倍；主力那條斷掉之後，另一條的速率要馬上接上，不能等它的累計值追過去
TEST(QuicDupPolicyTest, DeliveredFollowsTheBestPathPerStep) {
  quic_dup_policy::delivered_total_t d;
  std::uint64_t now = 1000000;
  EXPECT_EQ(d.update({{0, 5000000}}, now), 0u);  // 第一次只記起點
  now += 100000;
  EXPECT_EQ(d.update({{0, 5010000}, {7, 300}}, now), 10000u);  // 新路徑這一段不算
  now += 100000;
  EXPECT_EQ(d.update({{0, 5020000}, {7, 9300}}, now), 20000u);  // 取大者，不相加
  EXPECT_EQ(d.update({{0, 5025000}, {7, 14300}}, now + 50000), 20000u);  // 還不到一段
  now += 100000;
  EXPECT_EQ(d.update({{0, 5020000}, {7, 19300}}, now), 30000u);  // 0 號停了，7 號接上
  now += 100000;
  EXPECT_EQ(d.update({{7, 29300}}, now), 40000u);  // 0 號被刪
}

// 完整畫面不可以在每條路徑都被一般上限截斷；最通暢那條不比單一路徑緊
TEST(QuicDupPolicyTest, PathCap) {
  using quic_dup_policy::path_cap;
  EXPECT_EQ(path_cap(240, 300, false, false), 240);
  EXPECT_EQ(path_cap(240, 300, true, false), 300);
  EXPECT_EQ(path_cap(400, 300, true, false), 400);
  EXPECT_GE(path_cap(240, 240, false, true), 1500);
}

// 開場只放寬最通暢的那條；自動碼率看最通暢那條的排隊時間
TEST(QuicDupPolicyTest, OpeningCapAndLeastQueueing) {
  using namespace quic_dup_policy;
  EXPECT_EQ(path_cap(240, 240, true, false, true), 960);
  EXPECT_EQ(path_cap(240, 240, false, false, true), 240);
  EXPECT_EQ(path_cap(240, 240, true, false), 240);
  const std::vector<std::pair<std::uint64_t, std::uint64_t>> paths {{155000, 55000}, {2000, 1000}};
  EXPECT_EQ(least_queueing_us(paths), 1000);
  const std::vector<std::pair<std::uint64_t, std::uint64_t>> only_slow {{90000, 100000}};
  EXPECT_EQ(least_queueing_us(only_slow), 0);
  EXPECT_EQ(least_queueing_us({}), -1);
}

namespace {
  quic_dup_policy::sample_t dup_sample(std::uint64_t id, std::int64_t queueing_us,
                                       std::uint64_t smoothed_rtt_us = 20000, std::uint64_t progress = 0,
                                       std::uint64_t rtt_min_us = 0, std::uint64_t bytes_in_transit = 0,
                                       bool standby = false) {
    quic_dup_policy::sample_t s;
    s.id = id;
    s.queueing_us = queueing_us;
    s.smoothed_rtt_us = smoothed_rtt_us;
    s.rtt_min_us = rtt_min_us;
    s.bytes_in_transit = bytes_in_transit;
    s.progress_bytes = progress;
    s.standby = standby;  // §CELL-BIND
    return s;
  }

  /// 100ms 一步的驅動器：setup 給每一步的樣本，收集狀態改變的時刻與內容。
  struct dup_rig_t {
    quic_dup_policy::light_mode_t machine;
    std::uint64_t now = 100000000;
    std::uint64_t opened = 90000000;  // 開場已過（除非個別測試改）
    std::uint64_t dropped = 0;

    quic_dup_policy::transition_t step(const std::vector<quic_dup_policy::sample_t> &samples, std::uint64_t *at = nullptr) {
      if (at != nullptr) {
        *at = now;
      }
      auto tr = machine.update(now, samples, dropped, opened);
      now += 100000;
      return tr;
    }
    /// 連續跑 seconds 秒（每步樣本由 make 給當下時刻），回傳有改變的步（時刻，內容）
    template <typename Make>
    std::vector<std::pair<std::uint64_t, quic_dup_policy::transition_t>> run(std::uint64_t seconds, Make &&make) {
      std::vector<std::pair<std::uint64_t, quic_dup_policy::transition_t>> changed;
      const std::uint64_t steps = seconds * 10;
      for (std::uint64_t i = 0; i < steps; ++i) {
        std::uint64_t at = 0;
        auto tr = step(make(now), &at);
        if (tr.changed) {
          changed.emplace_back(at, tr);
        }
      }
      return changed;
    }
  };
}  // namespace

// 兩條一起塞（最小排隊時間也超過門檻）持續約 1 秒 → 進 LIGHT，主載是最不塞的那條
TEST(QuicDupLightTest, BothCongestedEntersLightAfterOneSecond) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto changed = rig.run(2, [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 40000, 60000, at), dup_sample(101, 40000, 61000, at)};
  });
  ASSERT_EQ(changed.size(), 1u);
  EXPECT_EQ(changed[0].first, 100000000 + LIGHT_SUSTAINED_US);
  EXPECT_EQ(changed[0].second.to, mode_e::light);
  EXPECT_EQ(changed[0].second.reason, reason_e::queueing);
  EXPECT_EQ(changed[0].second.least_queueing_us, 40000);
  EXPECT_EQ(changed[0].second.primary_queueing_us, 40000);
  EXPECT_EQ(changed[0].second.primary_id, 100u);  // 排隊相同時取 RTT 較低的
  EXPECT_TRUE(rig.machine.in_light());
}

// 只有一條跟得上、另一條持續落後 → 3 秒後進 LIGHT，主載是跟得上的那條；落後不到 3 秒不算
TEST(QuicDupLightTest, LaggingCopiesEnterLight) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto late = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 70000, 127000, at, 57000), dup_sample(101, 2000, 7000, at, 5000)};
  };
  const auto fine = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 5000, 62000, at, 57000), dup_sample(101, 2000, 7000, at, 5000)};
  };
  EXPECT_TRUE(rig.run(2, late).empty());
  EXPECT_TRUE(rig.run(1, fine).empty());
  const std::uint64_t start = rig.now;
  const auto changed = rig.run(5, late);
  ASSERT_EQ(changed.size(), 1u);
  EXPECT_EQ(changed[0].first, start + LIGHT_LAGGING_US);
  EXPECT_EQ(changed[0].second.reason, reason_e::copies_late);
  EXPECT_EQ(changed[0].second.primary_id, 101u);
}

// 還有兩條跟得上：互相補得了，落後的第三條不影響
TEST(QuicDupLightTest, TwoOnTimePathsStayFull) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto changed = rig.run(8, [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 90000, 120000, at), dup_sample(101, 0, 20000, at), dup_sample(102, 0, 20000, at)};
  });
  EXPECT_TRUE(changed.empty());
}

// 進 LIGHT 後快的那條停住：照舊立刻換到另一條並回 FULL
TEST(QuicDupLightTest, LaggingLightStillRescues) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  ASSERT_EQ(rig.run(4, [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 70000, 127000, at, 57000), dup_sample(101, 2000, 7000, at, 5000)};
  }).size(), 1u);
  const std::uint64_t frozen = rig.now;
  const auto changed = rig.run(1, [&](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 3000, 60000, at, 57000), dup_sample(101, 2000, 7000, frozen, 5000, 50000)};
  });
  ASSERT_EQ(changed.size(), 1u);
  EXPECT_EQ(changed[0].second.reason, reason_e::primary_stalled);
  EXPECT_EQ(changed[0].second.primary_id, 100u);
  EXPECT_LE(changed[0].first - frozen, PRIMARY_STALL_MIN_US + 200000);
}

// 試探加量時主載通暢、但加量的那條又落後：停掉並加倍等待，不回 FULL
TEST(QuicDupLightTest, RampStopsWhenCopiesLagAgain) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto late = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 70000, 127000, at, 57000), dup_sample(101, 2000, 7000, at, 5000)};
  };
  const auto drained = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 3000, 60000, at, 57000), dup_sample(101, 2000, 7000, at, 5000)};
  };
  ASSERT_EQ(rig.run(4, late).size(), 1u);
  for (int i = 0; i < 200 && rig.machine.ramp_quarters() < 2; ++i) {
    rig.step(drained(rig.now));
  }
  ASSERT_EQ(rig.machine.ramp_quarters(), 2u);
  const auto tr = rig.step(late(rig.now));
  EXPECT_FALSE(tr.changed);
  EXPECT_EQ(tr.ramp_stopped_at, 2u);
  EXPECT_TRUE(rig.machine.in_light());
  EXPECT_EQ(rig.machine.probe_wait_us(), LIGHT_PROBE_MIN_US * 2);
}

// 開場 OPENING_US 內不判斷：即使兩條一起塞，也要等開場結束後重新累積滿 1 秒才進 LIGHT
TEST(QuicDupLightTest, OpeningPeriodDoesNotEnterLight) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  rig.opened = rig.now;
  const auto changed = rig.run(4, [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 40000, 20000, at), dup_sample(101, 40000, 20000, at)};
  });
  ASSERT_EQ(changed.size(), 1u);
  EXPECT_EQ(changed[0].first, rig.opened + OPENING_US + LIGHT_SUSTAINED_US);
  EXPECT_EQ(changed[0].second.reason, reason_e::queueing);
}

// 排隊時間不高、但短時間內 allDropped 反覆增加 → 進 LIGHT；視窗外的累計不算
TEST(QuicDupLightTest, AllDroppedBurstEntersLight) {
  using namespace quic_dup_policy;
  {
    light_mode_t m;
    const std::vector<sample_t> flat {dup_sample(100, 0), dup_sample(101, 0)};
    EXPECT_FALSE(m.update(100000000, flat, 100, 90000000).changed);
    EXPECT_FALSE(m.update(100500000, flat, 110, 90000000).changed);  // 窗內 +10，未達下限
    const auto tr = m.update(100600000, flat, 116, 90000000);        // 窗內 +16
    ASSERT_TRUE(tr.changed);
    EXPECT_EQ(tr.to, mode_e::light);
    EXPECT_EQ(tr.reason, reason_e::all_dropped);
  }
  {
    light_mode_t m;
    const std::vector<sample_t> flat {dup_sample(100, 0), dup_sample(101, 0)};
    EXPECT_FALSE(m.update(100000000, flat, 0, 90000000).changed);
    EXPECT_FALSE(m.update(101000000, flat, 10, 90000000).changed);
    EXPECT_FALSE(m.update(102000000, flat, 10, 90000000).changed);  // 視窗到期，基準重置
    EXPECT_FALSE(m.update(102500000, flat, 20, 90000000).changed);  // 新視窗內 +10
    const auto tr = m.update(102600000, flat, 26, 90000000);        // 新視窗內 +16
    ASSERT_TRUE(tr.changed);
    EXPECT_EQ(tr.reason, reason_e::all_dropped);
  }
}

// 通暢後試回 FULL；很快又塞 → 下次等待加倍；FULL 活滿 30 秒 → 等待重置回下限
TEST(QuicDupLightTest, RecoveryProbeAndDoubling) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto congested = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 40000, 20000, at), dup_sample(101, 40000, 20000, at)};
  };
  const auto calm = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 1000, 20000, at), dup_sample(101, 1000, 20000, at)};
  };

  const auto entered = rig.run(2, congested);
  ASSERT_EQ(entered.size(), 1u);
  const std::uint64_t light_at = entered[0].first;
  EXPECT_EQ(entered[0].second.probe_wait_us, LIGHT_PROBE_MIN_US);

  // 通暢（主載排隊低）但未待滿 10 秒不回去；待滿才開始加量，加量每級都過才回 FULL
  const auto probed = rig.run(12, calm);
  ASSERT_EQ(probed.size(), 1u);
  EXPECT_EQ(probed[0].first, light_at + LIGHT_PROBE_MIN_US + LIGHT_RAMP_STEPS * LIGHT_RAMP_STEP_US);
  EXPECT_EQ(probed[0].second.to, mode_e::full);
  EXPECT_EQ(probed[0].second.reason, reason_e::probe_calm);

  // 試回去後立刻 allDropped 爆量 → 很快又進 LIGHT，這段等待加倍成 20 秒
  rig.dropped += LIGHT_ALL_DROPPED_MIN;
  std::uint64_t reentered_at = 0;
  const auto tr = rig.step(calm(rig.now), &reentered_at);
  ASSERT_TRUE(tr.changed);
  EXPECT_EQ(tr.to, mode_e::light);
  EXPECT_EQ(tr.reason, reason_e::all_dropped);
  EXPECT_EQ(tr.probe_wait_us, LIGHT_PROBE_MIN_US * 2);

  // 這段 LIGHT 待滿 20 秒才再試（中途通暢也不提前回去）
  const auto probed2 = rig.run(22, calm);
  ASSERT_EQ(probed2.size(), 1u);
  EXPECT_EQ(probed2[0].first, reentered_at + LIGHT_PROBE_MIN_US * 2 + LIGHT_RAMP_STEPS * LIGHT_RAMP_STEP_US);
  EXPECT_EQ(probed2[0].second.reason, reason_e::probe_calm);

  // FULL 活滿 30 秒，等待重置回下限；之後再塞進 LIGHT 也是下限，不加倍
  const auto quiet = rig.run(31, calm);
  EXPECT_TRUE(quiet.empty());
  EXPECT_EQ(rig.machine.probe_wait_us(), LIGHT_PROBE_MIN_US);
  const auto entered2 = rig.run(2, congested);
  ASSERT_EQ(entered2.size(), 1u);
  EXPECT_EQ(entered2[0].second.probe_wait_us, LIGHT_PROBE_MIN_US);
}

// 試回去後很快又塞就加倍、上限 2 分鐘：連續試失敗五次，等待走 10→20→40→80→120→120 秒
TEST(QuicDupLightTest, ProbeWaitDoublesAndCaps) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto congested = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 40000, 20000, at), dup_sample(101, 40000, 20000, at)};
  };
  const auto calm = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 1000, 20000, at), dup_sample(101, 1000, 20000, at)};
  };
  ASSERT_EQ(rig.run(2, congested).size(), 1u);  // 進 LIGHT，等待 10 秒

  std::uint64_t expected_wait = LIGHT_PROBE_MIN_US;
  for (int cycle = 0; cycle < 5; ++cycle) {
    const auto probed = rig.run(expected_wait / 1000000 + 3, calm);
    ASSERT_EQ(probed.size(), 1u) << "cycle=" << cycle;
    EXPECT_EQ(probed[0].second.reason, reason_e::probe_calm);
    rig.dropped += LIGHT_ALL_DROPPED_MIN + 100;  // 試回去立刻爆量：allDropped 條件（排隊時間低）
    const auto tr = rig.step(calm(rig.now));
    ASSERT_TRUE(tr.changed) << "cycle=" << cycle;
    EXPECT_EQ(tr.to, mode_e::light);
    expected_wait = std::min(LIGHT_PROBE_MAX_US, expected_wait * 2);
    EXPECT_EQ(tr.probe_wait_us, expected_wait) << "cycle=" << cycle;
  }
}

// 主載移出複製集（還有別條）→ 馬上回 FULL 救援一段（期間不因塞車再進 LIGHT），並換主載到存活路徑
TEST(QuicDupLightTest, PrimaryGoneRescuesToFull) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto before = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 30000, 20000, at), dup_sample(9, 40000, 20000, at)};
  };
  const auto entered = rig.run(2, before);
  ASSERT_EQ(entered.size(), 1u);
  ASSERT_EQ(rig.machine.primary_id(), 7u);

  const auto after = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(9, 40000, 20000, at), dup_sample(11, 45000, 20000, at)};
  };
  std::uint64_t rescued_at = 0;
  const auto tr = rig.step(after(rig.now), &rescued_at);
  ASSERT_TRUE(tr.changed);
  EXPECT_EQ(tr.to, mode_e::full);
  EXPECT_EQ(tr.reason, reason_e::primary_gone);
  EXPECT_EQ(tr.primary_id, 9u);  // 馬上換到存活路徑中最不塞的那條

  // 救援的 5 秒內兩條一起塞也不進 LIGHT；結束後重新累積 1 秒才進
  const auto held = rig.run(4, after);
  EXPECT_TRUE(held.empty());
  const auto reentered = rig.run(3, after);
  ASSERT_EQ(reentered.size(), 1u);
  EXPECT_EQ(reentered[0].first, rescued_at + LIGHT_RESCUE_FULL_US + LIGHT_SUSTAINED_US);
  EXPECT_EQ(reentered[0].second.reason, reason_e::queueing);
}

// 只剩主載一條合格路徑時回 FULL，但不是救援（影像沒中斷）：不設救援等待，路徑回來後接著 LIGHT
TEST(QuicDupLightTest, OnlyPrimaryLeftReturnsToFullWithoutRescue) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto both = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 30000, 20000, at), dup_sample(9, 40000, 20000, at)};
  };
  ASSERT_EQ(rig.run(2, both).size(), 1u);
  ASSERT_EQ(rig.machine.primary_id(), 7u);

  const auto tr = rig.step({dup_sample(7, 30000, 20000, rig.now)});
  ASSERT_TRUE(tr.changed);
  EXPECT_EQ(tr.to, mode_e::full);
  EXPECT_EQ(tr.reason, reason_e::too_few_paths);
  EXPECT_EQ(tr.primary_id, 7u);

  const auto reentered = rig.run(2, both);
  ASSERT_EQ(reentered.size(), 1u);
  EXPECT_EQ(reentered[0].second.reason, reason_e::rejoined);
}

// 主載明顯停住（有資料在途中、送達量凍結、別條持續進步）→ 回 FULL 並換主載。
// smoothed_rtt 20ms 時停住門檻取下限 300ms（max(300ms, 2×RTT)）：凍結後第 3 步（停滿 300ms）救援。
TEST(QuicDupLightTest, PrimaryStalledRescuesToFull) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto live = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 30000, 20000, at, 0, 4096), dup_sample(9, 40000, 20000, at, 0, 4096)};
  };
  ASSERT_EQ(rig.run(2, live).size(), 1u);
  ASSERT_EQ(rig.machine.primary_id(), 7u);

  const std::uint64_t frozen = rig.now - 100000;  // 主載 7 的送達量停在上一步的值；9 繼續增加
  std::uint64_t changed_at = 0;
  int steps = 0;
  for (; steps < 40; ++steps) {
    const std::vector<sample_t> samples {dup_sample(7, 1000, 20000, frozen, 0, 4096),
                                         dup_sample(9, 2000, 20000, rig.now, 0, 4096)};
    auto tr = rig.step(samples, &changed_at);
    if (tr.changed) {
      EXPECT_EQ(tr.reason, reason_e::primary_stalled);
      EXPECT_EQ(tr.primary_id, 9u);
      break;
    }
  }
  EXPECT_EQ(steps, 2);  // 前 2 步（100/200ms）還不換，第 3 步（停滿 300ms）救援
  EXPECT_EQ(rig.machine.mode(), mode_e::full);
}

// 主載遲滯：駐留時間內不換人（即使候選明顯更好）、只好一點點不換人；兩者都過了才換
TEST(QuicDupLightTest, PrimaryHysteresis) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto established = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 20000, 30000, at), dup_sample(9, 40000, 30000, at)};
  };
  const auto candidate_better = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 20000, 30000, at), dup_sample(9, 0, 30000, at)};
  };
  EXPECT_TRUE(rig.run(1, established).empty());
  ASSERT_EQ(rig.machine.primary_id(), 7u);

  // 駐留時間（5 秒）內：候選好得多也不換
  EXPECT_TRUE(rig.run(4, candidate_better).empty());
  EXPECT_EQ(rig.machine.primary_id(), 7u);
  // 駐留時間到：換到候選
  EXPECT_TRUE(rig.run(1, candidate_better).empty());
  EXPECT_EQ(rig.machine.primary_id(), 9u);

  // 只好一點點（1ms，RTT 相同）且駐留時間已過：不換人
  const auto marginal = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 19000, 30000, at), dup_sample(9, 20000, 30000, at)};
  };
  EXPECT_TRUE(rig.run(6, marginal).empty());
  EXPECT_EQ(rig.machine.primary_id(), 9u);
}

// 逐路徑門檻：max(25ms, rtt_min 的 25%)、上限 60ms（RTT 190ms 的遠端線路抖動不當塞車）
TEST(QuicDupLightTest, QueueingThresholdScalesWithRttMin) {
  using namespace quic_dup_policy;
  EXPECT_EQ(queueing_threshold_us(0), LIGHT_QUEUEING_US);
  EXPECT_EQ(queueing_threshold_us(80000), 25000);    // 四分之一 20ms，未達下限
  EXPECT_EQ(queueing_threshold_us(100000), 25000);   // 四分之一剛好 25ms
  EXPECT_EQ(queueing_threshold_us(190000), 47500);   // 遠端線路：47.5ms
  EXPECT_EQ(queueing_threshold_us(200000), 50000);
  EXPECT_EQ(queueing_threshold_us(240000), 60000);   // 剛好上限
  EXPECT_EQ(queueing_threshold_us(400000), 60000);   // 上限封頂
  EXPECT_EQ(queueing_threshold_us(10000000), 60000);
}

// 兩條排隊都 40ms、但 rtt_min 190ms（自己門檻 47.5ms）→ 只是抖動，不進 LIGHT
TEST(QuicDupLightTest, HighRttJitterDoesNotEnterLight) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto jitter = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 40000, 230000, at, 190000, 4096),
                                 dup_sample(101, 40000, 230000, at, 190000, 4096)};
  };
  EXPECT_TRUE(rig.run(3, jitter).empty());
  EXPECT_EQ(rig.machine.mode(), mode_e::full);
}

// 逐路徑比較：每條都超過自己的門檻才算一起塞；有一條沒超過（40ms 對 47.5ms 門檻）就不進
TEST(QuicDupLightTest, PerPathThresholdsMustAllExceed) {
  using namespace quic_dup_policy;
  {
    dup_rig_t rig;
    const auto both_over = [](std::uint64_t at) {
      return std::vector<sample_t>{dup_sample(100, 30000, 20000, at, 0, 4096),
                                   dup_sample(101, 50000, 230000, at, 190000, 4096)};
    };
    const auto changed = rig.run(2, both_over);
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_EQ(changed[0].first, 100000000 + LIGHT_SUSTAINED_US);
    EXPECT_EQ(changed[0].second.reason, reason_e::queueing);
    EXPECT_EQ(changed[0].second.least_queueing_us, 30000);  // log 仍印實際最小排隊時間
    EXPECT_EQ(changed[0].second.primary_id, 100u);
  }
  {
    dup_rig_t rig;
    const auto one_under = [](std::uint64_t at) {
      return std::vector<sample_t>{dup_sample(100, 30000, 20000, at, 0, 4096),
                                   dup_sample(101, 40000, 230000, at, 190000, 4096)};
    };
    EXPECT_TRUE(rig.run(3, one_under).empty());
    EXPECT_EQ(rig.machine.mode(), mode_e::full);
  }
}

// 通暢判定也用主載自己的門檻：主載排隊 40ms（>25ms 但 <47.5ms）在 rtt_min 190ms 時算通暢，照常試回 FULL
TEST(QuicDupLightTest, CalmUsesPrimaryOwnThreshold) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto congested = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 90000, 230000, at, 190000, 4096),
                                 dup_sample(101, 90000, 230000, at, 190000, 4096)};
  };
  const auto entered = rig.run(2, congested);
  ASSERT_EQ(entered.size(), 1u);
  const std::uint64_t light_at = entered[0].first;
  const auto jittery_calm = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 40000, 230000, at, 190000, 4096),
                                 dup_sample(101, 40000, 230000, at, 190000, 4096)};
  };
  const auto probed = rig.run(12, jittery_calm);
  ASSERT_EQ(probed.size(), 1u);
  EXPECT_EQ(probed[0].first, light_at + LIGHT_PROBE_MIN_US + LIGHT_RAMP_STEPS * LIGHT_RAMP_STEP_US);
  EXPECT_EQ(probed[0].second.reason, reason_e::probe_calm);
}

// 停住門檻跟 smoothed_rtt 連動：max(300ms, RTT×2)、上限 700ms
TEST(QuicDupLightTest, PrimaryStallLimitScalesWithRtt) {
  using namespace quic_dup_policy;
  EXPECT_EQ(primary_stall_us(0), PRIMARY_STALL_MIN_US);
  EXPECT_EQ(primary_stall_us(20000), 300000);    // 2×20ms 未達下限
  EXPECT_EQ(primary_stall_us(150000), 300000);   // 剛好下限
  EXPECT_EQ(primary_stall_us(190000), 380000);   // 遠端線路 380ms
  EXPECT_EQ(primary_stall_us(350000), PRIMARY_STALL_MAX_US);
  EXPECT_EQ(primary_stall_us(5000000), PRIMARY_STALL_MAX_US);
}

// 沒有資料在途中時停住計時要重來：先凍結 200ms、再閒置 2 秒、再凍結——救援要等閒置結束後重新滿 300ms，
// 不是把閒置前的 200ms 累積進去（靜止畫面沒聲音時不可誤判）。
TEST(QuicDupLightTest, PrimaryStallTimerRestartsWhenIdle) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto live = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 30000, 20000, at, 0, 4096), dup_sample(9, 40000, 20000, at, 0, 4096)};
  };
  ASSERT_EQ(rig.run(2, live).size(), 1u);
  ASSERT_EQ(rig.machine.primary_id(), 7u);
  const std::uint64_t frozen = rig.now - 100000;

  const auto frozen_in_transit = [frozen](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 1000, 20000, frozen, 0, 4096),
                                 dup_sample(9, 2000, 20000, at, 0, 4096)};
  };
  for (int i = 0; i < 2; ++i) {                        // 凍結 200ms（未滿 300ms）
    EXPECT_FALSE(rig.step(frozen_in_transit(rig.now)).changed);
  }
  const auto idle = [frozen](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 1000, 20000, frozen, 0, 0),
                                 dup_sample(9, 2000, 20000, at, 0, 4096)};
  };
  EXPECT_TRUE(rig.run(2, idle).empty());  // 閒置 2 秒：計時一直重來，不救援
  EXPECT_TRUE(rig.machine.in_light());

  int steps = 0;
  for (; steps < 40; ++steps) {
    const auto tr = rig.step(frozen_in_transit(rig.now));
    if (tr.changed) {
      EXPECT_EQ(tr.reason, reason_e::primary_stalled);
      EXPECT_EQ(tr.primary_id, 9u);
      break;
    }
  }
  EXPECT_EQ(steps, 2);  // 閒置結束後重新累積：第 3 步（300ms）才救援，不算閒置前的 200ms
}

// 別的路徑也凍結（有資料在途中又沒進步）時不算停住；等它一進步，同一拍就救援
TEST(QuicDupLightTest, PrimaryStallWaitsForOtherPathProgress) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto live = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 30000, 20000, at, 0, 4096), dup_sample(9, 40000, 20000, at, 0, 4096)};
  };
  ASSERT_EQ(rig.run(2, live).size(), 1u);
  ASSERT_EQ(rig.machine.primary_id(), 7u);
  const std::uint64_t frozen = rig.now - 100000;

  const auto both_frozen = [frozen](std::uint64_t) {
    return std::vector<sample_t>{dup_sample(7, 1000, 20000, frozen, 0, 4096),
                                 dup_sample(9, 2000, 20000, frozen, 0, 4096)};
  };
  EXPECT_TRUE(rig.run(1, both_frozen).empty());  // 停住超過 300ms，但別條也沒進步：不救援
  EXPECT_TRUE(rig.machine.in_light());

  const std::vector<sample_t> rescued {dup_sample(7, 1000, 20000, frozen, 0, 4096),
                                       dup_sample(9, 2000, 20000, frozen + 12345, 0, 4096)};
  const auto tr = rig.step(rescued);
  ASSERT_TRUE(tr.changed);
  EXPECT_EQ(tr.reason, reason_e::primary_stalled);
  EXPECT_EQ(tr.primary_id, 9u);
}

// 別的路徑凍結但沒有資料在途中（閒置）也算活著：主載停滿門檻就救援，不用等它進步
TEST(QuicDupLightTest, PrimaryStallRescuesWhenOtherIsIdle) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto live = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 30000, 20000, at, 0, 4096), dup_sample(9, 40000, 20000, at, 0, 4096)};
  };
  ASSERT_EQ(rig.run(2, live).size(), 1u);
  ASSERT_EQ(rig.machine.primary_id(), 7u);
  const std::uint64_t frozen = rig.now - 100000;

  int steps = 0;
  for (; steps < 40; ++steps) {
    const std::vector<sample_t> samples {dup_sample(7, 1000, 20000, frozen, 0, 4096),
                                         dup_sample(9, 2000, 20000, frozen, 0, 0)};
    const auto tr = rig.step(samples);
    if (tr.changed) {
      EXPECT_EQ(tr.reason, reason_e::primary_stalled);
      EXPECT_EQ(tr.primary_id, 9u);
      break;
    }
  }
  EXPECT_EQ(steps, 2);
}

// 高 RTT 主載停住等更久：smoothed 190ms → 門檻 380ms，凍結後第 4 步（400ms）救援
TEST(QuicDupLightTest, HighRttPrimaryStallWaitsLonger) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto live = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 90000, 190000, at, 190000, 4096),
                                 dup_sample(9, 100000, 190000, at, 190000, 4096)};
  };
  ASSERT_EQ(rig.run(2, live).size(), 1u);
  ASSERT_EQ(rig.machine.primary_id(), 7u);
  const std::uint64_t frozen = rig.now - 100000;

  int steps = 0;
  for (; steps < 40; ++steps) {
    const std::vector<sample_t> samples {dup_sample(7, 1000, 190000, frozen, 190000, 4096),
                                         dup_sample(9, 2000, 190000, rig.now, 190000, 4096)};
    const auto tr = rig.step(samples);
    if (tr.changed) {
      EXPECT_EQ(tr.reason, reason_e::primary_stalled);
      EXPECT_EQ(tr.primary_id, 9u);
      break;
    }
  }
  EXPECT_EQ(steps, 3);  // 100/200/300ms 未滿 380ms，第 4 步（400ms）救援
}

// 停住救援只在 LIGHT：FULL 時主載凍結再久也只是留在 FULL（沒有缺口要補，不要求 IDR）
TEST(QuicDupLightTest, PrimaryStallRescueOnlyInLight) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto live = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 0, 20000, at, 0, 4096), dup_sample(9, 0, 20000, at, 0, 4096)};
  };
  EXPECT_TRUE(rig.run(1, live).empty());
  ASSERT_EQ(rig.machine.primary_id(), 7u);
  const std::uint64_t frozen = rig.now - 100000;
  const auto frozen_primary = [frozen](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(7, 0, 20000, frozen, 0, 4096),
                                 dup_sample(9, 0, 20000, at, 0, 4096)};
  };
  EXPECT_TRUE(rig.run(2, frozen_primary).empty());
  EXPECT_EQ(rig.machine.mode(), mode_e::full);
}

// 強制試回門檻：max(60 秒, 2 倍 probe_wait)
TEST(QuicDupLightTest, ForcedProbeAfterScalesWithProbeWait) {
  using namespace quic_dup_policy;
  EXPECT_EQ(forced_probe_after_us(LIGHT_PROBE_MIN_US), 60000000);   // max(60s, 20s)
  EXPECT_EQ(forced_probe_after_us(40000000), 80000000);             // max(60s, 80s)
  EXPECT_EQ(forced_probe_after_us(LIGHT_PROBE_MAX_US), 600000000);  // max(60s, 600s)
}

// 通暢永遠不成立（排隊一直超過門檻）時，LIGHT 待滿 60 秒強制試回一次（probe_forced）；
// 試回去後很快又塞照樣加倍等待，下一段 LIGHT 再待滿 60 秒又強制試回
TEST(QuicDupLightTest, ForcedProbeAfterLongUncalmLight) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto congested = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 40000, 20000, at, 0, 4096),
                                 dup_sample(101, 40000, 20000, at, 0, 4096)};
  };
  const auto entered = rig.run(2, congested);
  ASSERT_EQ(entered.size(), 1u);
  const std::uint64_t light_at = entered[0].first;
  EXPECT_EQ(entered[0].second.probe_wait_us, LIGHT_PROBE_MIN_US);

  const auto forced = rig.run(61, congested);  // 期間通暢從未成立，也不提前回去
  ASSERT_EQ(forced.size(), 2u);                 // 強制試回 + 試回去後很快又塞（持續約 1 秒）又進 LIGHT
  EXPECT_EQ(forced[0].first, light_at + LIGHT_FORCED_MIN_US);
  EXPECT_EQ(forced[0].second.to, mode_e::full);
  EXPECT_EQ(forced[0].second.reason, reason_e::probe_forced);
  EXPECT_EQ(forced[1].second.to, mode_e::light);
  EXPECT_EQ(forced[1].second.reason, reason_e::queueing);
  EXPECT_EQ(forced[1].second.probe_wait_us, LIGHT_PROBE_MIN_US * 2);  // 失敗照樣加倍
  const std::uint64_t reentered_at = forced[1].first;

  const auto forced2 = rig.run(61, congested);
  ASSERT_EQ(forced2.size(), 2u);
  EXPECT_EQ(forced2[0].first, reentered_at + LIGHT_FORCED_MIN_US);  // max(60s, 2×20s)
  EXPECT_EQ(forced2[0].second.reason, reason_e::probe_forced);
}

// 強制試回還要最後 10 秒 allDropped 沒增加：60 秒到點時若剛增加過，延到穩定滿 10 秒才試回
TEST(QuicDupLightTest, ForcedProbeWaitsForStableAllDropped) {
  using namespace quic_dup_policy;
  light_mode_t m;
  const auto samples_at = [](std::uint64_t at) {
    return std::vector<sample_t>{dup_sample(100, 40000, 20000, at, 0, 0),
                                 dup_sample(101, 40000, 20000, at, 0, 0)};
  };
  EXPECT_FALSE(m.update(100000000, samples_at(100000000), 0, 90000000).changed);
  const auto entered = m.update(101000000, samples_at(101000000), 0, 90000000);
  ASSERT_TRUE(entered.changed);
  ASSERT_EQ(entered.to, mode_e::light);

  for (std::uint64_t at = 102000000; at <= 166000000; at += 1000000) {
    const std::uint64_t dropped = at >= 156000000 ? 1 : 0;  // 156 秒時 allDropped 增加一次
    const auto tr = m.update(at, samples_at(at), dropped, 90000000);
    if (at < 166000000) {
      EXPECT_FALSE(tr.changed) << "at=" << at;  // 161 秒到點但只穩定 5 秒，不試回
    } else {
      ASSERT_TRUE(tr.changed);
      EXPECT_EQ(tr.to, mode_e::full);
      EXPECT_EQ(tr.reason, reason_e::probe_forced);
    }
  }
}

// 路徑選擇：FULL 全送；LIGHT 非關鍵幀只有主載；關鍵幀與含關鍵幀群組的 parity 每條都送
TEST(QuicDupLightTest, VideoOnPathRouting) {
  using namespace quic_dup_policy;
  EXPECT_TRUE(video_on_path(mode_e::full, false, 9, 7));
  EXPECT_FALSE(video_on_path(mode_e::light, false, 9, 7));
  EXPECT_TRUE(video_on_path(mode_e::light, false, 7, 7));
  EXPECT_TRUE(video_on_path(mode_e::light, true, 9, 7));
}

// §CELL-BIND：standby（計量）路徑的合格判定與「只剩 standby」判斷
TEST(QuicDupCellBindTest, StandbyEligibleAndOnlyStandbyLeft) {
  using namespace quic_dup_policy;
  auto standby_path = path_at(1);
  standby_path.standby = true;
  EXPECT_TRUE(standby_eligible(standby_path));
  EXPECT_TRUE(eligible(standby_path));  // standby 還在 dup 複製集裡（backup 已由 host latch 清掉），內容多寡由路由判
  auto standby_demoted = standby_path;
  standby_demoted.demoted = true;
  EXPECT_FALSE(standby_eligible(standby_demoted));
  auto standby_backup = standby_path;
  standby_backup.backup = true;  // latch 前的原始 backup 不算 standby 合格
  EXPECT_FALSE(standby_eligible(standby_backup));

  const path_t normal = path_at(0, false);
  const path_t standby2 = [] {
    auto p = path_at(2);
    p.standby = true;
    return p;
  }();
  const path_t only_standbys[] = {standby_path, standby2};
  const path_t mixed[] = {normal, standby_path};
  EXPECT_TRUE(only_standby_left(only_standbys));
  EXPECT_FALSE(only_standby_left(mixed));  // 有一條非 standby 就不算只剩 standby
  EXPECT_FALSE(only_standby_left({}));      // 什麼都沒有不是接手
  const path_t demoted = [&] {
    auto p = path_at(3);
    p.demoted = true;
    return p;
  }();
  const path_t demoted_only[] = {demoted};
  EXPECT_FALSE(only_standby_left(demoted_only));  // 沒有任何 standby 合格路徑時不算
}

// §CELL-BIND：FULL 時 standby 也只收關鍵幀；只剩 standby 時照常全送（與 LIGHT 正交）
TEST(QuicDupCellBindTest, VideoOnStandbyPathRouting) {
  using namespace quic_dup_policy;
  // FULL、非關鍵幀、standby 路徑、還有非 standby 路徑 → 不送
  EXPECT_FALSE(video_on_path(mode_e::full, false, 9, 7, true, false));
  // FULL、非 standby 路徑 → 照送
  EXPECT_TRUE(video_on_path(mode_e::full, false, 7, 7, false, false));
  // 關鍵幀（all_paths）→ standby 也送
  EXPECT_TRUE(video_on_path(mode_e::full, true, 9, 7, true, false));
  // 只剩 standby → 照常全送
  EXPECT_TRUE(video_on_path(mode_e::full, false, 9, 9, true, true));
  // LIGHT 非關鍵幀：standby 就算剛好是主載（舊快照），只要還有非 standby 合格路徑也不送（only_standby 為假）
  EXPECT_FALSE(video_on_path(mode_e::light, false, 9, 9, true, false));
  EXPECT_TRUE(video_on_path(mode_e::light, false, 9, 9, true, true));
}

// §CELL-BIND：standby 排隊再低也不當主載（只要有非 standby 合格路徑）；只剩 standby 才選它
TEST(QuicDupCellBindTest, StandbyNeverPrimaryWhileNormalExists) {
  using namespace quic_dup_policy;
  {
    light_mode_t m;
    const std::vector<sample_t> samples {dup_sample(9, 0, 20000, 0, 0, 0, true), dup_sample(7, 50000, 20000)};
    const auto tr = m.update(100000000, samples, 0, 90000000);
    ASSERT_TRUE(tr.has_primary);
    EXPECT_EQ(tr.primary_id, 7u);  // 排隊最低的是 standby(9)，但主載仍選非 standby 的 7
  }
  {
    light_mode_t m;
    const std::vector<sample_t> samples {dup_sample(9, 0, 20000, 0, 0, 0, true),
                                        dup_sample(11, 1000, 20000, 0, 0, 0, true)};
    const auto tr = m.update(100000000, samples, 0, 90000000);
    ASSERT_TRUE(tr.has_primary);
    EXPECT_EQ(tr.primary_id, 9u);  // 只剩 standby 才從裡面選最通暢的
  }
}

// §CELL-BIND：FULL 時主載消失、只剩一條 standby → 和 LIGHT 救援同路（primary_gone，呼叫端據此要 IDR）
TEST(QuicDupCellBindTest, StandbyTakeoverRescueSingleLeft) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto both = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(7, 1000, 20000, at), dup_sample(9, 0, 20000, at, 0, 0, true)};
  };
  EXPECT_TRUE(rig.run(1, both).empty());  // FULL，不進 LIGHT（standby 排隊低也不算、主載 7 通暢）
  ASSERT_EQ(rig.machine.primary_id(), 7u);
  ASSERT_EQ(rig.machine.mode(), mode_e::full);

  const std::vector<sample_t> only_standby {dup_sample(9, 0, 20000, rig.now, 0, 0, true)};
  const auto tr = rig.step(only_standby);
  ASSERT_TRUE(tr.changed);
  EXPECT_EQ(tr.to, mode_e::full);
  EXPECT_EQ(tr.reason, reason_e::primary_gone);  // 救援那條路：server 對這個 reason 要 IDR
  EXPECT_EQ(tr.primary_id, 9u);                   // standby 接手全部影像

  // 救援後的 5 秒內兩條一起塞也不進 LIGHT（和 LIGHT 救援同一段等待）
  const auto after = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(7, 40000, 20000, at), dup_sample(9, 40000, 20000, at, 0, 0, true)};
  };
  EXPECT_TRUE(rig.run(4, after).empty());
}

// §CELL-BIND：FULL 時主載消失、只剩兩條 standby → 一樣救援，主載換成最通暢的 standby
TEST(QuicDupCellBindTest, StandbyTakeoverRescueTwoStandbyLeft) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto before = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(7, 1000, 20000, at), dup_sample(9, 2000, 20000, at, 0, 0, true),
                                  dup_sample(11, 3000, 20000, at, 0, 0, true)};
  };
  EXPECT_TRUE(rig.run(1, before).empty());
  ASSERT_EQ(rig.machine.primary_id(), 7u);

  const std::vector<sample_t> only_standbys {dup_sample(9, 2000, 20000, rig.now, 0, 0, true),
                                             dup_sample(11, 3000, 20000, rig.now, 0, 0, true)};
  const auto tr = rig.step(only_standbys);
  ASSERT_TRUE(tr.changed);
  EXPECT_EQ(tr.reason, reason_e::primary_gone);
  EXPECT_EQ(tr.primary_id, 9u);
}

// §CELL-BIND：least 與進 LIGHT 只看非 standby——standby 通暢不擋兩條非 standby 一起塞進 LIGHT
TEST(QuicDupCellBindTest, StandbyExcludedFromCongestionJudgement) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto samples_at = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 40000, 20000, at), dup_sample(101, 40000, 20000, at),
                                  dup_sample(102, 0, 20000, at, 0, 0, true)};
  };
  const auto changed = rig.run(2, samples_at);
  ASSERT_EQ(changed.size(), 1u);
  EXPECT_EQ(changed[0].second.to, mode_e::light);
  EXPECT_EQ(changed[0].second.least_queueing_us, 40000);  // 不是 standby 的 0
  EXPECT_NE(changed[0].second.primary_id, 102u);          // 主載不是 standby
}

// LIGHT 下 delivered 口徑：主載送完整影像、別條只送關鍵幀時，每段只取進步最多那條（主載），不加倍也不歸零
TEST(QuicDupLightTest, DeliveredInLightCountsPrimaryOnce) {
  using namespace quic_dup_policy;
  delivered_total_t d;
  std::uint64_t now = 1000000;
  EXPECT_EQ(d.update({{7, 5000000}, {9, 5000000}}, now), 0u);
  now += 100000;
  EXPECT_EQ(d.update({{7, 5010000}, {9, 5002000}}, now), 10000u);  // 別條只有關鍵幀的量，不相加
  now += 100000;
  EXPECT_EQ(d.update({{7, 5020000}, {9, 5004000}}, now), 20000u);
}

// §CELL-BIND：Wi-Fi 還算合格但已經停住（還沒被判失效）→ 行動網路馬上代班；Wi-Fi 連續恢復 2 秒才交還
TEST(QuicDupCellBindTest, StalledSoleNonStandbyIsCarriedAndHandedBack) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto ok = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(7, 1000, 20000, at, 0, 5000), dup_sample(9, 0, 50000, at, 0, 100, true)};
  };
  EXPECT_TRUE(rig.run(2, ok).empty());
  const auto stuck = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(7, 1000, 20000, 1, 0, 5000), dup_sample(9, 0, 50000, at, 0, 100, true)};
  };
  const std::uint64_t t0 = rig.now;
  const auto changed = rig.run(3, stuck);
  ASSERT_EQ(changed.size(), 1u);  // 只救一次，不重複要完整畫面
  EXPECT_LE(changed[0].first - t0, 500000u);
  EXPECT_EQ(changed[0].second.reason, reason_e::primary_stalled);
  EXPECT_EQ(changed[0].second.primary_id, 9u);
  EXPECT_TRUE(rig.machine.standby_carry());
  EXPECT_TRUE(rig.run(1, ok).empty());
  EXPECT_TRUE(rig.machine.standby_carry());
  EXPECT_TRUE(rig.run(2, ok).empty());
  EXPECT_FALSE(rig.machine.standby_carry());
  EXPECT_EQ(rig.machine.primary_id(), 7u);
}

// §CELL-BIND：對方把 Wi-Fi 標成備援（判失效）→ 全部都是 standby，也要一張完整畫面；恢復後主載馬上回 Wi-Fi
TEST(QuicDupCellBindTest, PrimaryMarkedStandbyByPeerIsRescuedOnce) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto mk = [](bool wifiStandby) {
    return [wifiStandby](std::uint64_t at) {
      return std::vector<sample_t> {dup_sample(7, 1000, 20000, at, 0, 0, wifiStandby), dup_sample(9, 5000, 50000, at, 0, 0, true)};
    };
  };
  EXPECT_TRUE(rig.run(1, mk(false)).empty());
  const auto changed = rig.run(2, mk(true));
  ASSERT_EQ(changed.size(), 1u);
  EXPECT_EQ(changed[0].second.reason, reason_e::primary_gone);
  EXPECT_TRUE(rig.run(1, mk(false)).empty());
  EXPECT_EQ(rig.machine.primary_id(), 7u);
}

// LIGHT 中另一條斷了又回來：接著 LIGHT，不重新塞一次；塞車剛轉成減量時自動碼率先不動
TEST(QuicDupLightTest, RejoinKeepsLightAndShedding) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto both = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 40000, 60000, at), dup_sample(101, 40000, 61000, at)};
  };
  ASSERT_EQ(rig.run(2, both).size(), 1u);
  EXPECT_TRUE(rig.machine.shedding(rig.now));
  EXPECT_FALSE(rig.machine.shedding(rig.now + LIGHT_DRAIN_US));
  const auto one = rig.run(2, [](std::uint64_t at) { return std::vector<sample_t> {dup_sample(100, 1000, 60000, at)}; });
  ASSERT_EQ(one.size(), 1u);
  EXPECT_EQ(one[0].second.reason, reason_e::too_few_paths);
  const auto tr = rig.step(both(rig.now));
  EXPECT_TRUE(tr.changed);
  EXPECT_EQ(tr.reason, reason_e::rejoined);
  EXPECT_EQ(rig.machine.mode(), mode_e::light);
}

// 試回 FULL 又塞：0.2 秒就退回
TEST(QuicDupLightTest, FailedProbeBacksOffQuickly) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto busy = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 40000, 60000, at), dup_sample(101, 40000, 61000, at)};
  };
  const auto calm = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 1000, 60000, at), dup_sample(101, 1000, 61000, at)};
  };
  rig.run(2, busy);
  std::uint64_t probed = 0;
  for (int i = 0; i < 200 && probed == 0; ++i) {
    std::uint64_t at = 0;
    if (rig.step(calm(rig.now), &at).changed) {
      probed = at;
    }
  }
  ASSERT_NE(probed, 0u);
  const auto back = rig.run(1, busy);
  ASSERT_EQ(back.size(), 1u);
  EXPECT_LE(back[0].first - probed, LIGHT_PROBE_SUSTAINED_US + 200000);
}

// 試回 FULL 前逐級加量；中途主載排隊就停在 LIGHT、等待加倍，而且這段期間自動碼率不跟著降
TEST(QuicDupLightTest, RampStopsBeforeFullWhenPrimaryQueues) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto busy = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 40000, 20000, at), dup_sample(101, 40000, 20000, at)};
  };
  const auto calm = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 1000, 20000, at), dup_sample(101, 1000, 20000, at)};
  };
  ASSERT_EQ(rig.run(2, busy).size(), 1u);
  EXPECT_EQ(rig.machine.ramp_quarters(), 0u);
  unsigned seen = 0;
  for (int i = 0; i < 200 && seen < 2; ++i) {
    EXPECT_FALSE(rig.step(calm(rig.now)).changed);
    EXPECT_LE(rig.machine.ramp_quarters(), seen + 1);  // 一級一級加
    seen = std::max(seen, rig.machine.ramp_quarters());
  }
  ASSERT_EQ(seen, 2u);
  EXPECT_TRUE(rig.machine.shedding(rig.now));
  const auto tr = rig.step(busy(rig.now));
  EXPECT_FALSE(tr.changed);
  EXPECT_EQ(tr.ramp_stopped_at, 2u);
  EXPECT_EQ(rig.machine.mode(), mode_e::light);
  EXPECT_EQ(rig.machine.ramp_quarters(), 0u);
  EXPECT_EQ(rig.machine.probe_wait_us(), LIGHT_PROBE_MIN_US * 2);
  // 加倍後的等待要從停下來那刻重新算
  EXPECT_TRUE(rig.run(19, calm).empty());
  EXPECT_EQ(rig.machine.ramp_quarters(), 0u);
}

// 加量途中丟段（排隊時間沒變）也要停
TEST(QuicDupLightTest, RampStopsOnDrop) {
  using namespace quic_dup_policy;
  dup_rig_t rig;
  const auto busy = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 40000, 20000, at), dup_sample(101, 40000, 20000, at)};
  };
  const auto calm = [](std::uint64_t at) {
    return std::vector<sample_t> {dup_sample(100, 1000, 20000, at), dup_sample(101, 1000, 20000, at)};
  };
  ASSERT_EQ(rig.run(2, busy).size(), 1u);
  for (int i = 0; i < 200 && rig.machine.ramp_quarters() == 0; ++i) {
    rig.step(calm(rig.now));
  }
  ASSERT_EQ(rig.machine.ramp_quarters(), 1u);
  rig.dropped += 1;
  EXPECT_EQ(rig.step(calm(rig.now)).ramp_stopped_at, 1u);
  EXPECT_EQ(rig.machine.mode(), mode_e::light);
}

namespace {
  /// §Q-DUP-CUT 測試台：100 = 主路（smoothed RTT 4ms）、101 = 存活路（34ms），進 LIGHT 後以 10ms 手動推進，
  /// 讓 60ms 門檻的邊界（60ms 不算、70ms 算）數得準。
  struct cut_rig_t {
    quic_dup_policy::light_mode_t machine;
    std::uint64_t now = 100000000;
    std::uint64_t opened = 90000000;

    /// 兩條一起塞（排隊 40ms，對 rtt_min=0 的門檻 25ms 超標）每 100ms 一步，約 1 秒進 LIGHT，主載是最通暢的 100
    void enter_light() {
      for (int i = 0; i < 20; ++i) {
        const quic_dup_policy::sample_t samples[] = {dup_sample(100, 40000, 4000, now, 0, 4096),
                                                     dup_sample(101, 40000, 34000, now, 0, 4096)};
        machine.update(now, samples, 0, opened);
        now += 100000;
      }
    }

    /// 活速一拍：主路 progress 跳到 prog（記下進步時刻 t0），存活路 progress=t0；回傳 t0，之後 rig.now=t0+10ms
    std::uint64_t go_live(std::uint64_t prog = 777000) {
      const std::uint64_t t0 = now;
      const quic_dup_policy::sample_t samples[] = {dup_sample(100, 1000, 4000, prog, 0, 4096),
                                                   dup_sample(101, 1000, 34000, t0, 0, 4096)};
      machine.update(t0, samples, 0, opened);
      now = t0 + 10000;
      return t0;
    }

    quic_dup_policy::transition_t step10(const std::vector<quic_dup_policy::sample_t> &samples) {
      auto tr = machine.update(now, samples, 0, opened);
      now += 10000;
      return tr;
    }
  };
}  // namespace

// §Q-DUP-CUT 門檻與純判定：max(3×RTT, 60ms)、溢位飽和、邊界（剛好等於不算超過）、碼率上限換算
TEST(QuicDupCutTest, CutThresholdAndCeiling) {
  using namespace quic_dup_policy;
  EXPECT_EQ(cut_threshold_us(0), 60000u);
  EXPECT_EQ(cut_threshold_us(4000), 60000u);    // RTT 4ms：3 倍才 12ms，取下限
  EXPECT_EQ(cut_threshold_us(20000), 60000u);   // 剛好下限
  EXPECT_EQ(cut_threshold_us(21000), 63000u);
  EXPECT_EQ(cut_threshold_us(200000), 600000u); // RTT 200ms
  EXPECT_EQ(cut_threshold_us(std::numeric_limits<std::uint64_t>::max()),
            std::numeric_limits<std::uint64_t>::max());

  const std::uint64_t q = 1000000;
  EXPECT_FALSE(primary_cut(q + 60000, q, 4000, true, true));  // 剛好門檻不算超過
  EXPECT_TRUE(primary_cut(q + 60001, q, 4000, true, true));
  EXPECT_FALSE(primary_cut(q + 60001, q, 4000, false, true));  // 沒資料在途中（閒置）不算
  EXPECT_FALSE(primary_cut(q + 60001, q, 4000, true, false));  // 別條也沒進步不算
  EXPECT_FALSE(primary_cut(q + 60001, 0, 4000, true, true));   // 還沒量到進步時刻不算

  EXPECT_EQ(cut_ceiling_kbps(0), 0);              // 量不到＝不夾
  EXPECT_EQ(cut_ceiling_kbps(125000), 850);       // 1 Mbps × 85%
  EXPECT_EQ(cut_ceiling_kbps(1250000), 8500);     // 10 Mbps × 85%
  EXPECT_EQ(cut_ceiling_kbps(std::numeric_limits<std::uint64_t>::max()),
            std::numeric_limits<std::int64_t>::max());
}

// §Q-DUP-CUT 真斷線：LIGHT 主路凍結（有資料在途中、存活路持續進步），超過 60ms 就同時送存活路；
// 不換主載、不回 FULL（changed 只在模式改變時為真，cutaway 另看 cut_active）
TEST(QuicDupCutTest, TrueCutDuplicatesToSurvivorInLight) {
  using namespace quic_dup_policy;
  cut_rig_t rig;
  rig.enter_light();
  ASSERT_TRUE(rig.machine.in_light());
  ASSERT_EQ(rig.machine.primary_id(), 100u);
  rig.go_live();

  for (int k = 1; k <= 10; ++k) {
    const auto tr = rig.step10({dup_sample(100, 1000, 4000, 777000, 0, 4096),
                                dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
    EXPECT_FALSE(tr.changed) << "k=" << k;
    if (k <= 6) {
      EXPECT_FALSE(tr.cut_active) << "k=" << k;  // 靜默 10～60ms 還不算（邊界：60ms 不超過門檻）
    } else {
      ASSERT_TRUE(tr.cut_active) << "k=" << k;
      EXPECT_EQ(tr.cut_survivor_id, 101u);
      EXPECT_EQ(tr.cut_queueing_us, 1000);
      EXPECT_EQ(tr.cut_changed, k == 7) << "k=" << k;  // 只在進入那一拍報一次
    }
  }
  EXPECT_TRUE(rig.machine.in_light());
  EXPECT_EQ(rig.machine.primary_id(), 100u);  // cutaway 不換主載（主載歸屬照現有選路）
}

// §Q-DUP-CUT 存活路徑要真的有進步：主路與另一條都凍結、第三條有進步 → 選第三條，不選排隊更低的凍結路徑
TEST(QuicDupCutTest, CutSurvivorMustBeTheProgressingPath) {
  using namespace quic_dup_policy;
  light_mode_t m;
  std::uint64_t now = 100000000;
  const std::uint64_t opened = 90000000;
  for (int i = 0; i < 20; ++i) {
    const sample_t samples[] = {dup_sample(100, 40000, 4000, now, 0, 4096), dup_sample(101, 45000, 34000, now, 0, 4096),
                                dup_sample(102, 50000, 50000, now, 0, 4096)};
    m.update(now, samples, 0, opened);
    now += 100000;
  }
  ASSERT_TRUE(m.in_light());
  ASSERT_EQ(m.primary_id(), 100u);

  const std::uint64_t t0 = now;
  {
    const sample_t samples[] = {dup_sample(100, 1000, 4000, 777000, 0, 4096), dup_sample(101, 500, 34000, t0, 0, 4096),
                                dup_sample(102, 2000, 50000, t0, 0, 4096)};
    m.update(t0, samples, 0, opened);
  }
  now = t0 + 10000;
  transition_t tr;
  for (int k = 1; k <= 8; ++k) {
    const sample_t samples[] = {dup_sample(100, 1000, 4000, 777000, 0, 4096), dup_sample(101, 500, 34000, t0, 0, 4096),
                                dup_sample(102, 2000, 50000, now, 0, 4096)};
    tr = m.update(now, samples, 0, opened);
    now += 10000;
  }
  ASSERT_TRUE(tr.cut_active);
  EXPECT_EQ(tr.cut_survivor_id, 102u);  // 101 排隊最低但凍結，只有 102 在這段期間有進步
  EXPECT_TRUE(m.in_light());
}

// §Q-DUP-CUT ACK 合併：主路 RTT 4ms 但送達量每 50ms 才跳一次（攢一批 ACK）→ 靜默最長 50ms，不超過 60ms 下限，不誤判
TEST(QuicDupCutTest, AckCoalescingDoesNotCut) {
  using namespace quic_dup_policy;
  cut_rig_t rig;
  rig.enter_light();
  ASSERT_TRUE(rig.machine.in_light());
  rig.go_live(555000);
  for (int k = 1; k <= 30; ++k) {
    const std::uint64_t prog = 555000 + (std::uint64_t) (k / 5) * 1000;
    const auto tr = rig.step10({dup_sample(100, 1000, 4000, prog, 0, 4096),
                                dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
    EXPECT_FALSE(tr.cut_active) << "k=" << k;
  }
  EXPECT_TRUE(rig.machine.in_light());
}

// §Q-DUP-CUT 閒置：沒有資料在途中（bytes_in_transit=0）時凍結多久都不算斷線；閒置後恢復有資料在途中，
// 重新累積滿門檻才 cut（不把閒置前的靜默算進來）
TEST(QuicDupCutTest, IdleDoesNotCutAndTimerRestarts) {
  using namespace quic_dup_policy;
  cut_rig_t rig;
  rig.enter_light();
  ASSERT_TRUE(rig.machine.in_light());
  rig.go_live();
  for (int k = 1; k <= 20; ++k) {
    const auto tr = rig.step10({dup_sample(100, 1000, 4000, 777000, 0, 0),
                                dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
    EXPECT_FALSE(tr.cut_active) << "idle k=" << k;
  }
  EXPECT_TRUE(rig.machine.in_light());
  for (int k = 1; k <= 8; ++k) {
    const auto tr = rig.step10({dup_sample(100, 1000, 4000, 777000, 0, 4096),
                                dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
    if (k <= 6) {
      EXPECT_FALSE(tr.cut_active) << "resume k=" << k;
    } else {
      EXPECT_TRUE(tr.cut_active) << "resume k=" << k;
    }
  }
}

// §Q-DUP-CUT 20～40ms 抖動：主路短暫凍結 30ms 就恢復，反覆三次都不 cut（只是晚到，不是斷線）
TEST(QuicDupCutTest, ShortJitterDoesNotCut) {
  using namespace quic_dup_policy;
  cut_rig_t rig;
  rig.enter_light();
  ASSERT_TRUE(rig.machine.in_light());
  rig.go_live(100000);
  std::uint64_t prog = 100000;
  for (int cycle = 0; cycle < 3; ++cycle) {
    for (int k = 0; k < 3; ++k) {
      const auto tr = rig.step10({dup_sample(100, 1000, 4000, prog, 0, 4096),
                                  dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
      EXPECT_FALSE(tr.cut_active) << "cycle=" << cycle << " k=" << k;
    }
    prog += 1000;
    const auto tr = rig.step10({dup_sample(100, 1000, 4000, prog, 0, 4096),
                                dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
    EXPECT_FALSE(tr.cut_active);
  }
  EXPECT_TRUE(rig.machine.in_light());
}

// §Q-DUP-CUT 兩條都斷：另一條這段期間也沒有進步 → 不 cut（換到它也送不到），LIGHT 原地不動也不救援
TEST(QuicDupCutTest, BothPathsFrozenDoesNotCut) {
  using namespace quic_dup_policy;
  cut_rig_t rig;
  rig.enter_light();
  ASSERT_TRUE(rig.machine.in_light());
  const std::uint64_t t0 = rig.go_live();
  for (int k = 1; k <= 20; ++k) {
    const auto tr = rig.step10({dup_sample(100, 1000, 4000, 777000, 0, 4096),
                                dup_sample(101, 1000, 34000, t0, 0, 4096)});
    EXPECT_FALSE(tr.cut_active) << "k=" << k;
    EXPECT_FALSE(tr.changed);
  }
  EXPECT_TRUE(rig.machine.in_light());
  EXPECT_EQ(rig.machine.primary_id(), 100u);
}

// §Q-DUP-CUT 斷了又好：主路恢復進步的下一拍 cut 就收掉，模式與主載不變（照現有規則，不另立切換）；之後真的又斷超過門檻還能再 cut
TEST(QuicDupCutTest, CutEndsWhenPrimaryRecovers) {
  using namespace quic_dup_policy;
  cut_rig_t rig;
  rig.enter_light();
  ASSERT_TRUE(rig.machine.in_light());
  rig.go_live();
  transition_t tr;
  for (int k = 1; k <= 8; ++k) {
    tr = rig.step10({dup_sample(100, 1000, 4000, 777000, 0, 4096), dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
  }
  ASSERT_TRUE(tr.cut_active);

  tr = rig.step10({dup_sample(100, 1000, 4000, 888000, 0, 4096), dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
  EXPECT_FALSE(tr.cut_active);
  EXPECT_TRUE(tr.cut_changed);
  EXPECT_FALSE(tr.changed);
  EXPECT_TRUE(rig.machine.in_light());
  EXPECT_EQ(rig.machine.primary_id(), 100u);

  bool cut_again = false;
  for (int k = 1; k <= 10; ++k) {
    tr = rig.step10({dup_sample(100, 1000, 4000, 888000, 0, 4096), dup_sample(101, 1000, 34000, rig.now, 0, 4096)});
    cut_again = cut_again || tr.cut_active;
  }
  EXPECT_TRUE(cut_again);
}

// §Q-DUP-CUT RTT 200ms 正常：主路 RTT 高、送達量持續進步時不 cut（門檻跟著 RTT 放大到約 690ms）；
// 排隊 40ms 對自己的門檻 47.5ms 算通暢，待在 LIGHT 等試探
TEST(QuicDupCutTest, HighRttNormalDoesNotCut) {
  using namespace quic_dup_policy;
  light_mode_t m;
  std::uint64_t now = 100000000;
  const std::uint64_t opened = 90000000;
  for (int i = 0; i < 20; ++i) {
    const sample_t samples[] = {dup_sample(100, 90000, 230000, now, 190000, 4096),
                                dup_sample(101, 90000, 231000, now, 190000, 4096)};
    ASSERT_FALSE(m.update(now, samples, 0, opened).cut_active);
    now += 100000;
  }
  ASSERT_TRUE(m.in_light());
  for (int i = 0; i < 30; ++i) {
    const sample_t samples[] = {dup_sample(100, 40000, 230000, now, 190000, 4096),
                                dup_sample(101, 40000, 231000, now, 190000, 4096)};
    const auto tr = m.update(now, samples, 0, opened);
    EXPECT_FALSE(tr.cut_active) << "i=" << i;
    now += 100000;
  }
  EXPECT_TRUE(m.in_light());
}

// §Q-DUP-CUT FULL 與單路徑不套用：FULL 時主路凍結再久也不 cut（影像本來就每條都送）；只剩一條時回 FULL 收掉，cut 恆關
TEST(QuicDupCutTest, FullAndSinglePathNeverCut) {
  using namespace quic_dup_policy;
  {
    light_mode_t m;
    std::uint64_t now = 100000000;
    const auto live = [&now](std::uint64_t prog100) {
      return std::vector<sample_t> {dup_sample(100, 0, 4000, prog100, 0, 4096), dup_sample(101, 0, 34000, now, 0, 4096)};
    };
    for (int i = 0; i < 10; ++i) {
      EXPECT_FALSE(m.update(now, live(now), 0, 90000000).cut_active);
      now += 100000;
    }
    ASSERT_EQ(m.mode(), mode_e::full);
    for (int i = 0; i < 10; ++i) {
      const auto tr = m.update(now, live(777000), 0, 90000000);
      EXPECT_FALSE(tr.cut_active);
      EXPECT_FALSE(tr.changed);
      now += 10000;
    }
    EXPECT_EQ(m.mode(), mode_e::full);
  }
  {
    cut_rig_t rig;
    rig.enter_light();
    ASSERT_TRUE(rig.machine.in_light());
    const sample_t one[] = {dup_sample(100, 1000, 4000, rig.now, 0, 4096)};
    const auto tr = rig.machine.update(rig.now, one, 0, rig.opened);
    EXPECT_EQ(tr.to, mode_e::full);
    EXPECT_FALSE(tr.cut_active);
    EXPECT_FALSE(rig.machine.cutaway());
  }
}
