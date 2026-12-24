/**
 * @file tests/unit/test_vr_av1_policy.cpp
 * @brief §VR-AV1-DEFAULT／§VR-AV1-LOSS：VR 用不用 AV1、AV1 丟幀後怎麼恢復的判斷（src/vr/vr_av1_policy.h）。
 */
#include "../tests_common.h"

#include <src/vr/vr_av1_policy.h>

using vr::av1_mode_e;
using vr::av1_recovery_e;

namespace {
  constexpr uint32_t kOldCap = VIPLE_VR_SERVER_CAP_VR_AV1;
  constexpr uint32_t kHoldCap = VIPLE_VR_SERVER_CAP_VR_AV1_HOLD;
  constexpr av1_mode_e kModes[] = {av1_mode_e::automatic, av1_mode_e::enabled, av1_mode_e::disabled};
}  // namespace

// 使用者的決定（2026-12-17）：一張卡的 VR 預設用 AV1。預設值被改回去時這裡要失敗
TEST(VrAv1PolicyTest, AutoIsTheDefaultAndUsesAv1) {
  EXPECT_EQ(vr::av1_mode_default, av1_mode_e::automatic);
  EXPECT_TRUE(vr::av1_allowed(vr::av1_mode_default, 2, true, true));
  EXPECT_TRUE(vr::av1_allowed(vr::av1_mode_default, 3, true, true));
  // 預設只宣告新位元：2.0.417 的頭盔認得舊位元卻不會停送
  EXPECT_EQ(vr::av1_server_caps(vr::av1_mode_default, true), kHoldCap);
}

// 每一種組合：設定 × 編碼器探測結果 × 是不是 NVENC × 擷取收不收
TEST(VrAv1PolicyTest, EveryCombination) {
  for (const auto mode : kModes) {
    for (const int av1_mode : {0, 1, 2, 3}) {
      for (const bool nvenc : {false, true}) {
        for (const bool capture : {false, true}) {
          const bool expected = mode != av1_mode_e::disabled && av1_mode >= 2 && nvenc && capture;
          const bool allowed = vr::av1_allowed(mode, av1_mode, nvenc, capture);
          EXPECT_EQ(allowed, expected) << vr::av1_mode_name(mode) << " av1_mode=" << av1_mode << " nvenc=" << nvenc << " capture=" << capture;
          const uint32_t caps = vr::av1_server_caps(mode, allowed);
          EXPECT_EQ((caps & kHoldCap) != 0, expected);
          // 舊位元只在明寫 enabled 時
          EXPECT_EQ((caps & kOldCap) != 0, expected && mode == av1_mode_e::enabled);
          EXPECT_EQ(caps & ~(kOldCap | kHoldCap), 0u);
        }
      }
    }
  }
}

TEST(VrAv1PolicyTest, Caps) {
  EXPECT_EQ(kOldCap, 0x2000u);
  EXPECT_EQ(kHoldCap, 0x4000u);
  EXPECT_EQ(vr::av1_server_caps(av1_mode_e::automatic, true), 0x4000u);
  EXPECT_EQ(vr::av1_server_caps(av1_mode_e::enabled, true), 0x6000u);
  for (const auto mode : kModes) {
    EXPECT_EQ(vr::av1_server_caps(mode, false), 0u);
  }
}

// 2.1.27 以前 vr_av1 是開／關兩態：舊設定檔的每一種寫法都要照舊認得
TEST(VrAv1PolicyTest, ModeFromString) {
  EXPECT_EQ(vr::av1_mode_from_string("auto"), av1_mode_e::automatic);
  EXPECT_EQ(vr::av1_mode_from_string("Auto"), av1_mode_e::automatic);
  for (const char *on : {"enabled", "enable", "true", "yes", "on", "1", "Enabled", "TRUE", "\"enabled\"", "\"1\""}) {
    EXPECT_EQ(vr::av1_mode_from_string(on), av1_mode_e::enabled) << on;
  }
  for (const char *off : {"disabled", "disable", "false", "no", "off", "0", "Disabled", "OFF", "\"disabled\""}) {
    EXPECT_EQ(vr::av1_mode_from_string(off), av1_mode_e::disabled) << off;
  }
  for (const char *bad : {"", "\"", "\"\"", "2", "10", "disabled1", "automatic", "av1", " auto"}) {
    EXPECT_FALSE(vr::av1_mode_from_string(bad).has_value()) << bad;
  }
}

