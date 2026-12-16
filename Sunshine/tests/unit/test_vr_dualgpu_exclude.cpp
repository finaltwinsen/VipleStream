/**
 * @file tests/unit/test_vr_dualgpu_exclude.cpp
 * @brief Test 2026-12-16 加的兩份清單（src/vr/vr_dualgpu_profiles.h）：「不適合雙卡」（kDualUnsuitable）與
 *        「這個平台無法以 VR 啟動」（kVrUnlaunchable），以及 src/vr/vr_dualgpu_decision.h 的 decide() 怎麼用前者。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <string>

// local imports
#include <src/vr/vr_dualgpu_decision.h>
#include <src/vr/vr_dualgpu_profiles.h>

namespace dg = vr::dualgpu;

namespace {
  constexpr uint32_t kBowling = 898580;
  constexpr uint32_t kHitman = 1659040;
  constexpr uint32_t kEtt = 488310;

  /// 其他條件都成立（雙卡、HEVC、client 解得了兩路）的一場；平台與遊戲由各測試填
  dg::decision_inputs_t ready(uint32_t appid, bool linux_host) {
    dg::decision_inputs_t in;
    in.client_dual = true;
    in.pcvr = true;
    in.hevc = true;
    in.linux_host = linux_host;
    in.windows_runtime_host = !linux_host;
    in.auto_enabled = true;
    in.gpus_ok = true;
    in.gpus_why = "two GeForce GTX 1660 Ti";
    in.steam_appid = appid;
    in.listed = dg::find(appid, linux_host ? dg::platform_e::linux_os : dg::platform_e::windows) != nullptr;
    return in;
  }
}  // namespace

TEST(VrDualGpuExclude, PremiumBowlingIsUnsuitableOnBothPlatforms) {
  for (const dg::platform_e p : {dg::platform_e::linux_os, dg::platform_e::windows}) {
    const dg::excluded_t *e = dg::find_dual_unsuitable(kBowling, p);
    ASSERT_NE(e, nullptr);
    EXPECT_STREQ(e->name, "Premium Bowling");
  }
  // 不在清單的、appid 0
  EXPECT_EQ(dg::find_dual_unsuitable(kEtt, dg::platform_e::linux_os), nullptr);
  EXPECT_EQ(dg::find_dual_unsuitable(0, dg::platform_e::linux_os), nullptr);
  EXPECT_EQ(dg::find_dual_unsuitable(kBowling, dg::platform_e::none), nullptr);
  // HITMAN 是另一份清單，不在這一份
  EXPECT_EQ(dg::find_dual_unsuitable(kHitman, dg::platform_e::linux_os), nullptr);
}

TEST(VrDualGpuExclude, UnsuitableGamesAreNotOnTheWhitelist) {
  // 同一款遊戲不可同時在白名單與「不適合雙卡」（同一個平台）
  for (const dg::excluded_t &e : dg::kDualUnsuitable) {
    for (const dg::platform_e p : {dg::platform_e::linux_os, dg::platform_e::windows}) {
      if ((e.platforms & p) != dg::platform_e::none) {
        EXPECT_EQ(dg::find(e.steam_appid, p), nullptr) << e.name;
      }
    }
  }
}

TEST(VrDualGpuExclude, DecideRefusesUnsuitableGameEvenWhenTheClientForcesIt) {
  for (const bool linux_host : {true, false}) {
    // client 選「啟用」（強制）
    dg::decision_inputs_t on = ready(kBowling, linux_host);
    on.client_mode = dg::client_mode_e::on;
    dg::decision_t d = dg::decide(on);
    EXPECT_FALSE(d.dual) << d.reason;
    EXPECT_NE(d.reason.find(dg::kDualUnsuitablePrefix), std::string::npos) << d.reason;
    EXPECT_NE(d.reason.find("Premium Bowling"), std::string::npos) << d.reason;
    // 頭盔提示（NOTICE 7）的分類：這款遊戲不支援
    EXPECT_EQ(dg::classify_unavailable_reason(d), VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED) << d.reason;

    // 設定開了「不在清單也試用」
    dg::decision_inputs_t trial = ready(kBowling, linux_host);
    trial.try_unlisted = true;
    d = dg::decide(trial);
    EXPECT_FALSE(d.dual) << d.reason;
    EXPECT_NE(d.reason.find(dg::kDualUnsuitablePrefix), std::string::npos) << d.reason;

    // 有失敗紀錄時原因仍是清單（清單在前），提示不會叫使用者去清紀錄
    dg::decision_inputs_t failed = ready(kBowling, linux_host);
    failed.client_mode = dg::client_mode_e::on;
    failed.failed_before = true;
    failed.failed_reason = "captured frames stalled on both eyes (10 s without a new frame)";
    d = dg::decide(failed);
    EXPECT_FALSE(d.dual);
    EXPECT_NE(d.reason.find(dg::kDualUnsuitablePrefix), std::string::npos) << d.reason;
    EXPECT_EQ(dg::classify_unavailable_reason(d), VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED) << d.reason;
  }
}

TEST(VrDualGpuExclude, DecideKeepsEarlierReasonsAndTheDevSwitch) {
  // 排在清單之前的條件照舊先回報（沒有兩張可用的卡時原因是顯示卡，不是清單）
  dg::decision_inputs_t no_gpu = ready(kBowling, true);
  no_gpu.client_mode = dg::client_mode_e::on;
  no_gpu.gpus_ok = false;
  no_gpu.gpus_why = "only one NVIDIA GPU";
  dg::decision_t d = dg::decide(no_gpu);
  EXPECT_FALSE(d.dual);
  EXPECT_EQ(d.reason.find(dg::kDualUnsuitablePrefix), std::string::npos) << d.reason;
  // 開發開關 vr_dual_eye 不受清單限制（改 layer 的人要能重現）
  dg::decision_inputs_t dev = ready(kBowling, true);
  dev.dev_switch = true;
  EXPECT_TRUE(dg::decide(dev).dual);
  // 不在清單的遊戲不受影響：白名單照走、client 強制的照試
  EXPECT_TRUE(dg::decide(ready(kEtt, true)).dual);
  dg::decision_inputs_t other = ready(123456, true);
  other.client_mode = dg::client_mode_e::on;
  EXPECT_TRUE(dg::decide(other).dual);
}

TEST(VrDualGpuExclude, ReasonStringsDoNotCollideWithOtherNoticeClasses) {
  // 原因字串不可含 classify_unavailable_reason() 拿來認其他類別的字，否則頭盔會顯示成「沒有第二張卡」或「先前失敗過」
  for (const dg::excluded_t &e : dg::kDualUnsuitable) {
    const std::string why = dg::dual_unsuitable_reason(e);
    EXPECT_EQ(dg::classify_unavailable_reason(why), VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED) << why;
    for (const char *bad : {"NVIDIA GPU", "different GPUs", "failed before", "vr_dual_gpu is disabled", "PCIe link too narrow"}) {
      EXPECT_EQ(why.find(bad), std::string::npos) << why;
    }
  }
}

TEST(VrDualGpuExclude, HitmanCannotStartInVrOnLinuxOnly) {
  const dg::excluded_t *e = dg::find_vr_unlaunchable(kHitman, dg::platform_e::linux_os);
  ASSERT_NE(e, nullptr);
  EXPECT_STREQ(e->name, "HITMAN World of Assassination");
  const std::string why = dg::vr_unlaunchable_reason(*e);
  EXPECT_NE(why.find("HITMAN World of Assassination"), std::string::npos) << why;
  EXPECT_NE(why.find("cannot start in VR on this host"), std::string::npos) << why;
  // Windows 不在清單（那邊另有 SteamVR 那條路）
  EXPECT_EQ(dg::find_vr_unlaunchable(kHitman, dg::platform_e::windows), nullptr);
  // 別的遊戲、appid 0
  EXPECT_EQ(dg::find_vr_unlaunchable(kBowling, dg::platform_e::linux_os), nullptr);
  EXPECT_EQ(dg::find_vr_unlaunchable(kEtt, dg::platform_e::linux_os), nullptr);
  EXPECT_EQ(dg::find_vr_unlaunchable(0, dg::platform_e::linux_os), nullptr);
  // 這份清單不影響雙卡決策：HITMAN 照一般規則（不在白名單、client 強制時會試）——擋它的是 PRECHECK
  dg::decision_inputs_t in;
  in.client_dual = true;
  in.pcvr = true;
  in.hevc = true;
  in.linux_host = true;
  in.auto_enabled = true;
  in.gpus_ok = true;
  in.steam_appid = kHitman;
  in.client_mode = dg::client_mode_e::on;
  EXPECT_TRUE(dg::decide(in).dual);
}
