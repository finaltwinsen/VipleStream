/**
 * @file tests/unit/test_vr_fruc_srv.cpp
 * @brief §VR-FRUC-SRV 單元測試：vr_mv_codec 新旗標與 marker、/launch vrSrvFruc 協商、單幀信心與 15s 自動停用邏輯。
 */
#include "../tests_common.h"

#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
  // §REVIEW-1203：vr_fruc_mv.h 要 d3d11.h，只在 Windows 編；codec 與 /launch 協商的測試各平台都跑
  #include <src/platform/windows/vr_fruc_mv.h>
  #include <src/vr/vr_game_mv_job.h>
#endif
#include <src/vr/vr_mv_codec.h>
#include <src/vr/vr_session.h>

namespace {
  std::map<std::string, std::string, std::less<>> split_q(std::string_view q) {
    std::map<std::string, std::string, std::less<>> m;
    size_t pos = 0;
    while (pos <= q.size()) {
      auto amp = q.find('&', pos);
      auto item = q.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
      if (!item.empty()) {
        auto eq = item.find('=');
        m[std::string(item.substr(0, eq))] = eq == std::string_view::npos ? std::string {} : std::string(item.substr(eq + 1));
      }
      if (amp == std::string_view::npos) {
        break;
      }
      pos = amp + 1;
    }
    return m;
  }
}  // namespace

TEST(VrFrucSrvTest, MvCodecPreservesHeadRotAndServerAssistFlags) {
  constexpr uint16_t W = 16;
  constexpr uint16_t H = 8;
  std::vector<int16_t> vx(W * H, 0);
  std::vector<int16_t> vy(W * H, 0);
  vx[3 * W + 4] = 123;
  vy[3 * W + 4] = -77;

  std::vector<uint8_t> comp;
  const uint8_t flags = vr::mv_codec::k_flag_server_assist | vr::mv_codec::k_flag_head_rot_subtracted;
  ASSERT_TRUE(vr::mv_codec::encode_planes(W, H, flags, vx.data(), vy.data(), nullptr, comp));

  vr::mv_codec::decoded_planes_t dec;
  ASSERT_TRUE(vr::mv_codec::decode(comp.data(), comp.size(), dec));
  EXPECT_EQ(dec.hdr.flags, flags);
  EXPECT_EQ(dec.vx[3 * W + 4], 123);
  EXPECT_EQ(dec.vy[3 * W + 4], -77);
  EXPECT_TRUE(dec.depth.empty());
}

TEST(VrFrucSrvTest, FineGrid1Over8CodecRoundTrip) {
  constexpr uint16_t W = 360;
  constexpr uint16_t H = 180;
  std::vector<int16_t> vx(static_cast<size_t>(W) * H, 0);
  std::vector<int16_t> vy(static_cast<size_t>(W) * H, 0);
  vx[10 * W + 25] = 412;
  vy[10 * W + 25] = -189;
  vx[120 * W + 300] = -95;
  vy[120 * W + 300] = 64;

  std::vector<uint8_t> comp;
  const uint8_t flags = vr::mv_codec::k_flag_server_assist | vr::mv_codec::k_flag_head_rot_subtracted;
  ASSERT_TRUE(vr::mv_codec::encode_planes(W, H, flags, vx.data(), vy.data(), nullptr, comp));

  vr::mv_codec::decoded_planes_t dec;
  ASSERT_TRUE(vr::mv_codec::decode(comp.data(), comp.size(), dec));
  EXPECT_EQ(dec.hdr.grid_w, W);
  EXPECT_EQ(dec.hdr.grid_h, H);
  EXPECT_EQ(dec.hdr.flags, flags);
  EXPECT_TRUE(dec.depth.empty());
  EXPECT_EQ(dec.vx[10 * W + 25], 412);
  EXPECT_EQ(dec.vy[10 * W + 25], -189);
  EXPECT_EQ(dec.vx[120 * W + 300], -95);
  EXPECT_EQ(dec.vy[120 * W + 300], 64);
}

TEST(VrFrucSrvTest, HostOffMarkerFormat) {
  const auto m = vr::mv_codec::make_host_off_marker();
  vr::mv_codec::header_t hdr {};
  std::memcpy(&hdr, m.data(), sizeof(hdr));
  EXPECT_EQ(hdr.version, vr::mv_codec::k_version);
  EXPECT_NE(hdr.flags & vr::mv_codec::k_flag_server_assist, 0u);
  EXPECT_NE(hdr.flags & vr::mv_codec::k_flag_host_off, 0u);
  EXPECT_EQ(hdr.grid_w, 0u);
  EXPECT_EQ(hdr.grid_h, 0u);
  EXPECT_EQ(hdr.uncompressed_len, 0u);
}

