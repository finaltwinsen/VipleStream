/**
 * @file tests/unit/test_session_rules.cpp
 * @brief 場次啟動／停止的清理規則、client 更新率採用規則、多場並存時畫質訊號的單元測試。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_session_rules（只依賴標頭 src/session_rules.h、src/abr_signals.h）。
 */
#include "../tests_common.h"

#include <src/abr_signals.h>
#include <src/session_rules.h>

namespace sr = session_rules;

TEST(SessionRulesRefreshRate, NotSentOrInvalidIsNotUsed) {
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 0));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, -5994));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(0, 6000));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(-1, 6000));
  EXPECT_EQ(sr::accepted_refresh_rate_x100(60, 0), 0);
}

TEST(SessionRulesRefreshRate, NtscAndExactRatesAreUsed) {
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 5994));  // 59.94 對 60
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 6000));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(120, 11988));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(24, 2398));  // 23.976
  EXPECT_TRUE(sr::refresh_rate_x100_usable(30, 2997));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(144, 14400));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 6001));  // 面板回報 60.01
  EXPECT_EQ(sr::accepted_refresh_rate_x100(60, 5994), 5994);
}

TEST(SessionRulesRefreshRate, OnePercentBoundary) {
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 5940));  // 正好 1%
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 5939));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(60, 6060));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 6061));
  EXPECT_TRUE(sr::refresh_rate_x100_usable(1, 101));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(1, 102));
}

TEST(SessionRulesRefreshRate, PanelRateFromOldClientsIsIgnored) {
  // 已發佈的舊 Android client：送的是面板更新率
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 4500));  // 60 fps 被系統壓在 45 Hz
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 12000));  // 開補幀：主機出 60、面板 120
  EXPECT_FALSE(sr::refresh_rate_x100_usable(60, 9000));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(30, 6000));
  EXPECT_EQ(sr::accepted_refresh_rate_x100(60, 4500), 0);
  EXPECT_EQ(sr::accepted_refresh_rate_x100(60, 12000), 0);
}

TEST(SessionRulesRefreshRate, LargeValuesDoNotOverflow) {
  // rtsp.cpp 的範圍檢查放行到 maxFPS 1000、x100 100000
  EXPECT_TRUE(sr::refresh_rate_x100_usable(1000, 100000));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(1000, 98999));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(2147483647, 2147483647));
  EXPECT_FALSE(sr::refresh_rate_x100_usable(1, 2147483647));
}

TEST(SessionRulesClear, NotStartedSlotIsNeverJoined) {
  // /cancel、接管：還沒啟動完的只標記
  EXPECT_EQ(sr::clear_action(true, true, false), sr::clear_action_e::mark_only);
  // 例行清理：不動
  EXPECT_EQ(sr::clear_action(false, true, false), sr::clear_action_e::keep);
}

TEST(SessionRulesClear, StartedSlots) {
  EXPECT_EQ(sr::clear_action(true, false, false), sr::clear_action_e::stop_and_join);  // RUNNING
  EXPECT_EQ(sr::clear_action(true, false, true), sr::clear_action_e::stop_and_join);  // STOPPING
  EXPECT_EQ(sr::clear_action(false, false, true), sr::clear_action_e::stop_and_join);  // 例行清理收停止中的
  EXPECT_EQ(sr::clear_action(false, false, false), sr::clear_action_e::keep);  // 例行清理不動還在跑的
}

TEST(SessionRulesDevice, OnlyKnownDevicesAreChecked) {
  EXPECT_FALSE(sr::device_revoked("device", "gateway", true));
  EXPECT_TRUE(sr::device_revoked("device", "gateway", false));  // 停用，或已經不在清單裡
  EXPECT_FALSE(sr::device_revoked("gateway", "gateway", false));  // 瀏覽器閘道不在配對清單裡
  EXPECT_FALSE(sr::device_revoked("", "gateway", false));  // 身分不明：照原本的規則
}

