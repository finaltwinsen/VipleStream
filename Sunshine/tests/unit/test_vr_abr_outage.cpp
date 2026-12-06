/**
 * @file tests/unit/test_vr_abr_outage.cpp
 * @brief VipleStream 2.0 §VR-ABR-OUTAGE：VR 斷訊後把位元率拉回斷訊前的值。
 */
#include "../tests_common.h"

#include <src/vr/vr_abr_outage.h>

namespace abr = vr::abr;
using namespace std::chrono_literals;

namespace {
  constexpr int kMax = 178000;

  struct AbrOutageTest: testing::Test {
    abr::outage_state_t s;
    abr::steady::time_point t0 = abr::steady::now();
  };
}  // namespace

TEST_F(AbrOutageTest, RestoresAfterQuietAndTwoCleanWindows) {
  EXPECT_EQ(abr::on_outage(s, 140000, t0), abr::outage_e::started);
  EXPECT_EQ(s.ref_kbps, 140000);
  // 斷訊期間 AIMD 照常砍到底；恢復後要 1 s 安靜＋2 個乾淨視窗才拉回
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1000ms), 11250);  // 第 1 個
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1500ms), 140000);  // 第 2 個
  // 每次斷訊只拉一次
  EXPECT_EQ(abr::on_clean(s, 120000, kMax, t0 + 2s), 120000);
}

TEST_F(AbrOutageTest, RequiresOneSecondOfQuiet) {
  abr::on_outage(s, 140000, t0);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 300ms), 11250);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 600ms), 11250);  // 2 個乾淨視窗，但還不到 1 s
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1100ms), 140000);
}

TEST_F(AbrOutageTest, RepeatedOutageWindowsKeepTheOriginalReference) {
  abr::on_outage(s, 140000, t0);
  EXPECT_EQ(abr::on_outage(s, 70000, t0 + 500ms), abr::outage_e::extended);
  EXPECT_EQ(abr::on_outage(s, 19776, t0 + 10s), abr::outage_e::extended);
  EXPECT_EQ(s.ref_kbps, 140000);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 11100ms), 11250);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 11600ms), 140000);
}

TEST_F(AbrOutageTest, NothingToRestoreDoesNotConsumeTheRestore) {
  // client LOSS 先到（ABR 還沒降碼）→ 乾淨視窗時 target 本來就是 140000：不算拉回
  abr::on_outage(s, 140000, t0);
  EXPECT_EQ(abr::on_clean(s, 140000, kMax, t0 + 1200ms), 140000);
  EXPECT_EQ(abr::on_clean(s, 140000, kMax, t0 + 1700ms), 140000);
  // 同一次斷訊的 ABR ≥30% 視窗晚到：仍是延長，不可被當成「拉回後又斷」而打折
  EXPECT_EQ(abr::on_outage(s, 140000, t0 + 2s), abr::outage_e::extended);
  EXPECT_EQ(s.ref_kbps, 140000);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 3100ms), 11250);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 3600ms), 140000);
}

TEST_F(AbrOutageTest, OutageRightAfterRestoreAtHighBitrateLowersTheReference) {
  abr::on_outage(s, 140000, t0);
  abr::on_clean(s, 11250, kMax, t0 + 1000ms);
  ASSERT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1500ms), 140000);
  // 這次事件只在高位元率時斷過，拉回 1.5 s 後又斷 → 拉回值可能太高，打 75 折
  EXPECT_EQ(abr::on_outage(s, 140000, t0 + 3s), abr::outage_e::lowered);
  EXPECT_EQ(s.ref_kbps, 105000);
  abr::on_clean(s, 11250, kMax, t0 + 4s);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 4500ms), 105000);
}