TEST(VrFrucSrvTest, LaunchParamsSrvFrucRoundTrip) {
  std::map<std::string, std::string, std::less<>> args {
    {"vr", "1"},
    {"vrEye", "1440x1440"},
    {"vrHz", "90"},
    {"vrCodecs", "3"},
    {"vrCaps", "3"},
    {"vrSrvFruc", "1"},
  };
  auto res = vr::parse_launch_params([&args](std::string_view k) -> std::optional<std::string> {
    auto it = args.find(k);
    return it == args.end() ? std::nullopt : std::optional<std::string>(it->second);
  });
  ASSERT_TRUE(res.params.has_value()) << res.error;
  EXPECT_TRUE(res.params->srv_fruc);

  const std::string qs = vr::format_launch_params(*res.params);
  EXPECT_NE(qs.find("&vrSrvFruc=1"), std::string::npos);

  auto m2 = split_q(qs);
  auto res2 = vr::parse_launch_params([&m2](std::string_view k) -> std::optional<std::string> {
    auto it = m2.find(k);
    return it == m2.end() ? std::nullopt : std::optional<std::string>(it->second);
  });
  ASSERT_TRUE(res2.params.has_value());
  EXPECT_EQ(*res.params, *res2.params);

  vr::negotiated_t neg;
  neg.params = *res.params;
  neg.srv_fruc = true;
  const std::string elem = vr::format_session_element(neg);
  EXPECT_NE(elem.find(";vrSrvFruc=1"), std::string::npos);
}

#ifdef _WIN32
TEST(VrFrucSrvTest, ConfidenceAndAutoOffThresholds) {
  using est = platf::dxgi::vr_mv_estimator_t;
  // 低於 24 格動態不觸發整幀退回（避免近靜止畫面雜訊誤判）
  EXPECT_FALSE(est::is_low_confidence_frame(16200, 10, 8, 10 * 256, 10 * 256));
  // 1/8 細網格（64,800 格）下門檻等比放大至 96 格，50 格動態不誤觸退回
  EXPECT_FALSE(est::is_low_confidence_frame(64800, 50, 40, 50 * 256, 50 * 256));
  EXPECT_TRUE(est::is_low_confidence_frame(64800, 120, 45, 120 * 10, 120 * 256));
  // low_ratio >= 0.35 觸發
  EXPECT_TRUE(est::is_low_confidence_frame(16200, 100, 35, 100 * 10, 100 * 256));
  // avg_resid >= 0.06 && avg_speed >= 3.0 觸發
  EXPECT_TRUE(est::is_low_confidence_frame(16200, 100, 5, static_cast<uint32_t>(100 * 0.07 * 256), static_cast<uint32_t>(100 * 3.5 * 256)));
  // 殘差小或低比例低信心 → 正常通過
  EXPECT_FALSE(est::is_low_confidence_frame(16200, 100, 10, static_cast<uint32_t>(100 * 0.02 * 256), static_cast<uint32_t>(100 * 4.0 * 256)));

  EXPECT_DOUBLE_EQ(est::retry_cooldown_secs(1), 60.0);
  EXPECT_DOUBLE_EQ(est::retry_cooldown_secs(2), 180.0);
  EXPECT_DOUBLE_EQ(est::retry_cooldown_secs(3), 300.0);
  EXPECT_DOUBLE_EQ(est::retry_cooldown_secs(5), 300.0);
}

TEST(VrFrucSrvTest, JobLifecycleUninitAndReadyPreserved) {
  platf::dxgi::vr_mv_estimator_t est;
  EXPECT_EQ(est.begin_job(), nullptr);
  est.finish_job(nullptr);

  // 未初始化時對 pending 工作收尾，必須標成 failed（不能留在 pending 讓送影像執行緒白等）
  auto pending_job = std::make_shared<video::vr_game_mv_job_t>();
  EXPECT_EQ(pending_job->state.load(std::memory_order_acquire), video::vr_game_mv_job_t::pending);
  est.finish_job(pending_job);
  EXPECT_EQ(pending_job->state.load(std::memory_order_acquire), video::vr_game_mv_job_t::failed);

  // 已經標成 ready 的工作（例如停用通知），finish_job 不可改動其 state 與 compressed
  auto ready_job = std::make_shared<video::vr_game_mv_job_t>();
  const auto marker = vr::mv_codec::make_host_off_marker();
  ready_job->compressed.assign(marker.begin(), marker.end());
  ready_job->state.store(video::vr_game_mv_job_t::ready, std::memory_order_release);
  est.finish_job(ready_job);
  EXPECT_EQ(ready_job->state.load(std::memory_order_acquire), video::vr_game_mv_job_t::ready);
  EXPECT_EQ(ready_job->compressed.size(), marker.size());
}
#endif  // _WIN32
