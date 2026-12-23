/**
 * @file tests/unit/test_browser_policy.cpp
 * @brief §BROWSER：瀏覽器串流 server 端的純邏輯（src/browser_policy.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_browser_policy（只依賴這個標頭）。
 */
#include "../tests_common.h"

#include <set>
#include <string>
#include <vector>

#include <src/browser_policy.h>

using namespace browser_policy;
using namespace std::literals;

TEST(BrowserPolicyCode, AlwaysEightDigitsAndUnbiased) {
  EXPECT_EQ(code_from_random(0), "00000000");
  EXPECT_EQ(code_from_random(7), "00000007");
  EXPECT_EQ(code_from_random(99'999'999), "99999999");
  EXPECT_EQ(code_from_random(100'000'000), "00000000");
  // 42 個完整的一輪之後剩下的那一段要丟掉重抽，否則小號碼機會比較大
  EXPECT_EQ(code_from_random(4'199'999'999u), "99999999");
  EXPECT_FALSE(code_from_random(4'200'000'000u));
  EXPECT_FALSE(code_from_random(0xFFFFFFFFu));
}

TEST(BrowserPolicyCode, PairJsonMatchesTheProtocol) {
  EXPECT_EQ(pair_json("00ff", "abcd", 1700000000), "{\"salt\":\"00ff\",\"hash\":\"abcd\",\"expires\":1700000000,\"tries\":0}\n");
}

TEST(BrowserPolicyDevice, IdCannotEscapeTheDirectory) {
  EXPECT_TRUE(valid_device_id("0123456789abcdef"));
  for (const auto *bad : {"", "0123456789abcde", "0123456789abcdef0", "0123456789ABCDEF", "../../../pair.js", "0123456789abcde/", "0123456789abcde.", "0123456789abcde\\"}) {
    EXPECT_FALSE(valid_device_id(bad)) << bad;
  }
  EXPECT_FALSE(valid_device_id("0123456789abcde\0"sv));
}

TEST(BrowserPolicyRestart, BacksOffUpToOneMinute) {
  std::vector<long long> got;
  for (int i = 1; i <= 8; ++i) {
    got.push_back(restart_delay(i).count());
  }
  EXPECT_EQ(got, (std::vector<long long> {2, 4, 8, 16, 32, 60, 60, 60}));
  EXPECT_EQ(restart_delay(0).count(), 2);
  EXPECT_EQ(restart_delay(1'000'000).count(), 60);
}

TEST(BrowserPolicyLog, ParsesLevelAndText) {
  const auto line = parse_log_line("3 listening on port 48019\r");
  ASSERT_TRUE(line);
  EXPECT_EQ(line->level, 3);
  EXPECT_EQ(line->text, "listening on port 48019");
}

TEST(BrowserPolicyLog, LinesWithoutALevelAreInfo) {
  for (const auto *raw : {"terminate called without an active exception", "9 not a level", "-1 x", "3", "3listening"}) {
    const auto line = parse_log_line(raw);
    ASSERT_TRUE(line) << raw;
    EXPECT_EQ(line->level, 2) << raw;
    EXPECT_EQ(line->text, raw);
  }
}

TEST(BrowserPolicyLog, ControlCharactersNeverReachTheLog) {
  const auto line = parse_log_line("2 a\x1b[31mb\tc\rd\x7f"
                                   "e");
  ASSERT_TRUE(line);
  EXPECT_EQ(line->text, "a [31mb c d e");
  EXPECT_FALSE(parse_log_line(""));
  EXPECT_FALSE(parse_log_line("2 \r"));
  EXPECT_FALSE(parse_log_line(" \t "));
}

TEST(BrowserPolicyLog, LongLinesAreCutOnACharacterBoundary) {
  const auto ascii = parse_log_line("2 " + std::string(5000, 'x'));
  ASSERT_TRUE(ascii);
  EXPECT_EQ(ascii->text, std::string(k_max_line, 'x') + "...");

  std::string cjk;
  while (cjk.size() < 2000) {
    cjk += "\xE4\xB8\xAD";  // 三個位元組一個字；512 不是 3 的倍數，一定會遇到切在中間的情況
  }
  const auto wide = parse_log_line("2 " + cjk);
  ASSERT_TRUE(wide);
  EXPECT_EQ(wide->text, cjk.substr(0, 510) + "...");
}

TEST(BrowserPolicyLog, SplitterHandlesPartialAndEndlessInput) {
  line_splitter_t s;
  std::vector<std::string> got;
  const auto add = [&](std::string_view l) {
    got.emplace_back(l);
  };
  s.feed("2 fir", add);
  EXPECT_TRUE(got.empty());
  s.feed("st\n2 second\n2 thi", add);
  EXPECT_EQ(got, (std::vector<std::string> {"2 first", "2 second"}));
  s.finish(add);
  EXPECT_EQ(got.back(), "2 thi");
  s.finish(add);
  EXPECT_EQ(got.size(), 3u);

  got.clear();
  for (int i = 0; i < 1000; ++i) {
    s.feed(std::string(1024, 'y'), add);  // 1 MB 沒有換行
  }
  s.feed("\n2 ok\n", add);
  ASSERT_EQ(got.size(), 2u);
  EXPECT_LE(got[0].size(), 2048u);
  EXPECT_EQ(got[1], "2 ok");
}

TEST(BrowserPolicyLog, LimiterAllowsBurstsButNotFloods) {
  line_limiter_t l;
  const auto t0 = std::chrono::steady_clock::now();
  int passed = 0;
  for (int i = 0; i < 1000; ++i) {
    passed += l.allow(t0) ? 1 : 0;
  }
  EXPECT_EQ(passed, 200);
  EXPECT_EQ(l.take_dropped(), 800u);
  EXPECT_EQ(l.take_dropped(), 0u);
  passed = 0;
  for (int i = 0; i < 100; ++i) {
    passed += l.allow(t0 + 1s) ? 1 : 0;
  }
  EXPECT_EQ(passed, 20);
  // 停一小時也不會累積超過一次爆量
  passed = 0;
  for (int i = 0; i < 1000; ++i) {
    passed += l.allow(t0 + 1h) ? 1 : 0;
  }
  EXPECT_EQ(passed, 200);
}

TEST(BrowserPolicyBitrate, ParsesOnlyPlainPositiveNumbers) {
  EXPECT_EQ(parse_kbps("8000"), 8000);
  for (const auto *bad : {"", "0", "-1", "8000k", " 8000", "8e3", "99999999999", "+5"}) {
    EXPECT_FALSE(parse_kbps(bad)) << bad;
  }
}

TEST(BrowserPolicyBitrate, StaysWithinTheSession) {
  EXPECT_EQ(clamp_kbps(100, 20000), 500);
  EXPECT_EQ(clamp_kbps(8000, 20000), 8000);
  EXPECT_EQ(clamp_kbps(90000, 20000), 20000);
  EXPECT_EQ(clamp_kbps(100, 300), 300);  // 場次上限比 500 還低：不可以拉高
}

TEST(BrowserPolicy, FrameRate) {
  for (const int fps : {120, 60, 30}) {
    EXPECT_TRUE(valid_fps(fps, 120)) << fps;
  }
  EXPECT_TRUE(valid_fps(60, 60));
  EXPECT_TRUE(valid_fps(30, 60));
  EXPECT_TRUE(valid_fps(45, 90));
  EXPECT_TRUE(valid_fps(30, 30));
  for (const int fps : {120, 59, 40, 20, 15, 0, -30}) {
    EXPECT_FALSE(valid_fps(fps, 60)) << fps;
  }
  EXPECT_FALSE(valid_fps(22, 90));  // 45 不能再對半
  EXPECT_FALSE(valid_fps(15, 30));
  EXPECT_FALSE(valid_fps(30, 0));
}

TEST(BrowserPolicyBitrate, SkipsTinyChangesExceptTheLastStep) {
  EXPECT_FALSE(worth_applying(10000, 10000, 20000));
  EXPECT_FALSE(worth_applying(10000, 10100, 20000));
  EXPECT_FALSE(worth_applying(10000, 9900, 20000));
  EXPECT_TRUE(worth_applying(10000, 10200, 20000));
  EXPECT_TRUE(worth_applying(10000, 9800, 20000));
  EXPECT_TRUE(worth_applying(19900, 20000, 20000));
}

TEST(BrowserPolicyTls, KeepsOnlyPemBlocks) {
  const auto a = "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----"s;
  const auto b = "-----BEGIN CERTIFICATE-----\r\nBBBB\r\n-----END CERTIFICATE-----"s;
  EXPECT_EQ(pem_blocks(a), a + "\n");
  // 區塊外的註解（含不是 UTF-8 的）拿掉，整條鏈都留著
  EXPECT_EQ(pem_blocks("\xa4\xa4 leaf\n" + a + "\nsubject=/CN=x\n" + b + "\n"), a + "\n" + b + "\n");
}

TEST(BrowserPolicyTls, RejectsWhatIsNotPem) {
  EXPECT_EQ(pem_blocks(""), "");
  EXPECT_EQ(pem_blocks("\x30\x82\x05\xff binary"), "");
  EXPECT_EQ(pem_blocks("-----BEGIN CERTIFICATE-----\nAAAA\n"), "");  // 只寫到一半
  EXPECT_EQ(pem_blocks("-----BEGIN X-----\nA\xffA\n-----END X-----"), "");
  EXPECT_EQ(pem_blocks("-----BEGIN X-----\nAA\n-----END X"), "");
}

TEST(BrowserPolicyConfig, OnlyWildcardBindAddresses) {
  for (const auto *ok : {"", "0.0.0.0", "::"}) {
    EXPECT_TRUE(bind_address_ok(ok));
  }
  for (const auto *bad : {"127.0.0.1", "::1", "10.0.0.5"}) {
    EXPECT_FALSE(bind_address_ok(bad)) << bad;
  }
}

TEST(BrowserPolicyConfig, PublicUrlIsHttpOnly) {
  EXPECT_TRUE(public_url_ok("https://stream.example.com/"));
  EXPECT_TRUE(public_url_ok("http://192.0.2.1:48019"));
  for (const auto &bad : {""s, "javascript:alert(1)"s, "stream.example.com"s, "https://a b"s, "https://x\"y"s, "https://x\n"s, "https://" + std::string(300, 'a')}) {
    EXPECT_FALSE(public_url_ok(bad)) << bad;
  }
}

TEST(BrowserPolicyConfig, RewritesOneKeyAndNothingElse) {
  EXPECT_EQ(rewrite_conf_key("", "browser_stream", "enabled"), "browser_stream = enabled\n");
  EXPECT_EQ(rewrite_conf_key("port = 47989", "browser_stream", "enabled"), "port = 47989\nbrowser_stream = enabled\n");
  EXPECT_EQ(rewrite_conf_key("a = 1\nbrowser_stream = disabled\nb = 2\n", "browser_stream", "enabled"), "a = 1\nbrowser_stream = enabled\nb = 2\n");
  // CRLF 照舊；重複的鍵只留第一個；開頭有空白、等號前沒空白也認得
  EXPECT_EQ(rewrite_conf_key("a = 1\r\n  browser_stream=x\r\nb = 2\r\nbrowser_stream = y\r\n", "browser_stream", "disabled"), "a = 1\r\nbrowser_stream = disabled\r\nb = 2\r\n");
  // 名稱只是開頭一樣的鍵、註解、值裡面提到的都不可以動
  const auto other = "browser_stream_x = 1\n# browser_stream = 1\nname = browser_stream = 2\n"s;
  EXPECT_EQ(rewrite_conf_key(other, "browser_stream", "enabled"), other + "browser_stream = enabled\n");
}
