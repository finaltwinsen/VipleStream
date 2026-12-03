/**
 * @file tests/unit/test_logdrop.cpp
 * @brief §LOGDROP：redact 的規則。改了遮法這裡會先失敗。
 */
#include "../tests_common.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <src/logdrop.h>
#include <src/logdrop_policy.h>

namespace {
  std::string redacted(std::string_view text, std::vector<std::string> secrets = {}) {
    return logdrop::redact(text, secrets);
  }
}  // namespace

TEST(LogdropRedact, Ipv4PrivateAndPublic) {
  const std::pair<const char *, const char *> cases[] = {
    {"10.1.2.3", "10.1.x.x"},
    {"10.255.0.1", "10.255.x.x"},
    {"172.16.5.5", "172.16.x.x"},
    {"172.31.255.1", "172.31.x.x"},
    {"172.15.1.1", "<ip>"},
    {"172.32.1.1", "<ip>"},
    {"192.168.1.20", "192.168.x.x"},
    {"192.168.001.002", "192.168.x.x"},
    {"192.169.1.1", "<ip>"},
    {"100.64.0.1", "100.64.x.x"},
    {"100.127.255.1", "100.127.x.x"},
    {"100.63.1.1", "<ip>"},
    {"100.128.1.1", "<ip>"},
    {"169.254.10.20", "169.254.x.x"},
    {"169.253.1.1", "<ip>"},
    {"169.255.1.1", "<ip>"},
    {"1192.168.0.1", "1192.168.0.1"},
    {"127.0.0.1", "127.0.0.1"},
    {"127.1.2.3", "127.1.2.3"},
    {"127.255.255.254", "127.255.255.254"},
    {"0.0.0.0", "0.0.0.0"},
    {"0.0.0.1", "<ip>"},
    {"8.8.8.8", "<ip>"},
    {"1.2.3.4", "<ip>"},
    {"255.255.255.255", "<ip>"},
    {"256.1.2.3", "256.1.2.3"},
    {"192.168.1", "192.168.1"},
    {"192.168.1.1.5", "192.168.1.1.5"},
    {"192.168.1.1.", "192.168.1.1."},
    {".192.168.1.1", ".192.168.1.1"},
    {"x192.168.1.1y", "x192.168.x.xy"},
  };
  for (const auto &[in, expect] : cases) {
    EXPECT_EQ(redacted(in), std::string(expect)) << in;
  }
}

TEST(LogdropRedact, VersionsAndTimestampsStay) {
  const std::string line = "[2026-11-25 12:34:56.789]: Info: version 2.0.277 os 10.0.26300.1 uptime 12:34:56";
  EXPECT_EQ(redacted(line), line);
  EXPECT_EQ(redacted("2.0.277 10.1.2.3"), "2.0.277 10.1.x.x");
  EXPECT_EQ(redacted("10.0.26300.1 and 8.8.8.8"), "10.0.26300.1 and <ip>");
}

TEST(LogdropRedact, Ipv6) {
  EXPECT_EQ(redacted("::1"), "::1");
  EXPECT_EQ(redacted("1:2::3"), "<ipv6>");
  EXPECT_EQ(redacted("see ::1."), "see ::1.");
  EXPECT_EQ(redacted("::1%eth0"), "::1%eth0");
  EXPECT_EQ(redacted("addr=::1"), "addr=::1");
  EXPECT_EQ(redacted("fe80::1"), "<ipv6>");
  EXPECT_EQ(redacted("FE80::ABCD%eth0"), "<ipv6>");
  EXPECT_EQ(redacted("fe80::1."), "<ipv6>.");
  EXPECT_EQ(redacted("2001:db8::1"), "<ipv6>");
  EXPECT_EQ(redacted("2001:db8:85a3:0000:0000:8a2e:0370:7334"), "<ipv6>");
  EXPECT_EQ(redacted("::ffff:192.168.1.50"), "<ipv6>");
  EXPECT_EQ(redacted("::ffff:8.8.8.8"), "<ipv6>");
  EXPECT_EQ(redacted("::"), "<ipv6>");
  EXPECT_EQ(redacted("fade::beef"), "<ipv6>");
  // 八組全數字、沒有 ::：協定不當成 IPv6。
  EXPECT_EQ(redacted("0:0:0:0:0:0:0:1"), "0:0:0:0:0:0:0:1");
  // 前後接著字母就還在識別字裡，不能從中間切開。整段都是十六進位的 fade::beef 上面已遮。
  EXPECT_EQ(redacted("std::string"), "std::string");
  EXPECT_EQ(redacted("std::vector"), "std::vector");
  EXPECT_EQ(redacted("std::move"), "std::move");
  EXPECT_EQ(redacted("::string"), "::string");
  EXPECT_EQ(redacted("12:34:56"), "12:34:56");
}

