/**
 * @file tests/unit/test_logdrop_policy.cpp
 * @brief §LOGDROP：上傳排程、退避、錯誤分類與 spool 規則（logdrop_policy.h，header-only）。
 * 從 test_logdrop.cpp 分出來：這份不需要 logdrop.cpp，可以單獨編譯（scripts/ut/ut_build.cmd test_logdrop_policy）。
 */
#include "../tests_common.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <src/logdrop_policy.h>

TEST(LogdropPolicy, CrashSkipsIntervalAndDaily) {
  const auto blocked = logdrop_policy::admit_auto("session-end", 5'000, 1'000, 10'000, 0, 8, 0);
  EXPECT_EQ(blocked.action, logdrop_policy::dispatch::skip);
  EXPECT_STREQ(blocked.reason, "interval");

  const auto daily = logdrop_policy::admit_auto("session-end", 500'000, 0, 10'000, 8, 8, 0);
  EXPECT_EQ(daily.action, logdrop_policy::dispatch::skip);
  EXPECT_STREQ(daily.reason, "daily");

  // 時鐘往回撥不算間隔未到。crash 的窗裡有幾份，一般報告也不看。
  const auto clock_back = logdrop_policy::admit_auto("session-end", 1'000, 5'000, 10'000, 0, 8, 9);
  EXPECT_EQ(clock_back.action, logdrop_policy::dispatch::send_now);

  const auto crash = logdrop_policy::admit_auto("crash", 1'000, 1'000, 600'000, 100, 8, 0);
  EXPECT_EQ(crash.action, logdrop_policy::dispatch::send_now);
  EXPECT_STREQ(crash.reason, "ok");

  const auto third = logdrop_policy::admit_auto("crash", 1'000, 0, 600'000, 100, 8, 2);
  EXPECT_EQ(third.action, logdrop_policy::dispatch::send_now);

  const auto fourth = logdrop_policy::admit_auto("crash", 1'000, 0, 600'000, 0, 8, 3);
  EXPECT_EQ(fourth.action, logdrop_policy::dispatch::defer);
  EXPECT_STREQ(fourth.reason, "crash_burst");
}

TEST(LogdropPolicy, CrashWindowCountsAcrossRestarts) {
  std::vector<std::int64_t> stamps;
  const std::int64_t t0 = 1'700'000'000'000;
  stamps = logdrop_policy::note_crash(stamps, t0);
  stamps = logdrop_policy::note_crash(stamps, t0 + 60'000);
  stamps = logdrop_policy::note_crash(stamps, t0 + 120'000);
  EXPECT_EQ(logdrop_policy::crashes_in_window(stamps, t0 + 120'000), 3);
  EXPECT_EQ(logdrop_policy::admit_auto("crash", t0 + 120'000, 0, 0, 0, 8, logdrop_policy::crashes_in_window(stamps, t0 + 120'000)).action,
            logdrop_policy::dispatch::defer);

  // 11 分鐘後前兩筆已不在 10 分鐘窗內（差 11 分與剛好 10 分），只剩最後一筆。
  const auto later = t0 + 11 * 60 * 1000;
  EXPECT_EQ(logdrop_policy::crashes_in_window(stamps, later), 1);
  EXPECT_EQ(logdrop_policy::admit_auto("crash", later, 0, 0, 0, 8, 1).action, logdrop_policy::dispatch::send_now);
  stamps = logdrop_policy::note_crash(std::move(stamps), later);
  EXPECT_EQ(stamps.size(), 2u);
}

TEST(LogdropPolicy, BackoffCapsAtSixHours) {
  EXPECT_EQ(logdrop_policy::backoff_ms(0), 2LL * 60 * 1000);
  EXPECT_EQ(logdrop_policy::backoff_ms(1), 2LL * 60 * 1000);
  EXPECT_EQ(logdrop_policy::backoff_ms(2), 4LL * 60 * 1000);
  EXPECT_EQ(logdrop_policy::backoff_ms(3), 8LL * 60 * 1000);
  EXPECT_EQ(logdrop_policy::backoff_ms(8), 256LL * 60 * 1000);
  EXPECT_EQ(logdrop_policy::backoff_ms(9), 6LL * 60 * 60 * 1000);
  EXPECT_EQ(logdrop_policy::backoff_ms(40), 6LL * 60 * 60 * 1000);
}

TEST(LogdropPolicy, PermanentErrorsMatchReceiver) {
  const char *permanent[] = {
    "empty", "too_large", "bad_install_id", "bad_trigger", "bad_version", "bad_source", "bad_payload", "bad_request",
  };
  for (const char *error : permanent) {
    EXPECT_TRUE(logdrop_policy::permanent_error(error)) << error;
  }
  const char *retryable[] = {
    "daily_limit", "rate_limit", "install_limit", "source_limit", "global_limit", "overflow_limit", "quota", "busy", "server_error", "network", "http_500", "http_404", "bad_response", "busy", "internal", "",
  };
  for (const char *error : retryable) {
    EXPECT_FALSE(logdrop_policy::permanent_error(error)) << error;
  }
}

TEST(LogdropPolicy, OnlyInstallLimitWaitsForBackoffCap) {
  // 收件端只對 install_limit（這個安裝自己的額度）回 hold。其他配額錯誤是全體或共用額度，照一般退避。
  EXPECT_TRUE(logdrop_policy::hold_for_backoff_cap("install_limit"));
  EXPECT_FALSE(logdrop_policy::permanent_error("install_limit"));
  const char *backoff[] = {
    "rate_limit", "daily_limit", "source_limit", "global_limit", "overflow_limit", "quota", "busy", "server_error", "network", "",
  };
  for (const char *error : backoff) {
    EXPECT_FALSE(logdrop_policy::hold_for_backoff_cap(error)) << error;
    EXPECT_FALSE(logdrop_policy::permanent_error(error)) << error;
  }
  EXPECT_FALSE(logdrop_policy::hold_for_backoff_cap("too_large"));
  // hold 只等到退避上限，跟一般退避的最長等待相同；不是等到行程重啟。
  EXPECT_EQ(logdrop_policy::kBackoffCapMs, logdrop_policy::backoff_ms(40));
  EXPECT_EQ(logdrop_policy::kBackoffCapMs, 6LL * 60 * 60 * 1000);
}

TEST(LogdropPolicy, SpoolDropsOldestNormalBeforeCrash) {
  using logdrop_policy::spool_entry;
  const auto age = logdrop_policy::kSpoolMaxAgeMs;
  const auto aged = logdrop_policy::plan_drops(
    {spool_entry {1, 1'000'000, 10, true}, spool_entry {2, 1'000'001, 10, false}},
    1'000'000 + age);
  ASSERT_EQ(aged.size(), 1u);
  EXPECT_EQ(aged[0].id, 1);
  EXPECT_STREQ(aged[0].reason, "age");

  const auto counted = logdrop_policy::plan_drops(
    {spool_entry {1, 10, 1, false}, spool_entry {2, 20, 1, false}, spool_entry {3, 30, 1, false}, spool_entry {4, 5, 1, true}},
    100,
    2);
  ASSERT_EQ(counted.size(), 2u);
  EXPECT_EQ(counted[0].id, 1);
  EXPECT_STREQ(counted[0].reason, "count");
  EXPECT_EQ(counted[1].id, 2);
  EXPECT_STREQ(counted[1].reason, "count");

  // 異常報告比較舊，仍先丟一般報告。
  const auto bytes = logdrop_policy::plan_drops(
    {spool_entry {1, 50, 80, false}, spool_entry {2, 10, 80, true}},
    100,
    20,
    100);
  ASSERT_EQ(bytes.size(), 1u);
  EXPECT_EQ(bytes[0].id, 1);
  EXPECT_STREQ(bytes[0].reason, "bytes");

  const auto only_crash = logdrop_policy::plan_drops({spool_entry {7, 10, 150, true}}, 100, 20, 100);
  ASSERT_EQ(only_crash.size(), 1u);
  EXPECT_EQ(only_crash[0].id, 7);
  EXPECT_STREQ(only_crash[0].reason, "bytes");

  const auto both = logdrop_policy::plan_drops(
    {spool_entry {1, 10, 80, false}, spool_entry {2, 20, 80, false}, spool_entry {3, 30, 80, false}},
    100,
    2,
    100);
  ASSERT_EQ(both.size(), 2u);
  EXPECT_EQ(both[0].id, 1);
  EXPECT_STREQ(both[0].reason, "count");
  EXPECT_EQ(both[1].id, 2);
  EXPECT_STREQ(both[1].reason, "bytes");

  const auto tie = logdrop_policy::plan_drops(
    {spool_entry {5, 10, 1, false}, spool_entry {4, 10, 1, false}},
    100,
    1);
  ASSERT_EQ(tie.size(), 1u);
  EXPECT_EQ(tie[0].id, 4);
}

TEST(LogdropPolicy, RetryLineSitsWithSummary) {
  const auto out = logdrop_policy::with_retry_line(
    "# summary: sessions=1\n# exit: unclean-exit\nbody\n",
    2,
    "2026-11-28T01:02:03Z");
  EXPECT_EQ(out, std::string("# summary: sessions=1\n# exit: unclean-exit\n# retry: 2 first_attempt=2026-11-28T01:02:03Z\nbody\n"));

  const auto replaced = logdrop_policy::with_retry_line(
    "# summary: a\n# retry: 1 first_attempt=OLD\n# exit: x\n",
    4,
    "2026-11-28T01:02:03Z");
  EXPECT_EQ(replaced, std::string("# summary: a\n# exit: x\n# retry: 4 first_attempt=2026-11-28T01:02:03Z\n"));

  const auto bare = logdrop_policy::with_retry_line("hello", 1, "2026-11-28T00:00:00Z\nbad");
  EXPECT_EQ(bare, std::string("# retry: 1 first_attempt=2026-11-28T00:00:00Zbad\nhello"));
}

TEST(LogdropPolicy, SpoolFilenameRoundTrip) {
  const auto stem = logdrop_policy::spool_stem(1'732'760'645'123LL, 0xabcdefffu, true);
  EXPECT_EQ(stem, "0001732760645123_abcdefff_crash");
  const auto claimed = logdrop_policy::parse_spool_filename(stem + ".spool.claim.4242");
  EXPECT_TRUE(claimed.ok);
  EXPECT_TRUE(claimed.crash);
  EXPECT_TRUE(claimed.claim);
  EXPECT_FALSE(claimed.tmp);
  EXPECT_EQ(claimed.pid, 4242);
  EXPECT_EQ(claimed.created_ms, 1'732'760'645'123LL);
  EXPECT_EQ(claimed.stem, stem);

  const auto ready = logdrop_policy::parse_spool_filename(logdrop_policy::spool_stem(1, 0, false) + ".spool");
  EXPECT_TRUE(ready.ok);
  EXPECT_FALSE(ready.crash);
  EXPECT_FALSE(ready.claim);
  EXPECT_EQ(ready.stem, "0000000000000001_00000000_normal");

  EXPECT_FALSE(logdrop_policy::parse_spool_filename("nope").ok);
  EXPECT_FALSE(logdrop_policy::parse_spool_filename(stem + ".spool.claim.0").ok);
  EXPECT_FALSE(logdrop_policy::parse_spool_filename(stem + ".spool.other.1").ok);
}
