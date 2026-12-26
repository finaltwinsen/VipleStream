/**
 * @file tests/unit/test_vr_dev_session.cpp
 * @brief §VR-DEV-NOLEARN（2026-12-19）：/launch 的 vrDev 遮罩與「這一場可不可以寫回學到的姿態預測時間」（src/vr/vr_dev_session.h）。
 * 純標頭，獨立編譯：scripts/ut/ut_build.cmd test_vr_dev_session
 */
#include "../tests_common.h"

#include <src/vr/vr_dev_session.h>

#include <optional>
#include <string_view>

namespace ds = vr::dev_session;

TEST(VrDevSession, MissingKeyIsAnOrdinarySession) {
  // 舊 client 不帶 vrDev：一般場次，照舊學
  EXPECT_EQ(ds::parse_mask(std::nullopt), 0u);
  EXPECT_TRUE(ds::keeps_learning(ds::parse_mask(std::nullopt)));
  // 帶 0 也一樣（新 client 不會帶 0，但要容得下）
  EXPECT_EQ(ds::parse_mask(std::string_view("0")), 0u);
  EXPECT_TRUE(ds::keeps_learning(0));
}

TEST(VrDevSession, AnyDevBitStopsWriteBack) {
  for (uint32_t bit : {ds::k_emulate, ds::k_synthetic_hmd, ds::k_puppet, ds::k_synthetic_hands, ds::k_synthetic_toss, ds::k_menu_at,
                       ds::k_uplink_gap, ds::k_test_jitter, ds::k_uplink_replay}) {
    EXPECT_FALSE(ds::keeps_learning(bit)) << bit;
  }
  EXPECT_EQ(ds::parse_mask(std::string_view("6")), ds::k_synthetic_hmd | ds::k_puppet);
  EXPECT_FALSE(ds::keeps_learning(ds::parse_mask(std::string_view("6"))));
}

TEST(VrDevSession, FutureBitsAreKeptAndStillStopWriteBack) {
  // 之後的 client 多帶這一版不認得的位元：照收、一樣不寫回
  EXPECT_EQ(ds::parse_mask(std::string_view("256")), 256u);
  EXPECT_FALSE(ds::keeps_learning(256u));
  EXPECT_EQ(ds::parse_mask(std::string_view("4294967295")), 0xFFFFFFFFu);
}

TEST(VrDevSession, UnparsableValueNeverFailsAndCountsAsDev) {
  // 看不懂的值不回 400（只是提示），當成不明的開發旗標
  for (std::string_view v : {"", "-1", "+1", "1x", "0x10", " 1", "4294967296", "99999999999"}) {
    EXPECT_EQ(ds::parse_mask(v), ds::k_unparsed) << v;
    EXPECT_FALSE(ds::keeps_learning(ds::parse_mask(v))) << v;
  }
}

TEST(VrDevSession, BitsMatchTheClient) {
  // moonlight-qt/app/streaming/vr/vrdevsession.h 用同一組位元：兩邊要一起改
  EXPECT_EQ(ds::k_emulate, 0x01u);
  EXPECT_EQ(ds::k_synthetic_hmd, 0x02u);
  EXPECT_EQ(ds::k_puppet, 0x04u);
  EXPECT_EQ(ds::k_synthetic_hands, 0x08u);
  EXPECT_EQ(ds::k_synthetic_toss, 0x10u);
  EXPECT_EQ(ds::k_menu_at, 0x20u);
  EXPECT_EQ(ds::k_uplink_gap, 0x40u);
  EXPECT_EQ(ds::k_test_jitter, 0x80u);
  EXPECT_EQ(ds::k_uplink_replay, 0x100u);
  EXPECT_EQ(ds::k_known_mask, 0x1FFu);
}

TEST(VrDevSession, DescribeNamesTheFlags) {
  EXPECT_EQ(ds::describe(0), "none");
  EXPECT_EQ(ds::describe(ds::k_synthetic_hmd | ds::k_puppet), "vr-synthetic-hmd,vr-puppet");
  EXPECT_EQ(ds::describe(ds::k_emulate | ds::k_test_jitter), "vr-emulate,vr-test-jitter");
  EXPECT_EQ(ds::describe(ds::k_uplink_replay), "vr-synthetic-uplink-replay");
  EXPECT_EQ(ds::describe(ds::k_unparsed), "unparsed");
  EXPECT_EQ(ds::describe(ds::k_puppet | 0x300u), "vr-puppet,unknown=0x300");
}
