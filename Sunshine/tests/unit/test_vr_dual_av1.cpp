/**
 * @file tests/unit/test_vr_dual_av1.cpp
 * @brief Test §VR-DUAL-AV1：雙顯卡 AV1 決策純函式、runtime/negotiate 整合、AV1 雙眼小標頭封裝與惡意輸入防護。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

// local imports
#include <src/nvenc/nvenc_dual_frame.h>
#include <src/vr/vr_av1_policy.h>
#include <src/vr/vr_codec_offer.h>
#include <src/vr/vr_dualgpu_decision.h>
#include <src/vr/vr_dualgpu_negotiate.h>
#include <src/vr/vr_win_runtime_policy.h>

namespace dg = vr::dualgpu;
namespace wr = vr::win_runtime;
namespace co = vr::codec_offer;

namespace {
  dg::dual_av1_inputs_t all_ok() {
    dg::dual_av1_inputs_t in;
    in.client_chose_av1 = true;
    in.capture_supports_av1 = true;
    in.client_cap_dual_av1 = true;
    in.gpu0_av1 = 1;
    in.gpu1_av1 = 1;
    return in;
  }

  wr::decision_inputs_t runtime_base() {
    wr::decision_inputs_t in;
    in.mode_enabled = true;
    in.pcvr = true;
    in.steam_appid = 488310;
    in.game = wr::find_game(488310);
    in.assets_ok = true;
    in.ptx_ok = true;
    return in;
  }

  nvenc::nvenc_encoded_frame pic(std::vector<uint8_t> data, uint64_t idx = 10, bool idr = false) {
    return {std::move(data), idx, idr, false};
  }
}  // namespace

TEST(VrDualAv1, CapabilityBitIsUnique) {
  EXPECT_EQ(VIPLE_VR_CLIENT_CAP_DUAL_AV1, 0x800u);
  const uint32_t others =
    VIPLE_VR_CLIENT_CAP_RECOVERY_INTRA |
    VIPLE_VR_CLIENT_CAP_TRACK_THREAD |
    VIPLE_VR_CLIENT_CAP_GAZE |
    VIPLE_VR_CLIENT_CAP_SKELETON |
    VIPLE_VR_CLIENT_CAP_MULTILINK |
    VIPLE_VR_CLIENT_CAP_GAZE_FOVEA |
    VIPLE_VR_CLIENT_CAP_FOVEA_INSET |
    VIPLE_VR_CLIENT_CAP_FOVEA_TILES |
    VIPLE_VR_CLIENT_CAP_DUAL_TILES |
    VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX |
    VIPLE_VR_CLIENT_CAP_DUAL_MV;
  EXPECT_EQ(VIPLE_VR_CLIENT_CAP_DUAL_AV1 & others, 0u);

  EXPECT_EQ(VIPLE_VR_SERVER_CAP_DUAL_AV1, 0x8000u);
  EXPECT_LE(VIPLE_VR_SERVER_CAP_DUAL_AV1, static_cast<uint32_t>(std::numeric_limits<int32_t>::max()));
  const uint32_t server_others =
    VIPLE_VR_SERVER_CAP_PROTO_V1 |
    VIPLE_VR_SERVER_CAP_PCVR |
    VIPLE_VR_SERVER_CAP_HAPTICS |
    VIPLE_VR_SERVER_CAP_GAZE_UPLINK |
    VIPLE_VR_SERVER_CAP_QP_FOVEATION |
    VIPLE_VR_SERVER_CAP_RECOVERY_INTRA |
    VIPLE_VR_SERVER_CAP_MULTILINK |
    VIPLE_VR_SERVER_CAP_GAZE_FOVEA |
    VIPLE_VR_SERVER_CAP_MIC |
    VIPLE_VR_SERVER_CAP_HOTSPOT_FLAT |
    VIPLE_VR_SERVER_CAP_FLAT_ML |
    VIPLE_VR_SERVER_CAP_HOTSPOT_STATUS |
    VIPLE_VR_SERVER_CAP_FLAT_FRUC_SRV |
    VIPLE_VR_SERVER_CAP_VR_AV1 |
    VIPLE_VR_SERVER_CAP_VR_AV1_HOLD;
  EXPECT_EQ(VIPLE_VR_SERVER_CAP_DUAL_AV1 & server_others, 0u);
}

TEST(VrDualAv1, ServerCapAdvertisementMatrix) {
  auto base = []() {
    dg::dual_av1_server_cap_inputs_t in;
    in.is_windows = true;
    in.av1_allowed = true;
    in.capture_supports_av1 = true;
    in.host_dual_enabled = true;
    in.gpus_usable = true;
    in.gpu0_av1 = 1;
    in.gpu1_av1 = 1;
    in.dual_av1_failed = false;
    return in;
  };
  EXPECT_TRUE(dg::should_advertise_dual_av1(base()));

  auto c = base();
  c.is_windows = false;
  EXPECT_FALSE(dg::should_advertise_dual_av1(c));

  c = base();
  c.av1_allowed = false;
  EXPECT_FALSE(dg::should_advertise_dual_av1(c));

  c = base();
  c.capture_supports_av1 = false;
  EXPECT_FALSE(dg::should_advertise_dual_av1(c));

  c = base();
  c.host_dual_enabled = false;
  EXPECT_FALSE(dg::should_advertise_dual_av1(c));

  c = base();
  c.gpus_usable = false;
  EXPECT_FALSE(dg::should_advertise_dual_av1(c));

  c = base();
  c.dual_av1_failed = true;
  EXPECT_FALSE(dg::should_advertise_dual_av1(c));

  for (const int g0 : {-1, 0, 1}) {
    for (const int g1 : {-1, 0, 1}) {
      c = base();
      c.gpu0_av1 = g0;
      c.gpu1_av1 = g1;
      EXPECT_EQ(dg::should_advertise_dual_av1(c), g0 == 1 && g1 == 1) << "g0=" << g0 << " g1=" << g1;
    }
  }
}

TEST(VrDualAv1, DualAv1FailureRecordDoesNotAffectSingleGpuAv1) {
  dg::dual_av1_failure_log_t failures;
  failures.mark_failed(-1);
  EXPECT_FALSE(failures.has_failed(-1));
  EXPECT_FALSE(failures.any_failed(0, 1));

  // 標記第二張卡在雙卡 AV1 路徑失敗
  failures.mark_failed(1);
  EXPECT_FALSE(failures.has_failed(0));
  EXPECT_TRUE(failures.has_failed(1));
  EXPECT_TRUE(failures.any_failed(0, 1));
  EXPECT_FALSE(failures.any_failed(0, 2));

  // 雙卡 AV1 決策與 /serverinfo 位元宣告皆因雙卡失敗紀錄退回 HEVC
  auto di = all_ok();
  di.dual_av1_failed = failures.any_failed(0, 1);
  const auto dd = dg::decide_dual_av1(di);
  EXPECT_FALSE(dd.use_av1);
  EXPECT_NE(std::string(dd.reason).find("failed earlier"), std::string::npos);

  dg::dual_av1_server_cap_inputs_t sci;
  sci.is_windows = true;
  sci.av1_allowed = true;
  sci.capture_supports_av1 = true;
  sci.host_dual_enabled = true;
  sci.gpus_usable = true;
  sci.gpu0_av1 = 1;
  sci.gpu1_av1 = 1;
  sci.dual_av1_failed = failures.any_failed(0, 1);
  EXPECT_FALSE(dg::should_advertise_dual_av1(sci));

  // 單卡 AV1 決策完全不受雙卡失敗紀錄影響，仍維持可用
  EXPECT_TRUE(vr::av1_allowed(vr::av1_mode_e::automatic, 2, true, true));
  auto single_wi = runtime_base();
  single_wi.dual_eye = false;
  single_wi.hevc = false;
  single_wi.av1 = true;
  single_wi.av1_gpu = 1;
  EXPECT_TRUE(wr::decide(single_wi).use);

  failures.clear();
  EXPECT_FALSE(failures.has_failed(1));
  EXPECT_FALSE(failures.any_failed(0, 1));
}

// §REVIEW-1223 R5-4：開不起來隔一段時間再試，連續幾次都不行才停用；沒有 AV1 的卡不再試
TEST(VrDualAv1, OpenFailureIsRetriedAfterACooldown) {
  using log_t = dg::dual_av1_failure_log_t;
  log_t log;
  const auto t0 = log_t::clock::time_point {} + std::chrono::hours(1);
  auto v = log.mark_failed(1, t0);
  EXPECT_EQ(v.failures, 1);
  EXPECT_FALSE(v.disabled);
  EXPECT_TRUE(log.any_failed(0, 1, t0 + log_t::k_cooldown - std::chrono::seconds(1)));
  EXPECT_FALSE(log.any_failed(0, 1, t0 + log_t::k_cooldown));

  // 冷卻中又失敗（同一場重建編碼器）算同一次
  EXPECT_EQ(log.mark_failed(1, t0 + std::chrono::seconds(5)).failures, 1);

  // 冷卻後連續失敗到上限：停用
  EXPECT_EQ(log.mark_failed(1, t0 + log_t::k_cooldown).failures, 2);
  v = log.mark_failed(1, t0 + 2 * log_t::k_cooldown);
  EXPECT_EQ(v.failures, log_t::k_max_failures);
  EXPECT_TRUE(v.disabled);
  EXPECT_TRUE(log.has_failed(1, t0 + std::chrono::hours(48)));
}

TEST(VrDualAv1, SuccessResetsTheFailureCount) {
  using log_t = dg::dual_av1_failure_log_t;
  log_t log;
  const auto t0 = log_t::clock::time_point {} + std::chrono::hours(1);
  log.mark_failed(1, t0);
  log.mark_failed(1, t0 + log_t::k_cooldown);
  log.mark_ok(1);
  EXPECT_FALSE(log.has_failed(1, t0 + log_t::k_cooldown));
  EXPECT_EQ(log.mark_failed(1, t0 + 2 * log_t::k_cooldown).failures, 1);
}

TEST(VrDualAv1, UnsupportedGpuStaysOff) {
  using log_t = dg::dual_av1_failure_log_t;
  log_t log;
  log.mark_unsupported(1);
  log.mark_ok(1);
  EXPECT_TRUE(log.has_failed(1, log_t::clock::now() + std::chrono::hours(48)));
  EXPECT_FALSE(log.has_failed(0));
}

TEST(VrDualAv1, DecisionMatrixEveryMissingConditionFallsBack) {
  const auto ok = dg::decide_dual_av1(all_ok());
  EXPECT_TRUE(ok.use_av1);
  EXPECT_NE(std::string(ok.reason).find("AV1"), std::string::npos);

  auto c = all_ok();
  c.client_chose_av1 = false;
  EXPECT_FALSE(dg::decide_dual_av1(c).use_av1);

  c = all_ok();
  c.capture_supports_av1 = false;
  EXPECT_FALSE(dg::decide_dual_av1(c).use_av1);

  c = all_ok();
  c.client_cap_dual_av1 = false;
  EXPECT_FALSE(dg::decide_dual_av1(c).use_av1);

  // 第一張或第二張卡明確不支援 (0) 或查不到 (-1) 一律不成立
  for (const int g0 : {-1, 0, 1}) {
    for (const int g1 : {-1, 0, 1}) {
      c = all_ok();
      c.gpu0_av1 = g0;
      c.gpu1_av1 = g1;
      const auto d = dg::decide_dual_av1(c);
      EXPECT_EQ(d.use_av1, g0 == 1 && g1 == 1) << "g0=" << g0 << " g1=" << g1;
      EXPECT_NE(d.reason[0], '\0');
    }
  }
}

TEST(VrDualAv1, DecideAndRuntimePolicyRespectDualAv1Flag) {
  dg::decision_inputs_t in;
  in.pcvr = true;
  in.steam_appid = 488310;
  in.gpus_usable = true;
  in.gpus_suitable = true;
  in.gpus_why = "two GPUs";
  in.auto_all_games = true;
  in.platform_ok = true;
  in.client_dual = false;
  in.hevc = false;
  in.dual_av1 = false;
  // 預設不開 dual_av1：與原本相同，沒有 HEVC 一律不成立
  EXPECT_FALSE(dg::decide(in).dual);

  in.dual_av1 = true;
  EXPECT_TRUE(dg::decide(in).dual);

  // runtime policy：雙卡 AV1 只有在 dual_av1=true 時放行
  auto wi = runtime_base();
  wi.dual_eye = true;
  wi.hevc = false;
  wi.av1 = true;
  wi.av1_gpu = 1;
  wi.dual_av1 = false;
  EXPECT_FALSE(wr::decide(wi).use);
  wi.dual_av1 = true;
  EXPECT_TRUE(wr::decide(wi).use);
}

TEST(VrDualAv1, EvaluateAndResumeAndFallbackToHevc) {
  dg::negotiate_env_t env;
  env.base.pcvr = true;
  env.base.steam_appid = 488310;
  env.base.auto_all_games = true;
  env.base.known_game = true;
  env.base.client_dual = true;
  env.linux_host = false;
  env.query_gpus = []() {
    return dg::pair_state_t {true, true, "two GPUs"};
  };
  env.query_runtime_codec = [](bool hevc, bool dual_av1) {
    auto wi = runtime_base();
    wi.dual_eye = true;
    wi.hevc = hevc;
    wi.av1 = !hevc;
    wi.av1_gpu = 1;
    wi.dual_av1 = dual_av1;
    return wr::decide(wi);
  };

  // 雙卡 AV1 成立
  const auto av1_res = dg::evaluate(env, false, true);
  EXPECT_TRUE(av1_res.decision.dual);
  EXPECT_TRUE(dg::dual_if_hevc(env, av1_res));

  // 雙卡 AV1 不成立時，走既有 HEVC 雙卡路徑（不退成單卡）
  const auto av1_no = dg::evaluate(env, false, false);
  EXPECT_FALSE(av1_no.decision.dual);
  const auto hevc_res = dg::evaluate(env, true, false);
  EXPECT_TRUE(hevc_res.decision.dual);
  EXPECT_TRUE(co::switch_to_hevc(VIPLE_VR_CODEC_AV1, VIPLE_VR_CODEC_HEVC, true, dg::dual_if_hevc(env, hevc_res)));

  // /resume：若保持雙卡 AV1 則不應發警告
  bool warn = true;
  auto res = dg::resume_decision({true, 0}, env.base, false, &warn, true);
  EXPECT_TRUE(res.dual);
  EXPECT_FALSE(warn);

  // /resume：若條件都不成立則警告
  env.base.client_dual = false;
  res = dg::resume_decision({true, 0}, env.base, false, &warn, false);
  EXPECT_FALSE(res.dual);
  EXPECT_TRUE(warn);
}

TEST(VrDualAv1, HeaderAndJoinRoundtripAndRejectsBadInputs) {
  const std::vector<uint8_t> left {0x12, 0x00, 0x0A, 0x0B, 0x0C};
  const std::vector<uint8_t> right {0x12, 0x00, 0x22};
  const auto f = nvenc::join_dual_av1_frame(pic(left, 99, true), pic(right, 99, true));
  EXPECT_EQ(f.frame_index, 99u);
  EXPECT_TRUE(f.idr);
  ASSERT_EQ(f.data.size(), VIPLE_VR_DUAL_AV1_HEADER_SIZE + left.size() + right.size());

  uint32_t l = 0, r = 0;
  ASSERT_EQ(viple_vr_dual_av1_parse_header(f.data.data(), static_cast<uint32_t>(f.data.size()), &l, &r), 1);
  EXPECT_EQ(l, left.size());
  EXPECT_EQ(r, right.size());
  EXPECT_EQ(std::vector<uint8_t>(f.data.begin() + VIPLE_VR_DUAL_AV1_HEADER_SIZE,
                                 f.data.begin() + VIPLE_VR_DUAL_AV1_HEADER_SIZE + l),
            left);
  EXPECT_EQ(std::vector<uint8_t>(f.data.begin() + VIPLE_VR_DUAL_AV1_HEADER_SIZE + l, f.data.end()), right);

  // 兩眼狀態不一致或為空一律拒絕
  EXPECT_TRUE(nvenc::join_dual_av1_frame(pic({}, 1, true), pic(right, 1, true)).data.empty());
  EXPECT_TRUE(nvenc::join_dual_av1_frame(pic(left, 1, true), pic({}, 1, true)).data.empty());
  EXPECT_TRUE(nvenc::join_dual_av1_frame(pic(left, 1, true), pic(right, 2, true)).data.empty());
  EXPECT_TRUE(nvenc::join_dual_av1_frame(pic(left, 1, true), pic(right, 1, false)).data.empty());

  // 惡意標頭
  EXPECT_EQ(viple_vr_dual_av1_parse_header(nullptr, 20, &l, &r), 0);
  EXPECT_EQ(viple_vr_dual_av1_parse_header(f.data.data(), VIPLE_VR_DUAL_AV1_HEADER_SIZE, &l, &r), 0);
  {
    auto bad = f.data;
    bad[0] = 'X';
    EXPECT_EQ(viple_vr_dual_av1_parse_header(bad.data(), static_cast<uint32_t>(bad.size()), &l, &r), 0);
  }
  {
    auto bad = f.data;
    bad[4] = 2;  // version 錯
    EXPECT_EQ(viple_vr_dual_av1_parse_header(bad.data(), static_cast<uint32_t>(bad.size()), &l, &r), 0);
  }
  {
    auto bad = f.data;
    bad[5] = 1;  // reserved 非 0
    EXPECT_EQ(viple_vr_dual_av1_parse_header(bad.data(), static_cast<uint32_t>(bad.size()), &l, &r), 0);
  }
  {
    auto bad = f.data;
    viple_vr_dual_av1_put_header(bad.data(), 0);  // 左眼 0 長度
    EXPECT_EQ(viple_vr_dual_av1_parse_header(bad.data(), static_cast<uint32_t>(bad.size()), &l, &r), 0);
  }
  {
    auto bad = f.data;
    viple_vr_dual_av1_put_header(bad.data(), static_cast<uint32_t>(left.size() + right.size()));  // 右眼 0 長度
    EXPECT_EQ(viple_vr_dual_av1_parse_header(bad.data(), static_cast<uint32_t>(bad.size()), &l, &r), 0);
  }
  {
    auto bad = f.data;
    viple_vr_dual_av1_put_header(bad.data(), 0xFFFFFFFFu);  // 超界
    EXPECT_EQ(viple_vr_dual_av1_parse_header(bad.data(), static_cast<uint32_t>(bad.size()), &l, &r), 0);
  }
  {
    // 超過 VIPLE_VR_DUAL_AV1_MAX_EYE_BYTES
    unsigned char hdr[VIPLE_VR_DUAL_AV1_HEADER_SIZE];
    viple_vr_dual_av1_put_header(hdr, VIPLE_VR_DUAL_AV1_MAX_EYE_BYTES + 1u);
    EXPECT_EQ(viple_vr_dual_av1_parse_header(hdr, VIPLE_VR_DUAL_AV1_MAX_EYE_BYTES + 64u, &l, &r), 0);
  }

  // HEVC 既有 13 B trailer 格式維持不變
  const std::vector<uint8_t> hl {0, 0, 0, 1, 2, 3};
  const std::vector<uint8_t> hr {0, 0, 0, 1, 9};
  const auto hf = nvenc::join_dual_frame(pic(hl, 7, false), pic(hr, 7, false));
  ASSERT_EQ(hf.data.size(), hl.size() + hr.size() + VIPLE_VR_DUAL_TRAILER_SIZE);
  EXPECT_EQ(viple_vr_dual_left_len(hf.data.data(), static_cast<uint32_t>(hf.data.size())), hl.size());
}
