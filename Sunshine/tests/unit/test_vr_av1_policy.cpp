/**
 * @file tests/unit/test_vr_av1_policy.cpp
 * @brief §VR-AV1-LOSS：VR 用不用 AV1、AV1 丟幀後怎麼恢復的判斷（src/vr/vr_av1_policy.h）。
 */
#include "../tests_common.h"

#include <src/vr/vr_av1_policy.h>

using vr::av1_recovery_e;

TEST(VrAv1PolicyTest, OffByDefaultMeansNoAv1ForVr) {
  // 已發佈的行為：開關沒開，編碼器再怎麼支援 AV1 也不提供給 VR
  EXPECT_FALSE(vr::av1_allowed(false, 0));
  EXPECT_FALSE(vr::av1_allowed(false, 2));
  EXPECT_FALSE(vr::av1_allowed(false, 3));
}

TEST(VrAv1PolicyTest, EnabledStillNeedsAWorkingEncoder) {
  EXPECT_FALSE(vr::av1_allowed(true, 0));
  EXPECT_FALSE(vr::av1_allowed(true, 1));
  EXPECT_TRUE(vr::av1_allowed(true, 2));
  EXPECT_TRUE(vr::av1_allowed(true, 3));
}

TEST(VrAv1PolicyTest, HevcAndH264KeepTheirRecoveryWhateverTheAv1Policy) {
  for (auto policy : {av1_recovery_e::idr_wait, av1_recovery_e::idr_feed, av1_recovery_e::wave}) {
    // 兩邊都支援 intra → 用波
    EXPECT_TRUE(vr::recovery_intra_for(false, false, true, true, policy));
    // 任一邊不支援 → IDR
    EXPECT_FALSE(vr::recovery_intra_for(false, false, false, true, policy));
    EXPECT_FALSE(vr::recovery_intra_for(false, false, true, false, policy));
    // 不是 AV1 的場次，LOSS 觸發的波不會被換成 IDR
    EXPECT_FALSE(vr::loss_wave_needs_idr(false, policy));
  }
}

TEST(VrAv1PolicyTest, PyroWaveNeverUsesWaves) {
  for (auto policy : {av1_recovery_e::idr_wait, av1_recovery_e::idr_feed, av1_recovery_e::wave}) {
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

TEST(VrAv1PolicyTest, WaveIsTheOldBehaviourKeptForComparison) {
  EXPECT_TRUE(vr::recovery_intra_for(true, false, true, true, av1_recovery_e::wave));
  EXPECT_FALSE(vr::loss_wave_needs_idr(true, av1_recovery_e::wave));
}

TEST(VrAv1PolicyTest, Names) {
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::idr_wait), "idr_wait");
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::idr_feed), "idr_feed");
  EXPECT_STREQ(vr::av1_recovery_name(av1_recovery_e::wave), "wave");
}