TEST(VrAv1PolicyTest, ModeNamesRoundTrip) {
  for (const auto mode : kModes) {
    EXPECT_EQ(vr::av1_mode_from_string(vr::av1_mode_name(mode)), mode);
  }
}

TEST(VrAv1PolicyTest, NeverOfferedWhereTheVrCaptureCannotTakeAv1) {
  // Linux 的 VR 擷取只收 H.264 與 HEVC：設定明寫 enabled、顯示卡也編得出 AV1，一樣不宣告、不協商
  EXPECT_FALSE(vr::av1_allowed(av1_mode_e::enabled, 3, true, false));
#ifdef _WIN32
  EXPECT_TRUE(vr::av1_capture_supported);
#else
  EXPECT_FALSE(vr::av1_capture_supported);
#endif
}

TEST(VrAv1PolicyTest, HevcAndH264KeepTheirRecoveryWhateverTheAv1Policy) {
  for (auto policy : {av1_recovery_e::idr_wait, av1_recovery_e::idr_feed, av1_recovery_e::idr_hold, av1_recovery_e::rfi_hold, av1_recovery_e::wave}) {
    // 兩邊都支援 intra → 用波
    EXPECT_TRUE(vr::recovery_intra_for(false, false, true, true, policy));
    // 任一邊不支援 → IDR
    EXPECT_FALSE(vr::recovery_intra_for(false, false, false, true, policy));
    EXPECT_FALSE(vr::recovery_intra_for(false, false, true, false, policy));
    // 不是 AV1 的場次，LOSS 觸發的波不會被換成 IDR，也不要 client 停送
    EXPECT_FALSE(vr::loss_wave_needs_idr(false, policy));
    EXPECT_FALSE(vr::loss_hold_for(false, true, policy));
  }
}

TEST(VrAv1PolicyTest, PyroWaveNeverUsesWaves) {
  for (auto policy : {av1_recovery_e::idr_wait, av1_recovery_e::idr_feed, av1_recovery_e::idr_hold, av1_recovery_e::rfi_hold, av1_recovery_e::wave}) {
    EXPECT_FALSE(vr::recovery_intra_for(false, true, true, true, policy));
  }
}

TEST(VrAv1PolicyTest, IdrWaitNegotiatesIdrRecovery) {
  // client 照 recovery=idr 的規則：丟幀後停送到 IDR
  EXPECT_FALSE(vr::recovery_intra_for(true, false, true, true, av1_recovery_e::idr_wait));
  // 萬一有 client 不照協商走、仍然回報 LOSS，編碼端一樣給 IDR
  EXPECT_TRUE(vr::loss_wave_needs_idr(true, av1_recovery_e::idr_wait));
}

TEST(VrAv1PolicyTest, IdrFeedKeepsIntraNegotiationButSendsAnIdr) {
  // 2.0.417 的行為：協商 recovery=intra，LOSS 一律換成 IDR
  EXPECT_TRUE(vr::recovery_intra_for(true, false, true, true, av1_recovery_e::idr_feed));
  EXPECT_TRUE(vr::loss_wave_needs_idr(true, av1_recovery_e::idr_feed));
  // client 或編碼器不支援 intra 時，本來就是 IDR
  EXPECT_FALSE(vr::recovery_intra_for(true, false, false, true, av1_recovery_e::idr_feed));
  EXPECT_FALSE(vr::recovery_intra_for(true, false, true, false, av1_recovery_e::idr_feed));
}

