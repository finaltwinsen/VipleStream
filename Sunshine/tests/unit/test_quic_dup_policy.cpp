/**
 * @file tests/unit/test_quic_dup_policy.cpp
 * @brief §Q-DUP：複製集篩選、逐路徑上限與過期、真的丟的判斷、delivered 口徑。
 */
#include "../tests_common.h"

#include <src/quic_dup_policy.h>

namespace {
  quic_dup_policy::path_t path_at(int index, bool verified = true) {
    quic_dup_policy::path_t p;
    p.index = index;
    p.id = 100 + (std::uint64_t) index;
    p.verified = verified;
    p.cwin = 200000;
    return p;
  }
}  // namespace

TEST(QuicDupPolicyTest, EligibleNeedsVerifiedNotDemotedNotBackupAndCwin) {
  EXPECT_TRUE(quic_dup_policy::eligible(path_at(1)));
  EXPECT_TRUE(quic_dup_policy::eligible(path_at(0, false)));  // 握手路徑不看驗證

  auto unverified = path_at(1, false);
  EXPECT_FALSE(quic_dup_policy::eligible(unverified));

  auto demoted = path_at(1);
  demoted.demoted = true;
  EXPECT_FALSE(quic_dup_policy::eligible(demoted));

  auto backup = path_at(1);
  backup.backup = true;
  EXPECT_FALSE(quic_dup_policy::eligible(backup));

  auto cold = path_at(1);
  cold.cwin = 0;
  EXPECT_FALSE(quic_dup_policy::eligible(cold));
}

TEST(QuicDupPolicyTest, CollectsOnlyEligibleIndices) {
  auto demoted_last = path_at(2);
  demoted_last.demoted = true;
  auto backup_mid = path_at(1);
  backup_mid.backup = true;
  const quic_dup_policy::path_t paths[] = {path_at(0, false), backup_mid, path_at(3), demoted_last};
  const auto got = quic_dup_policy::eligible_indices(paths);
  ASSERT_EQ(got.size(), 2u);
  EXPECT_EQ(got[0], 0);
  EXPECT_EQ(got[1], 3);
  EXPECT_TRUE(quic_dup_policy::eligible_indices({}).empty());
}

TEST(QuicDupPolicyTest, CapIsTimeBasedWithAFloor) {
  EXPECT_EQ(quic_dup_policy::cap_for_rate(0), 240);
  EXPECT_EQ(quic_dup_policy::cap_for_rate(480), 240);        // 480/s 的 150ms 只有 72，取下限
  EXPECT_EQ(quic_dup_policy::cap_for_rate(5280), 792);       // 5280/s（40 Mbps 加補償）→ 150ms 份
  EXPECT_EQ(quic_dup_policy::cap_for_rate(-100), 240);       // 不產出時取下限，不變成負的
  EXPECT_TRUE(quic_dup_policy::accept_at_depth(791, 792));
  EXPECT_FALSE(quic_dup_policy::accept_at_depth(792, 792));
}

TEST(QuicDupPolicyTest, ExpirySkipsKeyFramesAndUnknownAges) {
  const std::uint64_t enqueued = 10'000'000;
  EXPECT_FALSE(quic_dup_policy::expired(enqueued + quic_dup_policy::EXPIRE_US, enqueued, false));
  EXPECT_TRUE(quic_dup_policy::expired(enqueued + quic_dup_policy::EXPIRE_US + 1, enqueued, false));
  EXPECT_FALSE(quic_dup_policy::expired(enqueued + 10 * quic_dup_policy::EXPIRE_US, enqueued, true));   // 完整畫面豁免
  EXPECT_FALSE(quic_dup_policy::expired(enqueued + 10 * quic_dup_policy::EXPIRE_US, 0, false));          // 不知道時刻不丟
  EXPECT_FALSE(quic_dup_policy::expired(enqueued - 1, enqueued, false));                                  // 時鐘倒退不丟
}

TEST(QuicDupPolicyTest, OnlyAllPathsMissingCountsAsDropped) {
  EXPECT_TRUE(quic_dup_policy::all_dropped(2, 0));
  EXPECT_TRUE(quic_dup_policy::all_dropped(1, 0));
  EXPECT_FALSE(quic_dup_policy::all_dropped(2, 1));   // 一條排進去就算送達
  EXPECT_FALSE(quic_dup_policy::all_dropped(0, 0));   // 沒有合格路徑時不由這裡判（走既有備援路）
}

TEST(QuicDupPolicyTest, StaleJudgementLooksAtTheFreestPath) {
  const std::int64_t depths[] = {900, 12, 400};
  EXPECT_EQ(quic_dup_policy::min_depth(depths, 3), 12);
  EXPECT_EQ(quic_dup_policy::min_depth(depths, 0), 0);
  const std::int64_t one[] = {0};
  EXPECT_EQ(quic_dup_policy::min_depth(one, 1), 0);
}

// 送達量：兩條同時送時不加倍；主力那條斷掉之後，另一條的速率要馬上接上，不能等它的累計值追過去
TEST(QuicDupPolicyTest, DeliveredFollowsTheBestPathPerStep) {
  quic_dup_policy::delivered_total_t d;
  std::uint64_t now = 1000000;
  EXPECT_EQ(d.update({{0, 5000000}}, now), 0u);  // 第一次只記起點
  now += 100000;
  EXPECT_EQ(d.update({{0, 5010000}, {7, 300}}, now), 10000u);  // 新路徑這一段不算
  now += 100000;
  EXPECT_EQ(d.update({{0, 5020000}, {7, 9300}}, now), 20000u);  // 取大者，不相加
  EXPECT_EQ(d.update({{0, 5025000}, {7, 14300}}, now + 50000), 20000u);  // 還不到一段
  now += 100000;
  EXPECT_EQ(d.update({{0, 5020000}, {7, 19300}}, now), 30000u);  // 0 號停了，7 號接上
  now += 100000;
  EXPECT_EQ(d.update({{7, 29300}}, now), 40000u);  // 0 號被刪
}

// 完整畫面不可以在每條路徑都被一般上限截斷；最通暢那條不比單一路徑緊
TEST(QuicDupPolicyTest, PathCap) {
  using quic_dup_policy::path_cap;
  EXPECT_EQ(path_cap(240, 300, false, false), 240);
  EXPECT_EQ(path_cap(240, 300, true, false), 300);
  EXPECT_EQ(path_cap(400, 300, true, false), 400);
  EXPECT_GE(path_cap(240, 240, false, true), 1500);
}

// 開場只放寬最通暢的那條；自動碼率看最通暢那條的排隊時間
TEST(QuicDupPolicyTest, OpeningCapAndLeastQueueing) {
  using namespace quic_dup_policy;
  EXPECT_EQ(path_cap(240, 240, true, false, true), 960);
  EXPECT_EQ(path_cap(240, 240, false, false, true), 240);
  EXPECT_EQ(path_cap(240, 240, true, false), 240);
  const std::vector<std::pair<std::uint64_t, std::uint64_t>> paths {{155000, 55000}, {2000, 1000}};
  EXPECT_EQ(least_queueing_us(paths), 1000);
  const std::vector<std::pair<std::uint64_t, std::uint64_t>> only_slow {{90000, 100000}};
  EXPECT_EQ(least_queueing_us(only_slow), 0);
  EXPECT_EQ(least_queueing_us({}), -1);
}