TEST_F(AbrOutageTest, FlappingLinkIsNotLowered) {
  abr::on_outage(s, 140000, t0);
  // 已經降到 39 Mbps（≤ 參考值一半）還在斷：連線閃斷，與位元率無關
  abr::on_outage(s, 39000, t0 + 500ms);
  abr::on_clean(s, 11250, kMax, t0 + 1600ms);
  ASSERT_EQ(abr::on_clean(s, 11250, kMax, t0 + 2s), 140000);
  EXPECT_EQ(abr::on_outage(s, 140000, t0 + 3s), abr::outage_e::extended);
  EXPECT_EQ(s.ref_kbps, 140000);
  // 不打折，而且可以再拉回一次
  abr::on_clean(s, 11250, kMax, t0 + 4100ms);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 4600ms), 140000);
}

TEST_F(AbrOutageTest, OutageLongAfterRestoreIsANewEpisode) {
  abr::on_outage(s, 140000, t0);
  abr::on_clean(s, 11250, kMax, t0 + 1000ms);
  ASSERT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1500ms), 140000);
  EXPECT_EQ(abr::on_outage(s, 150000, t0 + 11s), abr::outage_e::started);
  EXPECT_EQ(s.ref_kbps, 150000);
}

TEST_F(AbrOutageTest, EpisodeTimesOut) {
  abr::on_outage(s, 140000, t0);
  EXPECT_EQ(abr::on_clean(s, 60000, kMax, t0 + 31s), 60000);
  EXPECT_EQ(s.ref_kbps, 0);
}

TEST_F(AbrOutageTest, RespectsTheCapAndNeverLowersTarget) {
  abr::on_outage(s, 140000, t0);
  abr::on_clean(s, 11250, 120000, t0 + 1000ms);
  // 上限（FEC 升高後扣掉份額）比參考值低：拉到上限
  EXPECT_EQ(abr::on_clean(s, 11250, 120000, t0 + 1500ms), 120000);
  abr::outage_state_t s2;
  abr::on_outage(s2, 60000, t0);
  abr::on_clean(s2, 80000, kMax, t0 + 1000ms);
  // target 已經比參考值高：不往下拉
  EXPECT_EQ(abr::on_clean(s2, 80000, kMax, t0 + 1500ms), 80000);
}

TEST_F(AbrOutageTest, ClientWithLatchMustShowVideoProgress) {
  abr::on_progress(s, 100, t0 - 100ms);
  abr::on_outage(s, 140000, t0);
  // 有 LATCH 的 client，幀號一直停在 100：影像沒在送達，不拉回
  abr::on_progress(s, 100, t0 + 900ms);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1000ms), 11250);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1500ms), 11250);
  // 幀號前進了 → 下一個乾淨視窗拉回
  abr::on_progress(s, 160, t0 + 1600ms);
  EXPECT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1700ms), 140000);
}

TEST_F(AbrOutageTest, RecentCutBeforeTheOutageSignalIsTheReference) {
  // 稀釋過的視窗（< 30%）先把 140 砍成 70，client 的斷訊 LOSS 0.5 s 後才到
  abr::note_cut(s, 140000, t0);
  EXPECT_EQ(abr::on_outage(s, 70000, t0 + 500ms), abr::outage_e::started);
  EXPECT_EQ(s.ref_kbps, 140000);
  // 太久以前的降碼不算
  abr::outage_state_t s2;
  abr::note_cut(s2, 140000, t0);
  abr::on_outage(s2, 70000, t0 + 3s);
  EXPECT_EQ(s2.ref_kbps, 70000);
}

TEST_F(AbrOutageTest, ResendOnlyExtends) {
  // 沒有事件時，重送的 LOSS 什麼都不做
  EXPECT_EQ(abr::on_outage(s, 140000, t0, true), abr::outage_e::extended);
  EXPECT_EQ(s.ref_kbps, 0);
  abr::on_outage(s, 140000, t0);
  abr::on_clean(s, 11250, kMax, t0 + 1000ms);
  ASSERT_EQ(abr::on_clean(s, 11250, kMax, t0 + 1500ms), 140000);
  // 拉回後重送：不打折、不開新事件
  EXPECT_EQ(abr::on_outage(s, 140000, t0 + 2s, true), abr::outage_e::extended);
  EXPECT_EQ(s.ref_kbps, 140000);
}

