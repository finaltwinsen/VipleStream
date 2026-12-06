/**
 * @file tests/unit/test_vr_av1_policy.cpp
 * @brief §VR-AV1-LOSS：VR 用不用 AV1、AV1 丟幀後怎麼恢復的判斷（src/vr/vr_av1_policy.h）。
 */
#include "../tests_common.h"

#include <src/vr/vr_av1_policy.h>

using vr::av1_recovery_e;

TEST(VrAv1PolicyTest, OffByDefaultMeansNoAv1ForVr) {
  // 已發佈的行為：開關沒開，編碼器再怎麼支援 AV1 也不提供給 VR
  EXPECT_FALSE(vr::av1_allowed(false, 0, true));
  EXPECT_FALSE(vr::av1_allowed(false, 2, true));
  EXPECT_FALSE(vr::av1_allowed(false, 3, true));
}

TEST(VrAv1PolicyTest, EnabledStillNeedsAWorkingEncoder) {
  EXPECT_FALSE(vr::av1_allowed(true, 0, true));
  EXPECT_FALSE(vr::av1_allowed(true, 1, true));
  EXPECT_TRUE(vr::av1_allowed(true, 2, true));
  EXPECT_TRUE(vr::av1_allowed(true, 3, true));
}

TEST(VrAv1PolicyTest, NeverOfferedWhereTheVrCaptureCannotTakeAv1) {
  // Linux 的 VR 擷取只收 H.264 與 HEVC：開關開了、顯示卡也編得出 AV1，一樣不宣告、不協商
  EXPECT_FALSE(vr::av1_allowed(true, 2, false));
  EXPECT_FALSE(vr::av1_allowed(true, 3, false));
#ifdef _WIN32
  EXPECT_TRUE(vr::av1_capture_supported);
#else
  EXPECT_FALSE(vr::av1_capture_supported);
#endif
}

TEST(VrAv1PolicyTest, HevcAndH264KeepTheirRecoveryWhateverTheAv1Policy) {
  for (auto policy : {av1_recovery_e::idr_wait, av1_recovery_e::idr_feed, av1_recovery_e::idr_hold, av1_recovery_e::wave}) {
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
  for (auto policy : {av1_recovery_e::idr_wait, av1_recovery_e::idr_feed, av1_recovery_e::idr_hold, av1_recovery_e::wave}) {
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

TEST(VrAv1PolicyTest, WaveIsTheOldBehaviourKeptForComparison) {
  EXPECT_TRUE(vr::recovery_intra_for(true, false, true, true, av1_recovery_e::wave));
  EXPECT_FALSE(vr::loss_wave_needs_idr(true, av1_recovery_e::wave));
}

// 設定鍵沒寫時用 idr_hold：協商成 AV1 而且雙方都支援 intra 恢復的場次會帶 lossHold=1。
// VR 的 AV1 本身仍要 vr_av1 = enabled 才會協商出來（av1_allowed），所以預設設定下的 HEVC 場次不受影響
TEST(VrAv1PolicyTest, DefaultRecoveryHoldsFramesUntilTheKeyFrame) {
  EXPECT_EQ(vr::av1_recovery_default, av1_recovery_e::idr_hold);
  EXPECT_TRUE(vr::loss_hold_for(true, true, vr::av1_recovery_default));
  EXPECT_TRUE(vr::loss_wave_needs_idr(true, vr::av1_recovery_default));
  EXPECT_FALSE(vr::loss_hold_for(false, true, vr::av1_recovery_default));
  EXPECT_FALSE(vr::loss_wave_needs_idr(false, vr::av1_recovery_default));
  EXPECT_FALSE(vr::av1_allowed(false, 3, true));
}

TEST(VrAv1PolicyTest, Names) {
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::idr_wait), "idr_wait");
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::idr_feed), "idr_feed");
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::idr_hold), "idr_hold");
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::wave), "wave");
}
