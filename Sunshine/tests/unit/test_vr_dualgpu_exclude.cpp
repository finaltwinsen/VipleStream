/**
 * @file tests/unit/test_vr_dualgpu_exclude.cpp
 * @brief Test §DUAL-RULES（2026-12-17）：「啟用」時誰都不能否決——每一種建議類條件（窄 PCIe、過熱、型號不同、效能比低、記憶體少、
 *        沒有已知設定、各種效能與故障注入紀錄）都要得到兩張卡；每一種做不到的條件都要得到一張卡與正確的代碼。
 *        整條走 src/vr/vr_dualgpu_negotiate.h 的 evaluate()（/launch 用的同一個函式），系統查詢換成假的。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <string>
#include <vector>

// local imports
#include <src/vr/vr_dualgpu_negotiate.h>
#include <src/vr/vr_dualgpu_profiles.h>
#include <tools/linux_vr/common/viple_vr_ipc_proto.h>

namespace dg = vr::dualgpu;
namespace vc = vr::compat;
namespace wr = vr::win_runtime;

namespace {
  constexpr uint32_t kUnknownGame = 999999;  ///< 沒有已知設定、也不在 Windows 的遊戲表
  constexpr uint32_t kEtt = 488310;  ///< 有已知設定
  constexpr const char *kVer = "2.1.28";

  dg::gpu_info_t gpu(const char *name, double gib, uint32_t cores, uint32_t mhz, uint32_t pcie_gen = 3, uint32_t pcie_width = 8) {
    dg::gpu_info_t g;
    g.name = name;
    g.vram_bytes = (uint64_t) (gib * (double) (1ull << 30));
    g.cores = cores;
    g.max_clock_mhz = mhz;
    g.pcie_max_gen = g.pcie_narrowest_gen = pcie_gen;
    g.pcie_max_width = g.pcie_narrowest_width = pcie_width;
    g.hevc_encoder = dg::hevc_enc_e::yes;
    return g;
  }

  dg::pair_state_t pair(const dg::gpu_info_t &a, const dg::gpu_info_t &b) {
    std::string why;
    const bool ok = dg::pair_ok(a, b, &why);
    return dg::evaluate_pair(true, &a, &b, ok, why);
  }

  const dg::gpu_info_t kCard = gpu("GeForce GTX 1660 Ti", 6, 1536, 2100);

  /// 一場 /launch 的假環境：預設每一項都成立
  struct host_t {
    bool linux_host = true;
    dg::client_mode_e mode = dg::client_mode_e::on;
    uint32_t appid = kUnknownGame;
    bool auto_all_games = viple_vr_ipc::kAutoDualAllGames;  ///< 預設＝出貨的值
    bool client_dual = true;
    bool pcvr = true;
    bool hevc = true;
    bool dev_switch = false;
    std::string host_disabled;
    dg::pair_state_t gpus = pair(kCard, kCard);
    wr::decision_t runtime {true, "ok"};
    vc::game_record_t record;
    int gpu_queries = 0;
    int runtime_queries = 0;
    wr::decision_t linux_game {true, "ok"};  ///< Linux 的反作弊檢查（§AUTO-ALL）
    int linux_game_queries = 0;

    dg::negotiate_env_t env() {
      dg::negotiate_env_t e;
      e.base.client_dual = client_dual;
      e.base.client_mode = mode;
      e.base.pcvr = pcvr;
      e.base.dev_switch = dev_switch;
      e.base.host_disabled = host_disabled;
      e.base.steam_appid = appid;
      e.base.auto_all_games = auto_all_games;
      e.base.known_game = dg::find(appid, linux_host ? dg::platform_e::linux_os : dg::platform_e::windows) != nullptr;
      e.linux_host = linux_host;
      e.records = {&record, "100", kVer, false};
      e.query_gpus = [this]() {
        ++gpu_queries;
        return gpus;
      };
      if (!linux_host) {
        e.query_runtime = [this](bool) {
          ++runtime_queries;
          return runtime;
        };
      } else {
        e.query_linux_game = [this]() {
          ++linux_game_queries;
          return linux_game;
        };
      }
      return e;
    }

    dg::decision_t run() {
      return dg::evaluate(env(), hevc).decision;
    }
  };

  void expect_dual(const dg::decision_t &d, const std::string &what) {
    EXPECT_TRUE(d.dual) << what << ": " << d.reason_text;
    EXPECT_EQ(d.code, 0) << what;
  }

  void expect_single(const dg::decision_t &d, int code, const std::string &what) {
    EXPECT_FALSE(d.dual) << what;
    EXPECT_EQ((int) d.code, code) << what << ": " << d.reason_text;
    EXPECT_FALSE(d.reason_text.empty()) << what;
  }

  struct advice_t {
    const char *what;
    dg::pair_state_t pair;
  };

  /// 「不合適」但不是做不到的顯示卡組合
  std::vector<advice_t> advisory_pairs() {
    return {
      {"narrow PCIe", pair(kCard, gpu("GeForce GTX 1660 Ti", 6, 1536, 2100, 2, 4))},
      {"different models, low speed ratio", pair(gpu("GeForce RTX 5060 Ti", 16, 4608, 3090), kCard)},
      {"different models, driver reports no core count", pair(gpu("A", 8, 0, 2000), gpu("B", 8, 0, 2000))},
      {"little video memory", pair(gpu("A", 3, 1536, 1800), gpu("A", 3, 1536, 1800))},
      {"little video memory and narrow PCIe", pair(gpu("A", 3, 1536, 1800, 1, 1), gpu("A", 3, 1536, 1800, 1, 1))},
    };
  }

  void fail(vc::game_record_t &r, vc::step_e s, const char *check, const std::string &reason = "x", const char *ver = kVer, int times = 1) {
    for (int i = 0; i < times; ++i) {
      vc::note_failure(r, s, "100", reason, check, ver, 10 + i);
    }
  }
}  // namespace

// ── 「啟用」：建議類條件一律照用兩張卡 ────────────────────────────────────

TEST(VrDualGpuForcedOn, AdvisoryGpuConditionsNeverVeto) {
  for (const bool linux_host : {true, false}) {
    for (const uint32_t appid : {kUnknownGame, kEtt}) {
      for (const bool all_games : {false, true}) {  // 「啟用」不受 auto_all_games 影響
        for (const advice_t &a : advisory_pairs()) {
          ASSERT_TRUE(a.pair.usable) << a.what;
          ASSERT_FALSE(a.pair.suitable) << a.what;
          host_t h;
          h.linux_host = linux_host;
          h.appid = appid;
          h.auto_all_games = all_games;
          h.gpus = a.pair;
          const auto on = h.run();
          expect_dual(on, a.what);
          EXPECT_NE(on.reason_text.find("automatic would not"), std::string::npos) << on.reason_text;  // log 說得出為什麼自動不會用
          // 同一個組合選「自動」：一張卡、原因 PAIR
          h.mode = dg::client_mode_e::automatic;
          expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_PAIR, a.what);
        }
      }
    }
  }
}

TEST(VrDualGpuForcedOn, NoGameListCanVeto) {
  // 原本「不適合雙卡」、「無法以 VR 啟動」、「Windows 拒絕」三份清單上的遊戲
  for (const uint32_t appid : {898580u, 327140u, 805550u, 3063750u, 810500u, 391220u, 1659040u, 546560u, kUnknownGame, kEtt}) {
    for (const bool linux_host : {true, false}) {
      host_t h;
      h.linux_host = linux_host;
      h.appid = appid;
      expect_dual(h.run(), std::to_string(appid));
    }
  }
}

TEST(VrDualGpuForcedOn, RetriesEveryFailureThatIsNotAGameThatCannotStart) {
  // 記在一卡一眼的每一種失敗，就算連續好幾次、就算是同一個 server 版本
  for (const char *check : {"dual_slower", "dual_not_splitting", "dual_overheat", "legacy", "dual_degraded", "dual_not_split", "second_gpu", "frames_stalled",
                            "no_first_frame", "black_frames", "dual_inconsistent", "game_exited_early", "some_future_check"}) {
    for (const vc::step_e step : {vc::step_e::dual, vc::step_e::runtime}) {
      host_t h;
      fail(h.record, step, check, "x", kVer, 3);
      expect_dual(h.run(), check);
    }
  }
  // 開發用故障注入留下的
  host_t h;
  fail(h.record, vc::step_e::dual, "second_gpu", "second GPU failed: simulated Xid on GPU 1 (development fault injection)");
  expect_dual(h.run(), "fault injection");
}

TEST(VrDualGpuForcedOn, OnlyAGameThatCannotStartBlocksAndOnlyOnThatServerVersion) {
  for (const char *check : {"shim", "shim_scan", "hello_timeout", "game_exited"}) {
    const vc::step_e step = std::string(check) == "game_exited" ? vc::step_e::dual : vc::step_e::runtime;
    host_t h;
    fail(h.record, step, check);
    expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE, check);
    EXPECT_NE(h.run().reason_text.find("clear it on the web UI"), std::string::npos);
    // 更新 server 之後自動再試一次
    host_t newer;
    fail(newer.record, step, check, "x", "2.1.27");
    expect_dual(newer.run(), std::string(check) + " on another server version");
    // 遊戲更新也再試
    vc::game_record_t old_build = h.record;
    old_build.buildid = "99";
    host_t b;
    b.record = old_build;
    expect_dual(b.run(), std::string(check) + " on another build");
  }
  // 開場前的介面掃描：這款遊戲不支援
  host_t s;
  s.record.buildid = "100";
  s.record.scan = {"100", kVer, "unsupported", "IVRSystem_026", 1};
  expect_single(s.run(), VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED, "interface scan");
}

// ── 做不到的條件：一張卡，而且代碼正確 ────────────────────────────────────

TEST(VrDualGpuForcedOn, HardConditionsGiveOneGpuAndTheRightCode) {
  for (const dg::client_mode_e mode : {dg::client_mode_e::on, dg::client_mode_e::automatic}) {
    const std::string m = dg::client_mode_name(mode);
    auto with = [&](auto &&change) {
      host_t h;
      h.mode = mode;
      h.auto_all_games = true;
      h.linux_host = false;
      change(h);
      return h.run();
    };
    expect_dual(with([](host_t &) {}), m + " baseline");
    expect_single(with([](host_t &h) { h.pcvr = false; }), VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, m + " not PCVR");
    expect_single(with([](host_t &h) { h.client_dual = false; }), VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER, m + " client decoder");
    expect_single(with([](host_t &h) { h.hevc = false; }), VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, m + " codec");
    expect_single(with([](host_t &h) { h.host_disabled = "vr_dual_gpu is disabled"; }), VIPLE_VR_DUAL_UNAVAIL_DISABLED, m + " host setting");
    expect_single(with([](host_t &h) { h.appid = 0; }), VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, m + " no Steam appid");
    expect_single(with([](host_t &h) { h.gpus = dg::evaluate_pair(true, nullptr, nullptr, false, "only 1 NVIDIA GPU"); }), VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU, m + " one GPU");
    expect_single(with([](host_t &h) { h.gpus = dg::evaluate_pair(false, &kCard, &kCard, true, ""); }), VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU, m + " no NVML");
    expect_single(with([](host_t &h) {
                    dg::gpu_info_t no_hevc = kCard;
                    no_hevc.hevc_encoder = dg::hevc_enc_e::no;
                    h.gpus = pair(kCard, no_hevc);
                  }),
                  VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU, m + " no HEVC encoder");
    // Windows 的平台拒絕：代碼原樣轉出
    for (const uint8_t code : {VIPLE_VR_DUAL_UNAVAIL_CLOSE_STEAMVR, VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT, VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION}) {
      expect_single(with([&](host_t &h) { h.runtime = {false, "refused", code}; }), code, m + " platform");
    }
  }
  // 「關閉」：什麼都成立也是一張，原因是使用者自己選的
  for (const bool linux_host : {true, false}) {
    host_t h;
    h.linux_host = linux_host;
    h.mode = dg::client_mode_e::off;
    h.client_dual = false;  // 選「關閉」的 client 也不提兩路解碼：說「關閉」，不說「解不了」
    expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF, "off");
    EXPECT_EQ(h.gpu_queries, 0);
    EXPECT_EQ(h.runtime_queries, 0);
  }
}

TEST(VrDualGpuForcedOn, UnknownEncoderCapabilityIsUsed) {
  EXPECT_EQ(dg::hevc_encoder_from_nvml(0), dg::hevc_enc_e::yes);
  EXPECT_EQ(dg::hevc_encoder_from_nvml(3), dg::hevc_enc_e::no);  // NVML_ERROR_NOT_SUPPORTED
  for (const int err : {1, 2, 13, 15, 999}) {  // 沒初始化、參數不對、函式不存在、掉卡、未知：不知道＝照用
    EXPECT_EQ(dg::hevc_encoder_from_nvml(err), dg::hevc_enc_e::unknown) << err;
  }
  dg::gpu_info_t unknown = kCard;
  unknown.hevc_encoder = dg::hevc_enc_e::unknown;
  EXPECT_TRUE(pair(unknown, unknown).usable);
}

// ── 「自動」────────────────────────────────────────────────────────────────

TEST(VrDualGpuAutomatic, AllGamesSwitchOnlyAffectsGamesWithoutKnownSettings) {
  for (const bool linux_host : {true, false}) {
    for (const bool all_games : {false, true}) {
      host_t h;
      h.linux_host = linux_host;
      h.mode = dg::client_mode_e::automatic;
      h.auto_all_games = all_games;
      h.appid = kEtt;
      expect_dual(h.run(), "known game");
      h.appid = kUnknownGame;
      if (all_games) {
        expect_dual(h.run(), "any game");
      } else {
        const auto d = h.run();
        expect_single(d, VIPLE_VR_DUAL_UNAVAIL_OTHER, "unknown game, known games only");
        EXPECT_NE(d.reason_text.find("choose On"), std::string::npos) << d.reason_text;
      }
    }
  }
}

TEST(VrDualGpuAutomatic, RecordsSkipTheGame) {
  auto run = [](const char *check, vc::step_e step, const char *ver, int times, bool ok_before) {
    host_t h;
    h.mode = dg::client_mode_e::automatic;
    h.auto_all_games = true;
    if (ok_before) {
      vc::note_ok(h.record, vc::step_e::dual, "100", kVer, 1);
    }
    fail(h.record, step, check, "x", ver, times);
    return h.run();
  };
  // 偵測到的問題：擋，換 server 版本也擋
  for (const char *check : {"second_gpu", "frames_stalled", "no_first_frame", "black_frames", "dual_not_split", "game_exited"}) {
    expect_single(run(check, vc::step_e::dual, "2.1.27", 1, false), VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE, check);
  }
  // layer 回報做不到：換了 server 版本（layer 跟著換）就再試
  expect_single(run("dual_degraded", vc::step_e::dual, kVer, 1, false), VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE, "degraded on this version");
  expect_dual(run("dual_degraded", vc::step_e::dual, "2.1.27", 1, false), "degraded on an older version");
  // 速度、重複畫、過熱、舊紀錄：自動也不算
  for (const char *check : {"dual_slower", "dual_not_splitting", "dual_overheat", "legacy"}) {
    expect_dual(run(check, vc::step_e::dual, kVer, 5, false), check);
  }
  // 遊戲自己提早結束：一次不算；連續兩次才算；用兩張卡成功過就不算
  expect_dual(run("game_exited_early", vc::step_e::dual, kVer, 1, false), "early exit once");
  expect_single(run("game_exited_early", vc::step_e::dual, kVer, 2, false), VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE, "early exit twice");
  expect_dual(run("game_exited_early", vc::step_e::dual, kVer, 2, true), "early exit twice after it worked");
}

TEST(VrDualGpuAutomatic, ShippedOpensToGamesWithoutKnownSettings) {
  EXPECT_TRUE(viple_vr_ipc::kAutoDualAllGames);
  for (const bool linux_host : {true, false}) {
    host_t h;
    h.linux_host = linux_host;
    h.mode = dg::client_mode_e::automatic;
    const auto d = h.run();
    expect_dual(d, "shipped value");
    EXPECT_EQ(d.reason_text.find("known settings"), std::string::npos) << d.reason_text;  // log 分得出是不是清單上的
  }
}

TEST(VrDualGpuAutomatic, ContentDifferencesStillDoNotStopTheSplit) {
  // 使用者 2026-12-18 的決定，跟「自動」開放到哪裡無關：改成 true 之前要先問使用者，不是驗過就改
  EXPECT_FALSE(viple_vr_ipc::kVerifyContentActs);
}

// 右眼空白或凍住（layer 停分眼，原因 VerifyMismatch）之後：「自動」同一個 server 版本略過、換版本再試；「啟用」每場重試
TEST(VrDualGpuAutomatic, BlankOrFrozenRightEyeIsSkippedNextTime) {
  const auto check = std::string(vc::degrade_check((uint32_t) viple_vr_ipc::DegradeReason::VerifyMismatch));
  EXPECT_EQ(check, "dual_degraded");
  for (const bool linux_host : {true, false}) {
    host_t h;
    h.linux_host = linux_host;
    h.mode = dg::client_mode_e::automatic;
    fail(h.record, vc::step_e::dual, check.c_str(), "layer stopped splitting the eyes: pixel check mismatch (second GPU right eye is blank)");
    expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE, "same server version");
    h.mode = dg::client_mode_e::on;
    expect_dual(h.run(), "on retries");
    host_t newer;
    newer.linux_host = linux_host;
    newer.mode = dg::client_mode_e::automatic;
    fail(newer.record, vc::step_e::dual, check.c_str(), "x", "2.1.27");
    expect_dual(newer.run(), "another server version");
  }
}

// Linux 沒有 runtime 政策可以擋反作弊，「自動」另外問一次；只問沒有已知設定的遊戲，「啟用」不問
TEST(VrDualGpuAutomatic, LinuxSkipsAntiCheatGames) {
  host_t h;
  h.mode = dg::client_mode_e::automatic;
  h.linux_game = {false, "anti-cheat", VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT};
  expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT, "automatic");
  EXPECT_EQ(h.linux_game_queries, 1);
  h.appid = kEtt;
  expect_dual(h.run(), "known settings");
  h.appid = kUnknownGame;
  h.mode = dg::client_mode_e::on;
  expect_dual(h.run(), "on");
  EXPECT_EQ(h.linux_game_queries, 1);
  // 別的條件不成立時不列遊戲資料夾
  h.mode = dg::client_mode_e::automatic;
  h.gpus = dg::evaluate_pair(true, nullptr, nullptr, false, "only 1 NVIDIA GPU");
  expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU, "one GPU");
  h.gpus = advisory_pairs()[0].pair;
  expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_PAIR, "not a suitable pair");
  h.gpus = pair(kCard, kCard);
  fail(h.record, vc::step_e::dual, "second_gpu");
  expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE, "failed before");
  EXPECT_EQ(h.linux_game_queries, 1);
}

// ── 查詢的次序：不需要的就不查 ────────────────────────────────────────────

TEST(VrDualGpuNegotiate, SingleGpuWindowsHostNeverReadsGameFiles) {
  for (const dg::client_mode_e mode : {dg::client_mode_e::on, dg::client_mode_e::automatic}) {
    host_t h;
    h.linux_host = false;
    h.mode = mode;
    h.auto_all_games = true;
    h.gpus = dg::evaluate_pair(true, nullptr, nullptr, false, "only 1 NVIDIA GPU");
    expect_single(h.run(), VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU, "one GPU");
    EXPECT_EQ(h.gpu_queries, 1);
    EXPECT_EQ(h.runtime_queries, 0);
  }
  // 兩張卡不合適：自動不讀，啟用要讀
  host_t a;
  a.linux_host = false;
  a.mode = dg::client_mode_e::automatic;
  a.appid = kEtt;
  a.gpus = advisory_pairs()[0].pair;
  expect_single(a.run(), VIPLE_VR_DUAL_UNAVAIL_PAIR, "narrow");
  EXPECT_EQ(a.runtime_queries, 0);
  a.mode = dg::client_mode_e::on;
  expect_dual(a.run(), "narrow, on");
  EXPECT_EQ(a.runtime_queries, 1);
}

TEST(VrDualGpuNegotiate, ReasonIsTheRealOneEvenWhenNothingWasQueried) {
  // 失敗紀錄與「沒有已知設定」排在顯示卡後面：不可以因為沒查顯示卡就說成「沒有兩張卡」
  host_t failed;
  fail(failed.record, vc::step_e::runtime, "shim");
  expect_single(failed.run(), VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE, "failed before");
  host_t unknown;
  unknown.mode = dg::client_mode_e::automatic;
  unknown.auto_all_games = false;
  expect_single(unknown.run(), VIPLE_VR_DUAL_UNAVAIL_OTHER, "unknown game");
  // 反過來：真的只有一張卡時，說顯示卡，不說紀錄
  host_t one;
  fail(one.record, vc::step_e::runtime, "shim");
  one.gpus = dg::evaluate_pair(true, nullptr, nullptr, false, "only 1 NVIDIA GPU");
  expect_single(one.run(), VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU, "one GPU");
}

TEST(VrDualGpuNegotiate, Av1PredictionMatchesTheFinalDecision) {
  // 協商先選了 AV1：預判＝假設改成 HEVC；真的改了之後的正式判斷要完全一樣（同一個函式、同一份輸入）
  for (const bool linux_host : {true, false}) {
    for (const advice_t &a : advisory_pairs()) {
      host_t h;
      h.linux_host = linux_host;
      h.gpus = a.pair;
      fail(h.record, vc::step_e::dual, "dual_slower");  // 舊 server 留下的速度紀錄
      const auto env = h.env();
      const auto assumed = dg::evaluate(env, true);
      EXPECT_TRUE(dg::dual_if_hevc(env, assumed)) << a.what;  // 會改用 HEVC、走兩張
      const auto final_dec = dg::evaluate(env, true);
      EXPECT_EQ(final_dec.decision.dual, assumed.decision.dual);
      EXPECT_EQ(final_dec.decision.reason_text, assumed.decision.reason_text);
      // 沒改（例：server 沒有 HEVC）就是一張卡
      expect_single(dg::evaluate(env, false).decision, VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, "stays on AV1");
    }
  }
  // 改成 HEVC 也走不成：留在 AV1，原因要拿預判那一次的（不是「需要 HEVC」）
  host_t h;
  h.linux_host = false;
  h.runtime = {false, "SteamVR is running", VIPLE_VR_DUAL_UNAVAIL_CLOSE_STEAMVR};
  const auto env = h.env();
  const auto assumed = dg::evaluate(env, true);
  EXPECT_FALSE(dg::dual_if_hevc(env, assumed));
  expect_single(assumed.decision, VIPLE_VR_DUAL_UNAVAIL_CLOSE_STEAMVR, "assumed");
}

TEST(VrDualGpuNegotiate, DevSwitchIgnoresRulesButKnowsTheRuntimePath) {
  host_t h;
  h.linux_host = false;
  h.dev_switch = true;
  h.host_disabled = "vr_dual_gpu is disabled";
  h.runtime = {false, "nope", VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION};
  const auto env = h.env();
  const auto r = dg::evaluate(env, true);
  EXPECT_TRUE(r.decision.dual);
  EXPECT_FALSE(r.runtime.use);
  EXPECT_FALSE(dg::dual_if_hevc(env, r));  // 只有開發開關成立：AV1 不改成 HEVC
  EXPECT_EQ(h.gpu_queries, 0);
  // 只有開發開關成立、沒有已知設定：不放 layer；client 選「啟用」的場次（known_only=false）照放試用設定
  EXPECT_TRUE(dg::select_layer_profile(kUnknownGame, true).layer_profile.empty());
  EXPECT_FALSE(dg::select_layer_profile(kUnknownGame, false).layer_profile.empty());
  EXPECT_FALSE(dg::select_layer_profile(kEtt, true).layer_profile.empty());
}

// ── /resume ────────────────────────────────────────────────────────────────

TEST(VrDualGpuNegotiate, ResumeKeepsTheRunningSession) {
  dg::decision_inputs_t base;
  base.client_dual = true;
  base.pcvr = true;
  base.client_mode = dg::client_mode_e::on;
  bool warn = true;
  auto d = dg::resume_decision({true, 0}, base, true, &warn);
  expect_dual(d, "two GPUs");
  EXPECT_FALSE(warn);
  // client 中途改成「關閉」：進行中的那一場照舊（layer 已經在分眼）
  base.client_mode = dg::client_mode_e::off;
  expect_dual(dg::resume_decision({true, 0}, base, true, &warn), "two GPUs, client now off");
  // 這次的 client 解不了：只能送一路，要警告
  base.client_mode = dg::client_mode_e::on;
  base.client_dual = false;
  d = dg::resume_decision({true, 0}, base, true, &warn);
  expect_single(d, VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER, "client cannot decode");
  EXPECT_TRUE(warn);
  base.client_dual = true;
  expect_single(dg::resume_decision({true, 0}, base, false, &warn), VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, "codec");
  // 當初就是一張：維持，原因照當初的
  d = dg::resume_decision({false, VIPLE_VR_DUAL_UNAVAIL_PAIR}, base, true, &warn);
  expect_single(d, VIPLE_VR_DUAL_UNAVAIL_PAIR, "one GPU");
  EXPECT_FALSE(warn);
  // 當初是「關閉」、現在改成「啟用」：不可以再說「你的設定是關閉」
  expect_single(dg::resume_decision({false, VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF}, base, true, &warn), VIPLE_VR_DUAL_UNAVAIL_OTHER, "was off");
  base.client_mode = dg::client_mode_e::off;
  expect_single(dg::resume_decision({false, VIPLE_VR_DUAL_UNAVAIL_PAIR}, base, true, &warn), VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF, "now off");
}
