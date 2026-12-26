/**
 * @file tests/unit/test_vr_abr_seed.cpp
 * @brief VipleStream 2.0 §VR-ABR-WAN-SEED：外地容量種子記憶體（純邏輯）單元測試。
 */
#include "../tests_common.h"

#include <string>
#include <string_view>

#include <src/vr/vr_abr_seed.h>

using namespace std::chrono_literals;
using seed_store = vr::abr::wan_seed_store_t;
using vr::abr::seed_take_e;
using vr::abr::wan_path_e;

namespace {
  constexpr int kClientRtt = 20;

  seed_store make_store(std::chrono::steady_clock::time_point now) {
    seed_store s;
    s.store("client-a", wan_path_e::direct, kClientRtt, 13000, now);
    return s;
  }
}  // namespace

TEST(VrAbrSeed, AllConditionsMatchReturnsTheSeed) {
  const auto now = std::chrono::steady_clock::now();
  auto s = make_store(now);
  const auto got = s.take("client-a", wan_path_e::direct, 22, now + 5min);
  EXPECT_EQ(got.result, seed_take_e::ok);
  EXPECT_EQ(got.kbps, 13000);
  EXPECT_EQ(got.saved_rtt_ms, 20);
  EXPECT_EQ(got.cur_rtt_ms, 22);
  EXPECT_EQ(got.age_s, 300);
}

TEST(VrAbrSeed, NoRecordIsNone) {
  seed_store s;
  const auto now = std::chrono::steady_clock::now();
  const auto got = s.take("client-a", wan_path_e::direct, 20, now);
  EXPECT_EQ(got.result, seed_take_e::none);
  EXPECT_EQ(got.kbps, 0);
}

TEST(VrAbrSeed, ClientMismatchDropsTheWholeRecord) {
  const auto now = std::chrono::steady_clock::now();
  auto s = make_store(now);
  const auto bad = s.take("client-b", wan_path_e::direct, 20, now + 1min);
  EXPECT_EQ(bad.result, seed_take_e::client);
  EXPECT_EQ(bad.kbps, 0);
  EXPECT_FALSE(s.has());
  EXPECT_EQ(s.take("client-a", wan_path_e::direct, 20, now + 2min).result, seed_take_e::none);
}

TEST(VrAbrSeed, PathMismatchDropsTheWholeRecord) {
  const auto now = std::chrono::steady_clock::now();
  auto s = make_store(now);
  const auto bad = s.take("client-a", wan_path_e::relay, 20, now + 1min);
  EXPECT_EQ(bad.result, seed_take_e::path);
  EXPECT_FALSE(s.has());
  // 未知與直連也不相通
  seed_store u;
  u.store("client-a", wan_path_e::unknown, 20, 13000, now);
  EXPECT_EQ(u.take("client-a", wan_path_e::direct, 20, now + 1min).result, seed_take_e::path);
  EXPECT_FALSE(u.has());
}

TEST(VrAbrSeed, RttOutsideThirtyPercentDropsTheWholeRecord) {
  const auto now = std::chrono::steady_clock::now();
  // 20 ms 的 30% 是 6 ms：26 可以、27 不行
  {
    auto s = make_store(now);
    EXPECT_EQ(s.take("client-a", wan_path_e::direct, 26, now + 1min).result, seed_take_e::ok);
    EXPECT_TRUE(s.has());
  }
  {
    auto s = make_store(now);
    EXPECT_EQ(s.take("client-a", wan_path_e::direct, 14, now + 1min).result, seed_take_e::ok);
  }
  for (const int rtt : {13, 27, 0}) {
    auto s = make_store(now);
    const auto bad = s.take("client-a", wan_path_e::direct, rtt, now + 1min);
    EXPECT_EQ(bad.result, seed_take_e::rtt) << rtt;
    EXPECT_EQ(bad.kbps, 0);
    EXPECT_FALSE(s.has()) << rtt;
    EXPECT_EQ(s.take("client-a", wan_path_e::direct, 20, now + 2min).result, seed_take_e::none) << rtt;
  }
}

TEST(VrAbrSeed, AgeOverThirtyMinutesDropsTheWholeRecord) {
  const auto now = std::chrono::steady_clock::now();
  {
    auto s = make_store(now);
    const auto ok = s.take("client-a", wan_path_e::direct, 20, now + 30min);
    EXPECT_EQ(ok.result, seed_take_e::ok);
    EXPECT_EQ(ok.age_s, 1800);
  }
  {
    auto s = make_store(now);
    const auto bad = s.take("client-a", wan_path_e::direct, 20, now + 30min + 1s);
    EXPECT_EQ(bad.result, seed_take_e::age);
    EXPECT_FALSE(s.has());
    EXPECT_EQ(s.take("client-a", wan_path_e::direct, 20, now + 31min).result, seed_take_e::none);
  }
  {
    // 時刻往回（不可能但不可給舊值）
    auto s = make_store(now);
    EXPECT_EQ(s.take("client-a", wan_path_e::direct, 20, now - 1s).result, seed_take_e::age);
  }
}

TEST(VrAbrSeed, SessionWithoutCapacityCutClearsOwnOldValueOnly) {
  const auto now = std::chrono::steady_clock::now();
  {
    auto s = make_store(now);
    s.finish_session("client-a", wan_path_e::direct, 20, true, 0, now + 10min);
    EXPECT_FALSE(s.has());
  }
  {
    // 別人的舊值不可以被這一場清掉
    auto s = make_store(now);
    s.finish_session("client-b", wan_path_e::direct, 20, true, 0, now + 10min);
    EXPECT_TRUE(s.has());
    const auto got = s.take("client-a", wan_path_e::direct, 20, now + 10min);
    EXPECT_EQ(got.result, seed_take_e::ok);
    EXPECT_EQ(got.kbps, 13000);
  }
}

TEST(VrAbrSeed, OnlyRemoteSessionsStoreOrClear) {
  const auto now = std::chrono::steady_clock::now();
  {
    seed_store s;
    s.finish_session("client-a", wan_path_e::direct, 20, false, 9000, now);
    EXPECT_FALSE(s.has());
  }
  {
    auto s = make_store(now);
    s.finish_session("client-a", wan_path_e::direct, 20, false, 0, now + 10min);
    EXPECT_TRUE(s.has());  // 區網場次不能清掉外地場次的紀錄
    EXPECT_EQ(s.take("client-a", wan_path_e::direct, 20, now + 10min).kbps, 13000);
  }
}

TEST(VrAbrSeed, CapacityCutValueIsStoredEvenForAnotherClient) {
  const auto now = std::chrono::steady_clock::now();
  auto s = make_store(now);
  s.finish_session("client-b", wan_path_e::relay, 45, true, 17000, now + 10min);
  EXPECT_TRUE(s.has());
  const auto got = s.take("client-b", wan_path_e::relay, 50, now + 12min);
  EXPECT_EQ(got.result, seed_take_e::ok);
  EXPECT_EQ(got.kbps, 17000);
  EXPECT_EQ(got.age_s, 120);
}
