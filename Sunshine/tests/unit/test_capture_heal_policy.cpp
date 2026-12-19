/**
 * @file tests/unit/test_capture_heal_policy.cpp
 * @brief §CAP-HEAL：連續匯入失敗時重建擷取的時機、順序、上限與遲滯（src/platform/linux/capture_heal_policy.h）。
 */
#include "../tests_common.h"

#include <src/platform/linux/capture_heal_policy.h>

namespace ch = platf::cap_heal;
using ch::step_e;

namespace {
  /// 模擬一場：時間與累計張數往前走，每次都 poll
  struct sim_t {
    ch::state_t s;
    std::int64_t now = 1'000;
    std::uint64_t ok = 500;  // 上一場留下的累計值不可影響這一場
    std::uint64_t fail = 77;
    bool copy = true;

    sim_t() {
      s.begin(ok, fail);
    }

    ch::decision_t bad(std::int64_t dt = 100) {
      now += dt;
      ++fail;
      return s.poll(now, ok, fail, copy);
    }

    ch::decision_t good(std::int64_t dt = 16) {
      now += dt;
      ++ok;
      return s.poll(now, ok, fail, copy);
    }

    /// 一直失敗，直到要求重建；回傳那一次的決定（最多 n 張）
    ch::decision_t until_step(int n, std::int64_t dt = 100) {
      for (int i = 0; i < n; ++i) {
        if (const auto d = bad(dt); d.step != step_e::none) {
          return d;
        }
      }
      return {};
    }
  };
}  // namespace

TEST(CaptureHeal, EarlierSessionsFailuresDoNotCount) {
  sim_t t;
  EXPECT_EQ(t.s.poll(t.now, t.ok, t.fail, true).step, step_e::none);
}

TEST(CaptureHeal, NeedsConsecutiveFailures) {
  sim_t t;
  for (int round = 0; round < 50; ++round) {  // 失敗三張就成功一張：不重建
    for (int i = 0; i < ch::k_trip_failures - 1; ++i) {
      EXPECT_EQ(t.bad().step, step_e::none);
    }
    EXPECT_EQ(t.good().step, step_e::none);
  }
  const auto d = t.until_step(ch::k_trip_failures);
  EXPECT_EQ(d.step, step_e::reselect);
  EXPECT_EQ(d.rebuild, 1);
  EXPECT_EQ(d.streak, static_cast<std::uint64_t>(ch::k_trip_failures));
  EXPECT_FALSE(t.s.copy_mode());
}

TEST(CaptureHeal, SecondRebuildReadsBackThroughMemory) {
  sim_t t;
  ASSERT_EQ(t.until_step(10).step, step_e::reselect);
  const auto first = t.now;
  const auto d = t.until_step(100);
  EXPECT_EQ(d.step, step_e::cpu_copy);
  EXPECT_EQ(d.rebuild, 2);
  EXPECT_GE(t.now - first, ch::k_min_gap_ms);
  EXPECT_TRUE(t.s.copy_mode());
  EXPECT_TRUE(t.s.copy_good());
  EXPECT_FALSE(t.s.copy_good());  // 只回報第一張
  EXPECT_FALSE(t.s.copy_failed());  // 成功過之後的單次失敗不換回來
  EXPECT_TRUE(t.s.copy_mode());
}