TEST_F(AbrOutageTest, NoEpisodeNoChange) {
  EXPECT_EQ(abr::on_clean(s, 50000, kMax, t0), 50000);
  EXPECT_EQ(s.ref_kbps, 0);
}

// §VR-ABR-RESTORE-STEP：只拉到一部分時事件繼續；拉完之後，5 秒內又斷的打折規則照舊
TEST_F(AbrOutageTest, PartialRestoreDoesNotFinishTheEpisode) {
  EXPECT_EQ(abr::on_outage(s, 140000, t0), abr::outage_e::started);
  EXPECT_EQ(s.episode_start, t0);
  EXPECT_EQ(abr::on_clean(s, 10000, kMax, t0 + 1000ms), 10000);
  ASSERT_EQ(abr::on_clean(s, 10000, kMax, t0 + 1500ms), 140000);
  EXPECT_NE(s.restored_at, abr::steady::time_point {});

  abr::note_restore(s, 20000, 140000);  // 控制器只拉到 20000
  EXPECT_EQ(s.restored_at, abr::steady::time_point {});
  EXPECT_EQ(s.clean_windows, 0);
  EXPECT_EQ(s.ref_kbps, 140000);
  EXPECT_EQ(s.episode_start, t0);

  EXPECT_EQ(abr::on_clean(s, 20000, kMax, t0 + 2000ms), 20000);  // 重新累積，第 1 個還不拉
  EXPECT_EQ(abr::on_clean(s, 20000, kMax, t0 + 2500ms), 140000);
  abr::note_restore(s, 140000, 140000);  // 這次拉完
  EXPECT_NE(s.restored_at, abr::steady::time_point {});

  EXPECT_EQ(abr::on_outage(s, 140000, t0 + 3000ms), abr::outage_e::lowered);
  EXPECT_EQ(s.ref_kbps, 105000);
  EXPECT_EQ(s.episode_start, t0);  // 打折不是新事件，開始時刻留著
}

// 控制器回 0：這次拉回仍然算用掉，不會每個乾淨視窗都再要一次
TEST_F(AbrOutageTest, RefusedRestoreStillConsumesTheAttempt) {
  abr::on_outage(s, 140000, t0);
  abr::on_clean(s, 10000, kMax, t0 + 1000ms);
  ASSERT_EQ(abr::on_clean(s, 10000, kMax, t0 + 1500ms), 140000);
  abr::note_restore(s, 0, 140000);
  EXPECT_NE(s.restored_at, abr::steady::time_point {});
  EXPECT_EQ(abr::on_clean(s, 10000, kMax, t0 + 2000ms), 10000);
}

TEST_F(AbrOutageTest, EpisodeStartIsSetWhenStartedAndClearedWhenEnded) {
  EXPECT_EQ(abr::on_outage(s, 140000, t0), abr::outage_e::started);
  EXPECT_EQ(s.episode_start, t0);
  EXPECT_EQ(abr::on_outage(s, 80000, t0 + 500ms), abr::outage_e::extended);
  EXPECT_EQ(s.episode_start, t0);  // 延長不重設
  EXPECT_EQ(abr::on_clean(s, 10000, kMax, t0 + 31s), 10000);
  EXPECT_EQ(s.ref_kbps, 0);
  EXPECT_EQ(s.episode_start, abr::steady::time_point {});
}