TEST(VrAv1PolicyTest, IdrHoldKeepsTheLossProtocolAndTellsTheClientToHold) {
  // LOSS 協定照用（recovery=intra）、LOSS 換成 IDR，協商回應另帶 lossHold=1
  EXPECT_TRUE(vr::recovery_intra_for(true, false, true, true, av1_recovery_e::idr_hold));
  EXPECT_TRUE(vr::loss_wave_needs_idr(true, av1_recovery_e::idr_hold));
  EXPECT_TRUE(vr::loss_hold_for(true, true, av1_recovery_e::idr_hold));
  // 這一場沒有協商成 recovery=intra（client 或編碼器不支援）：本來就是等 IDR，不必再帶
  EXPECT_FALSE(vr::loss_hold_for(true, false, av1_recovery_e::idr_hold));
  // 其他政策都不帶
  EXPECT_FALSE(vr::loss_hold_for(true, true, av1_recovery_e::idr_feed));
  EXPECT_FALSE(vr::loss_hold_for(true, true, av1_recovery_e::wave));
  EXPECT_FALSE(vr::loss_hold_for(true, false, av1_recovery_e::idr_wait));
}

// §VR-AV1-RFI：不認得恢復幀的 client 拿到的協商結果要和 idr_hold 完全一樣（丟幀 → IDR）
TEST(VrAv1PolicyTest, RfiHoldIsIdrHoldUnlessTheClientKnowsTheRecoveryFrame) {
  EXPECT_TRUE(vr::recovery_intra_for(true, false, true, true, av1_recovery_e::rfi_hold));
  EXPECT_TRUE(vr::loss_wave_needs_idr(true, av1_recovery_e::rfi_hold));
  EXPECT_TRUE(vr::loss_hold_for(true, true, av1_recovery_e::rfi_hold));
  EXPECT_FALSE(vr::hold_rfi_for(true, false, av1_recovery_e::rfi_hold));
  EXPECT_TRUE(vr::hold_rfi_for(true, true, av1_recovery_e::rfi_hold));
  // 沒有停送的場次不用：缺參考的幀會進解碼器
  EXPECT_FALSE(vr::hold_rfi_for(false, true, av1_recovery_e::rfi_hold));
  // 其他政策（包括預設）就算 client 宣告了也不用
  for (auto policy : {av1_recovery_e::idr_wait, av1_recovery_e::idr_feed, av1_recovery_e::idr_hold, av1_recovery_e::wave}) {
    EXPECT_FALSE(vr::hold_rfi_for(true, true, policy));
  }
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::rfi_hold), "rfi_hold");
}

TEST(VrAv1PolicyTest, WaveIsTheOldBehaviourKeptForComparison) {
  EXPECT_TRUE(vr::recovery_intra_for(true, false, true, true, av1_recovery_e::wave));
  EXPECT_FALSE(vr::loss_wave_needs_idr(true, av1_recovery_e::wave));
}

// 設定鍵沒寫時用 rfi_hold：協商成 AV1 而且雙方都支援 intra 恢復的場次會帶 lossHold=1，認得恢復幀的 client 再加 holdRfi=1。
// HEVC 的場次（雙顯卡、Linux 主機、使用者選了 HEVC）不受影響
TEST(VrAv1PolicyTest, DefaultRecoveryHoldsFramesUntilTheRecoveryFrame) {
  EXPECT_EQ(vr::av1_recovery_default, av1_recovery_e::rfi_hold);
  EXPECT_TRUE(vr::hold_rfi_for(true, true, vr::av1_recovery_default));
  EXPECT_FALSE(vr::hold_rfi_for(true, false, vr::av1_recovery_default));
  EXPECT_TRUE(vr::loss_hold_for(true, true, vr::av1_recovery_default));
  EXPECT_TRUE(vr::loss_wave_needs_idr(true, vr::av1_recovery_default));
  EXPECT_FALSE(vr::loss_hold_for(false, true, vr::av1_recovery_default));
  EXPECT_FALSE(vr::loss_wave_needs_idr(false, vr::av1_recovery_default));
}

TEST(VrAv1PolicyTest, Names) {
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::idr_wait), "idr_wait");
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::idr_feed), "idr_feed");
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::idr_hold), "idr_hold");
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::wave), "wave");
}