TEST(CaptureHeal, WithoutCopyTheSecondReselectWaits) {
  sim_t t;
  t.copy = false;
  ASSERT_EQ(t.until_step(10).step, step_e::reselect);
  const auto first = t.now;
  const auto d = t.until_step(1000);
  EXPECT_EQ(d.step, step_e::reselect);
  EXPECT_GE(t.now - first, ch::k_reselect_gap_ms);
  EXPECT_LT(t.now - first, ch::k_reselect_gap_ms + 1'000);
  EXPECT_FALSE(t.s.copy_mode());
}

TEST(CaptureHeal, NeverEndsInARebuildLoop) {
  for (const bool copy : {true, false}) {
    sim_t t;
    t.copy = copy;
    int rebuilds = 0;
    int exhausted = 0;
    for (int i = 0; i < 100'000; ++i) {  // 一直失敗將近三小時
      const auto d = t.bad();
      rebuilds += d.step != step_e::none;
      exhausted += d.exhausted;
    }
    EXPECT_EQ(rebuilds, ch::k_max_rebuilds);
    EXPECT_EQ(exhausted, 1);
  }
}

TEST(CaptureHeal, OneGoodFrameDoesNotRefillTheBudget) {
  sim_t t;
  t.copy = false;
  int rebuilds = 0;
  for (int i = 0; i < 2'000; ++i) {  // 每輪失敗 5 張、成功 1 張，時好時壞
    for (int k = 0; k < 5; ++k) {
      rebuilds += t.bad().step != step_e::none;
    }
    t.good();
  }
  const auto windows = t.now / ch::k_refill_ms + 1;
  EXPECT_LE(rebuilds, windows * ch::k_max_rebuilds);
  EXPECT_GE(rebuilds, ch::k_max_rebuilds);
}

TEST(CaptureHeal, StableRunRefillsTheBudget) {
  sim_t t;
  ASSERT_EQ(t.until_step(10).step, step_e::reselect);
  EXPECT_TRUE(t.good().recovered);
  EXPECT_FALSE(t.good().recovered);  // 只回報一次
  while (t.now < ch::k_refill_ms + 5'000) {
    t.good();
  }
  const auto d = t.until_step(10);
  EXPECT_EQ(d.step, step_e::reselect);  // 從頭來，不是直接跳到 cpu-copy
  EXPECT_EQ(d.rebuild, 1);
}

TEST(CaptureHeal, FailedCopyGoesBackAndStops) {
  sim_t t;
  ASSERT_EQ(t.until_step(10).step, step_e::reselect);
  ASSERT_EQ(t.until_step(100).step, step_e::cpu_copy);
  EXPECT_TRUE(t.s.copy_failed());
  EXPECT_FALSE(t.s.copy_mode());
  EXPECT_FALSE(t.s.copy_failed());
  EXPECT_EQ(t.until_step(5'000).step, step_e::none);
}

// 讀回失敗過：穩定一段時間、次數還回來之後也不再試讀回
TEST(CaptureHeal, FailedCopyIsNotTriedAgainAfterARefill) {
  sim_t t;
  ASSERT_EQ(t.until_step(10).step, step_e::reselect);
  ASSERT_EQ(t.until_step(100).step, step_e::cpu_copy);
  ASSERT_TRUE(t.s.copy_failed());
  for (const auto end = t.now + ch::k_refill_ms + 5'000; t.now < end;) {
    t.good();
  }
  EXPECT_EQ(t.until_step(10).step, step_e::reselect);
  EXPECT_EQ(t.until_step(1'000).step, step_e::reselect);
  EXPECT_FALSE(t.s.copy_mode());
}

// 虛擬螢幕（PipeWire）匯入失敗的張數也在同一組計數裡，但那段期間沒有人 poll
TEST(CaptureHeal, FailuresOfAnotherCaptureSourceDoNotCount) {
  sim_t t;
  EXPECT_EQ(t.until_step(ch::k_trip_failures - 1).step, step_e::none);  // 前一個 KMS 擷取已經累積的也不帶過來
  t.fail += 20;
  t.s.attach(t.ok, t.fail);
  EXPECT_EQ(t.s.poll(t.now, t.ok, t.fail, true).step, step_e::none);
  EXPECT_EQ(t.until_step(ch::k_trip_failures - 1).step, step_e::none);
  EXPECT_EQ(t.bad().step, step_e::reselect);
}

TEST(CaptureHeal, AttachKeepsTheBudget) {
  sim_t t;
  t.copy = false;
  int rebuilds = 0;
  for (int i = 0; i < 100'000; ++i) {
    if (t.bad().step != step_e::none) {
      ++rebuilds;
      t.s.attach(t.ok, t.fail);  // 每次重建都是新的擷取
    }
  }
  EXPECT_EQ(rebuilds, ch::k_max_rebuilds);
}

TEST(CaptureHeal, NewSessionStartsClean) {
  sim_t t;
  ASSERT_EQ(t.until_step(10).step, step_e::reselect);
  ASSERT_EQ(t.until_step(100).step, step_e::cpu_copy);
  t.s.begin(t.ok, t.fail);
  EXPECT_FALSE(t.s.copy_mode());
  EXPECT_EQ(t.until_step(10).step, step_e::reselect);
}

TEST(CaptureHeal, CopyOnlyWhereTheEncoderTakesIt) {
  EXPECT_TRUE(ch::copy_supported(ch::encoder_e::cuda, false, false));
  EXPECT_FALSE(ch::copy_supported(ch::encoder_e::cuda, true, false));
  EXPECT_FALSE(ch::copy_supported(ch::encoder_e::cuda, false, true));
  EXPECT_TRUE(ch::copy_supported(ch::encoder_e::vaapi, true, false));
  EXPECT_FALSE(ch::copy_supported(ch::encoder_e::vaapi, false, true));
  EXPECT_FALSE(ch::copy_supported(ch::encoder_e::other, false, false));
}