// §VR-ABR-RESTORE-RAMP（2026-12-06 晚，P15 C1）：區網回升每 0.5 秒加一次碼。以前控制器有改碼率的那一輪一律不算乾淨，
// 延後（defer_restore）之後兩個乾淨視窗永遠湊不到，75 秒內沒有再問。往上加的那一輪要算，降碼的那一輪不算
TEST_F(AbrOutageTest, ControllerRampRoundsCountAsCleanWindows) {
  EXPECT_TRUE(abr::restore_clean_window(false, false));  // 控制器沒動：照舊算
  EXPECT_TRUE(abr::restore_clean_window(true, true));    // 控制器往上加：算
  EXPECT_FALSE(abr::restore_clean_window(true, false));  // 控制器降碼：不算
  // C1 的形狀：延後之後每一輪都是回升。照新規則每輪都交給 on_clean，1 秒內就再要一次
  abr::on_outage(s, 75000, t0);
  int target = 2344;
  abr::on_clean(s, target, kMax, t0 + 1500ms);
  ASSERT_EQ(abr::on_clean(s, target, kMax, t0 + 2000ms), 75000);
  abr::defer_restore(s);  // 控制器還在飽和降碼後的冷卻裡
  int asked = 0;
  for (auto t = t0 + 2500ms; t <= t0 + 77s; t += 500ms) {
    target = target * 102 / 100;  // 每輪回升 2%
    if (!abr::restore_clean_window(true, true)) {
      continue;
    }
    if (abr::on_clean(s, target, kMax, t) > target) {
      ++asked;
      abr::defer_restore(s);  // 一直延後也要一直問
    }
  }
  EXPECT_GE(asked, 20);
}

// §VR-ABR-OUTAGE-ONECUT（2026-12-06 晚，P15 B1）：斷訊結束時控制器先降一刀（note_cut），0.6 秒後斷訊期間的缺包才結算成
// 一個 500～586% 的視窗；那個視窗不可以再砍半。超過 1 秒（斷訊還在持續）照舊可以降
TEST_F(AbrOutageTest, OutageLevelWindowRightAfterACutIsTheSameOutage) {
  EXPECT_FALSE(abr::cut_recently(s, t0));  // 沒降過
  abr::note_cut(s, 75000, t0);
  EXPECT_EQ(abr::on_outage(s, 56250, t0), abr::outage_e::started);
  EXPECT_EQ(s.ref_kbps, 75000);
  EXPECT_TRUE(abr::cut_recently(s, t0 + 635ms));   // B1：ping-tick-residual
  EXPECT_TRUE(abr::cut_recently(s, t0 + 1000ms));
  EXPECT_FALSE(abr::cut_recently(s, t0 + 1001ms));  // 持續斷訊：每秒還是可以降一次
}

// §VR-ABR-RESTORE-RETRY（2026-12-06 夜，2.0.443 C1）：分步後被砍、控制器說之後還可以再試：reopen_restore 把拉回留著，
// 帶 keep_until 時事件留到那時候（再試會落在最後一個斷訊訊號 30 秒之後）；不帶（defer_restore）照舊 30 秒結束
TEST_F(AbrOutageTest, ReopenedRestoreKeepsTheEpisodeUntilTheRetry) {
  abr::on_outage(s, 75000, t0);
  EXPECT_EQ(abr::on_clean(s, 10000, kMax, t0 + 6000ms), 10000);
  ASSERT_EQ(abr::on_clean(s, 10000, kMax, t0 + 6500ms), 75000);  // 分步、控制器給 ×2 後被砍封住
  abr::reopen_restore(s, t0 + 40s);
  EXPECT_EQ(s.restored_at, abr::steady::time_point {});
  EXPECT_EQ(abr::on_clean(s, 15000, kMax, t0 + 35s), 15000);  // 30 秒過了，事件還在（第 1 個乾淨視窗）
  EXPECT_EQ(abr::on_clean(s, 15000, kMax, t0 + 35500ms), 75000);  // 再問一次
  EXPECT_EQ(s.ref_kbps, 75000);
  abr::reopen_restore(s);  // 不帶時刻：keep_until 不往回縮
  EXPECT_EQ(s.keep_until, t0 + 40s);
  EXPECT_EQ(abr::on_clean(s, 15000, kMax, t0 + 41s), 15000);  // 過了 keep_until：事件結束
  EXPECT_EQ(s.ref_kbps, 0);
  EXPECT_EQ(s.keep_until, abr::steady::time_point {});

  abr::outage_state_t d;  // defer_restore 不延長
  abr::on_outage(d, 75000, t0);
  abr::defer_restore(d);
  EXPECT_EQ(abr::on_clean(d, 15000, kMax, t0 + 31s), 15000);
  EXPECT_EQ(d.ref_kbps, 0);
}