namespace {
  struct AbrSignalsTest: testing::Test {
    void SetUp() override {
      abr_signals::reset(1, 80000);
      for (int i = 0; i < 50; i++) {
        abr_signals::note_frame_qp(20, false);
      }
    }

    void TearDown() override {
      abr_signals::reset(-1);
    }
  };
}  // namespace

TEST_F(AbrSignalsTest, SingleSessionReadsTheEncoderValues) {
  for (unsigned n : {0u, 1u}) {
    const auto s = abr_signals::read(n);
    EXPECT_EQ(s.avg_qp_x100, 2000);
    EXPECT_EQ(s.avg_qp_raw_x100, -1);  // 不是 AV1
    EXPECT_EQ(s.codec, 1);
    EXPECT_EQ(s.enc_kbps, 80000);
  }
}

TEST_F(AbrSignalsTest, TwoOrMoreSessionsReadUnknown) {
  for (unsigned n : {2u, 3u, 0xFFFFFFFFu}) {
    const auto s = abr_signals::read(n);
    EXPECT_EQ(s.avg_qp_x100, -1);
    EXPECT_EQ(s.avg_qp_raw_x100, -1);
    EXPECT_EQ(s.codec, -1);
    EXPECT_EQ(s.enc_kbps, -1);
  }
  // 全域值本身沒有被清掉：回到一場時照常讀得到
  EXPECT_EQ(abr_signals::read(1).avg_qp_x100, 2000);
}

TEST(AbrSignalsRead, Av1RawIsReportedForSingleSession) {
  abr_signals::reset(2, 50000);
  abr_signals::note_frame_qp(62, false);
  const auto one = abr_signals::read(1);
  EXPECT_EQ(one.codec, 2);
  EXPECT_EQ(one.avg_qp_raw_x100, 6200);
  EXPECT_EQ(one.avg_qp_x100, 800);
  const auto two = abr_signals::read(2);
  EXPECT_EQ(two.avg_qp_raw_x100, -1);
  EXPECT_EQ(two.avg_qp_x100, -1);
  abr_signals::reset(-1);
}

// §NVENC-FF-RAMP：「改碼率會強制 IDR」旗標——單場讀得到、兩場以上當成不會、reset() 清掉上一個編碼器的值
TEST(AbrSignalsRead, RateChangeForcesIdrFlag) {
  abr_signals::reset(1, 20000);
  EXPECT_FALSE(abr_signals::read(1).rate_change_forces_idr);
  abr_signals::rate_change_forces_idr.store(true, std::memory_order_relaxed);
  EXPECT_TRUE(abr_signals::read(0).rate_change_forces_idr);
  EXPECT_TRUE(abr_signals::read(1).rate_change_forces_idr);
  for (unsigned n : {2u, 3u, 0xFFFFFFFFu}) {
    EXPECT_FALSE(abr_signals::read(n).rate_change_forces_idr);
  }
  EXPECT_TRUE(abr_signals::read(1).rate_change_forces_idr);  // 全域值沒有被清掉
  abr_signals::reset(1, 20000);  // 換了一個編碼器
  EXPECT_FALSE(abr_signals::read(1).rate_change_forces_idr);
  abr_signals::reset(-1);
}

// §FPS-CHANGE（2026-12-14）：0x5504 改幀率後 X100 的去留，與 Windows 擷取節拍要不要換
TEST(SessionRulesFpsChange, IntegerX100IsDroppedWhenRateChanges) {
  // Android 開補幀：30 fps 配 X100=3000，之後要 60 → 清成 0（照整數 60 擷取）
  EXPECT_EQ(sr::refresh_x100_after_fps_change(60, 30, 3000), 0);
  EXPECT_EQ(sr::refresh_x100_after_fps_change(30, 60, 6000), 0);
  // 同一個幀率（重送）保留
  EXPECT_EQ(sr::refresh_x100_after_fps_change(30, 30, 3000), 3000);
  // 沒送 X100 的（Qt client）維持 0
  EXPECT_EQ(sr::refresh_x100_after_fps_change(60, 30, 0), 0);
}