TEST(LogdropRedact, Mac) {
  EXPECT_EQ(redacted("AA:BB:CC:DD:EE:FF"), "AA:BB:CC:xx:xx:xx");
  EXPECT_EQ(redacted("aa-bb-cc-dd-ee-ff"), "aa-bb-cc-xx-xx-xx");
  EXPECT_EQ(redacted("Ab:Cd:Ef:01:02:03"), "Ab:Cd:Ef:xx:xx:xx");
  EXPECT_EQ(redacted("12:34:56:78:90:12"), "12:34:56:xx:xx:xx");
  EXPECT_EQ(redacted("12:34:56"), "12:34:56");
  EXPECT_EQ(redacted("AA:BB:CC:DD:EE:FF:11"), "AA:BB:CC:DD:EE:FF:11");
  EXPECT_EQ(redacted("AA:BB-CC:DD:EE:FF"), "AA:BB-CC:DD:EE:FF");
  EXPECT_EQ(redacted("mac AA:BB:CC:DD:EE:FF."), "mac AA:BB:CC:xx:xx:xx.");
}

TEST(LogdropRedact, Email) {
  EXPECT_EQ(redacted("user@example.com"), "<email>");
  EXPECT_EQ(redacted("User.Name+tag@mail.example.co.uk"), "<email>");
  EXPECT_EQ(redacted("user@example.com."), "<email>.");
  EXPECT_EQ(redacted("(user@example.com)"), "(<email>)");
  EXPECT_EQ(redacted("a@b.c"), "a@b.c");
  EXPECT_EQ(redacted("8.8.8.8@example.com"), "<email>");
  EXPECT_EQ(redacted("8.8.8.8"), "<ip>");
}

TEST(LogdropRedact, ExtraSecrets) {
  EXPECT_EQ(redacted("Hello Alice", {"alice"}), "Hello <redacted>");
  EXPECT_EQ(redacted("aLiCe", {"Alice"}), "<redacted>");
  EXPECT_EQ(redacted("Al", {"Al"}), "Al");
  EXPECT_EQ(redacted("Bob and BOB", {"bob"}), "<redacted> and <redacted>");
  EXPECT_EQ(redacted("a.b axb", {"a.b"}), "<redacted> axb");
  EXPECT_EQ(redacted("MyPC-1", {"MyPC", "MyPC-1"}), "<redacted>");
  // 佔位字裡還有 act／red，不能再掃進去，否則會一直變長。
  EXPECT_EQ(redacted("red", {"red", "act", "dac"}), "<redacted>");
  // 位址先遮，名稱才遮。168 若先拿掉，剩下的片段就不再是 IP。
  EXPECT_EQ(redacted("192.168.1.20", {"168"}), "192.<redacted>.x.x");
  EXPECT_EQ(redacted("Hello Alice at 8.8.8.8", {"alice"}), "Hello <redacted> at <ip>");
}

TEST(LogdropRedact, EmptyAndLongLine) {
  EXPECT_EQ(redacted(""), "");
  std::string ones(100000, '1');
  const auto out = redacted(ones, {"111"});
  EXPECT_EQ(out.find("111"), std::string::npos);
  EXPECT_NE(out.find("<redacted>"), std::string::npos);

  std::string messy(20000, '1');
  messy.push_back('@');
  for (int i = 0; i < 5000; ++i) {
    messy += ".a";
  }
  EXPECT_EQ(redacted(messy), messy);
}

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
    "daily_limit", "rate_limit", "install_limit", "source_limit", "global_limit", "quota", "server_error", "network", "http_500", "http_404", "bad_response", "busy", "internal", "",
  };
  for (const char *error : retryable) {
    EXPECT_FALSE(logdrop_policy::permanent_error(error)) << error;
  }
}

TEST(LogdropPolicy, QuotaErrorsWaitForNextStart) {
  const char *hold[] = {
    "rate_limit", "daily_limit", "install_limit", "source_limit", "global_limit", "quota",
  };
  for (const char *error : hold) {
    EXPECT_TRUE(logdrop_policy::hold_until_restart(error)) << error;
    EXPECT_FALSE(logdrop_policy::permanent_error(error)) << error;
  }
  EXPECT_FALSE(logdrop_policy::hold_until_restart("too_large"));
  EXPECT_FALSE(logdrop_policy::hold_until_restart("server_error"));
  EXPECT_FALSE(logdrop_policy::hold_until_restart("network"));
  EXPECT_FALSE(logdrop_policy::hold_until_restart(""));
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