TEST(SessionRulesFpsChange, NtscX100IsKeptForTheMatchingIntegerRate) {
  EXPECT_EQ(sr::refresh_x100_after_fps_change(60, 60, 5994), 5994);
  EXPECT_EQ(sr::refresh_x100_after_fps_change(30, 60, 5994), 2997);  // 減半、加倍都照比例換
  EXPECT_EQ(sr::refresh_x100_after_fps_change(120, 60, 5994), 11988);
  EXPECT_EQ(sr::refresh_x100_after_fps_change(180, 90, 8989), 17978);
  EXPECT_EQ(sr::refresh_x100_after_fps_change(120, 40, 3996), 11988);
  EXPECT_EQ(sr::refresh_x100_after_fps_change(120, 120, 11988), 11988);
  EXPECT_EQ(sr::refresh_x100_after_fps_change(30, 30, 2997), 2997);
  // 1% 內但四捨五入不是新幀率：不留（否則擷取 120、編碼器 121）
  EXPECT_EQ(sr::refresh_x100_after_fps_change(121, 120, 12000), 0);
  EXPECT_EQ(sr::refresh_x100_after_fps_change(0, 60, 6000), 0);
  // 舊的 X100 跟舊幀率對不上、或不知道舊幀率：不換算
  EXPECT_EQ(sr::refresh_x100_after_fps_change(60, 30, 12000), 0);
  EXPECT_EQ(sr::refresh_x100_after_fps_change(120, 0, 5994), 0);
}

TEST(SessionRulesFpsChange, CaptureRateUpdateOnlyWhenEffectiveRateDiffers) {
  // 沒改過
  EXPECT_FALSE(sr::capture_rate_needs_update(30, 1, 30, 0));
  EXPECT_FALSE(sr::capture_rate_needs_update(0, 0, 30, 0));
  // strict 30/1 → 要 60：換（這次的 bug：原本 strict 有值就一律不換）
  EXPECT_TRUE(sr::capture_rate_needs_update(30, 1, 30, 60));
  // strict 30/1 → 要 30：同一個節拍，不換
  EXPECT_FALSE(sr::capture_rate_needs_update(30, 1, 30, 30));
  // NTSC strict 60000/1001 → 要整數 30：換
  EXPECT_TRUE(sr::capture_rate_needs_update(60000, 1001, 60, 30));
  // 整數節拍
  EXPECT_TRUE(sr::capture_rate_needs_update(0, 0, 30, 60));
  EXPECT_FALSE(sr::capture_rate_needs_update(0, 0, 60, 60));
}

// §REVIEW-1214 FPS-FALLBACK：用改過的幀率建編碼器失敗時，退回上一個建成功的幀率（不當成編碼器壞掉）
TEST(SessionRulesFpsChange, FallBackOnlyWhenTheFailedRateIsNotTheKnownGoodOne) {
  // 沒改過幀率（fps 0）：用的就是原始設定，照原本的失敗處理
  EXPECT_FALSE(sr::fps_change_should_fall_back(0, 0, 0, 0));
  // 30 → 60 建不起來、之前沒有建成功過改過的幀率：退回原始設定
  EXPECT_TRUE(sr::fps_change_should_fall_back(60, 0, 0, 0));
  // 退回之後（fps＝good）再失敗：不再退回（真的壞了）
  EXPECT_FALSE(sr::fps_change_should_fall_back(60, 0, 60, 0));
  // 60 建成功過，再改 120 失敗：退回 60
  EXPECT_TRUE(sr::fps_change_should_fall_back(120, 0, 60, 0));
  // 同幀率但 X100 不同（59.94 → 60 整數）也算改過
  EXPECT_TRUE(sr::fps_change_should_fall_back(60, 0, 60, 5994));
  EXPECT_FALSE(sr::fps_change_should_fall_back(60, 5994, 60, 5994));
}
