/**
 * @file tests/unit/test_browser_otp.cpp
 * @brief §BROWSER：驗證器 App（TOTP）配對的規則（src/browser_otp.h）。需要 OpenSSL 與 nlohmann_json。
 */
#include "../tests_common.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <src/browser_otp.h>

using namespace browser_otp;

namespace {
  const std::string k_rfc_secret = "12345678901234567890";  // RFC 6238 附錄 B 的 SHA1 密鑰
  constexpr std::int64_t k_now = 1'700'000'010;  // 一格的正中間附近

  /// 假的磁碟：重新啟動＝同一個 disk_t 換一個新的 authority_t
  struct disk_t {
    std::optional<std::string> file;
    bool writable = true;
    int writes = 0;

    io_t io() {
      return {
        [this]() {
          return file;
        },
        [this](const std::string &text) {
          if (!writable) {
            return false;
          }
          file = text;
          ++writes;
          return true;
        },
        [this]() {
          if (!writable) {
            return false;
          }
          file.reset();
          return true;
        },
        [this]() {
          return file.has_value();
        },
        [](unsigned char *out, std::size_t n) {
          for (std::size_t i = 0; i < n; ++i) {
            out[i] = static_cast<unsigned char>(k_rfc_secret[i]);
          }
          return true;
        },
      };
    }

    void enable(std::int64_t last_step = 0) {
      record_t r;
      r.secret = k_rfc_secret;
      r.last_step = last_step;
      file = dump(r);
    }
  };

  std::string code(std::int64_t t) {
    return code_at(k_rfc_secret, t / k_step_s);
  }

  /// 前後兩格都不會用到的碼
  std::string wrong_code(std::int64_t t) {
    for (int i = 0;; ++i) {
      auto s = std::to_string(100000 + i);
      if (!match_step(k_rfc_secret, s, t)) {
        return s;
      }
    }
  }
}  // namespace

TEST(BrowserOtp, Rfc6238Vectors) {
  // 附錄 B 是 8 位，取後 6 位
  EXPECT_EQ(code(59), "287082");
  EXPECT_EQ(code(1111111109), "081804");
  EXPECT_EQ(code(1111111111), "050471");
  EXPECT_EQ(code(1234567890), "005924");
  EXPECT_EQ(code(2000000000), "279037");
  EXPECT_EQ(code(20000000000), "353130");
}

TEST(BrowserOtp, Base32AndUri) {
  EXPECT_EQ(base32(""), "");
  EXPECT_EQ(base32("f"), "MY");
  EXPECT_EQ(base32("fo"), "MZXQ");
  EXPECT_EQ(base32("foo"), "MZXW6");
  EXPECT_EQ(base32("foob"), "MZXW6YQ");
  EXPECT_EQ(base32("fooba"), "MZXW6YTB");
  EXPECT_EQ(base32("foobar"), "MZXW6YTBOI");
  EXPECT_EQ(base32(k_rfc_secret), "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ");
  EXPECT_EQ(base32(std::string(5, '\xFF')), "77777777");
  EXPECT_EQ(otpauth_uri("ABC", "My PC&x=1:\xE6\xA9\x9F"), "otpauth://totp/VipleStream:My%20PC%26x%3D1%3A%E6%A9%9F?secret=ABC&issuer=VipleStream&algorithm=SHA1&digits=6&period=30");
}

TEST(BrowserOtp, AcceptsOneStepEitherSideOnly) {
  for (const auto offset : {-1, 0, 1}) {
    disk_t d;
    d.enable();
    authority_t a {d.io()};
    EXPECT_EQ(a.verify(code(k_now + offset * k_step_s), k_now), verify_e::ok) << offset;
  }
  for (const auto offset : {-2, 2}) {
    disk_t d;
    d.enable();
    authority_t a {d.io()};
    EXPECT_EQ(a.verify(code(k_now + offset * k_step_s), k_now), verify_e::denied) << offset;
  }
}

TEST(BrowserOtp, OnlySixDigitsAreACode) {
  disk_t d;
  d.enable();
  authority_t a {d.io()};
  const auto good = code(k_now);
  for (const auto &bad : {std::string {}, good.substr(1), good + "0", " " + good.substr(1), good.substr(1) + "x", good + std::string(1, '\0')}) {
    EXPECT_EQ(a.verify(bad, k_now), verify_e::denied);
  }
  EXPECT_EQ(a.verify(good, k_now), verify_e::ok);
}

TEST(BrowserOtp, ACodeWorksOnceAndOlderOnesStopWorking) {
  disk_t d;
  d.enable();
  authority_t a {d.io()};
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::ok);
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::denied);
  EXPECT_EQ(a.verify(code(k_now - k_step_s), k_now), verify_e::denied);  // 還在容許範圍，但比用過的舊
  EXPECT_EQ(a.verify(code(k_now + k_step_s), k_now), verify_e::ok);
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::denied);
}

TEST(BrowserOtp, ClockMovedBackCannotReuseCodes) {
  disk_t d;
  d.enable();
  authority_t a {d.io()};
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::ok);
  EXPECT_EQ(a.verify(code(k_now - 3600), k_now - 3600), verify_e::denied);
  EXPECT_EQ(a.verify(code(k_now), k_now - 10), verify_e::denied);
  EXPECT_EQ(a.verify(code(k_now), -5), verify_e::denied);
  EXPECT_EQ(a.verify(code(k_now + 60), k_now + 60), verify_e::ok);  // 時間追上來就恢復
}

TEST(BrowserOtp, StateSurvivesARestart) {
  disk_t d;
  d.enable();
  {
    authority_t a {d.io()};
    EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::ok);
    EXPECT_EQ(a.verify(wrong_code(k_now), k_now), verify_e::denied);
  }
  authority_t b {d.io()};
  EXPECT_EQ(b.verify(code(k_now), k_now), verify_e::denied);
  EXPECT_EQ(parse(*d.file)->failures, 2);
  EXPECT_EQ(b.verify(code(k_now + 30), k_now + 30), verify_e::ok);
}

TEST(BrowserOtp, ThirtyWrongCodesInARowTurnItOff) {
  disk_t d;
  d.enable();
  const auto bad = wrong_code(k_now);
  for (int i = 1; i < k_max_failures; ++i) {
    authority_t a {d.io()};  // 每次都像剛重新啟動
    EXPECT_EQ(a.verify(bad, k_now), verify_e::denied) << i;
  }
  authority_t a {d.io()};
  EXPECT_EQ(a.state(), state_e::on);
  EXPECT_EQ(a.verify(bad, k_now), verify_e::locked_now);
  EXPECT_EQ(a.state(), state_e::locked);
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::denied);
  authority_t b {d.io()};
  EXPECT_EQ(b.state(), state_e::locked);
  EXPECT_EQ(b.verify(code(k_now), k_now), verify_e::denied);

  EXPECT_TRUE(b.reopen());
  EXPECT_EQ(b.state(), state_e::on);
  EXPECT_EQ(b.verify(code(k_now), k_now), verify_e::ok);
}

TEST(BrowserOtp, OneSuccessClearsTheCount) {
  disk_t d;
  d.enable();
  authority_t a {d.io()};
  for (int i = 1; i < k_max_failures; ++i) {
    a.verify(wrong_code(k_now), k_now);
  }
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::ok);
  EXPECT_EQ(parse(*d.file)->failures, 0);
  for (int i = 1; i < k_max_failures; ++i) {
    EXPECT_EQ(a.verify(wrong_code(k_now), k_now), verify_e::denied);
  }
  EXPECT_EQ(a.state(), state_e::on);
}

TEST(BrowserOtp, ReopeningDoesNotReviveUsedCodes) {
  disk_t d;
  d.enable();
  authority_t a {d.io()};
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::ok);
  for (int i = 0; i < k_max_failures; ++i) {
    a.verify(wrong_code(k_now), k_now);
  }
  EXPECT_TRUE(a.reopen());
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::denied);
}

TEST(BrowserOtp, UnwritableDiskNeverPairsAndStillCounts) {
  disk_t d;
  d.enable();
  authority_t a {d.io()};
  d.writable = false;
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::storage_failed);
  for (int i = 0; i < k_max_failures; ++i) {
    a.verify(wrong_code(k_now), k_now);
  }
  EXPECT_EQ(a.state(), state_e::locked);
  d.writable = true;
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::denied);

  // 存不下新的就不可以說已經換了
  d.writable = false;
  EXPECT_TRUE(a.begin_setup(k_now));
  EXPECT_EQ(a.confirm_setup(code(k_now), k_now), confirm_e::storage_failed);
  EXPECT_EQ(a.state(), state_e::locked);
  EXPECT_FALSE(a.disable());
  EXPECT_FALSE(a.reopen());
}

TEST(BrowserOtp, SameCodeAtTheSameTimePairsOnlyOnce) {
  for (int round = 0; round < 50; ++round) {
    disk_t d;
    d.enable();
    authority_t a {d.io()};
    const auto c = code(k_now);
    std::atomic<int> ready {0};
    std::atomic<int> accepted {0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
      threads.emplace_back([&]() {
        ++ready;
        while (ready < 4) {
        }
        accepted += a.verify(c, k_now) == verify_e::ok ? 1 : 0;
      });
    }
    for (auto &t : threads) {
      t.join();
    }
    EXPECT_EQ(accepted, 1);
    EXPECT_EQ(parse(*d.file)->failures, 3);  // 後到的三個都算數，沒有互相蓋掉
  }
}

TEST(BrowserOtp, SetupNeedsAMatchingCodeBeforeAnythingIsSaved) {
  disk_t d;
  authority_t a {d.io()};
  EXPECT_EQ(a.confirm_setup(code(k_now), k_now), confirm_e::expired);  // 還沒開始
  const auto secret = a.begin_setup(k_now);
  ASSERT_TRUE(secret);
  EXPECT_EQ(*secret, base32(k_rfc_secret));
  EXPECT_FALSE(d.file);
  EXPECT_EQ(a.state(), state_e::off);
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::denied);
  EXPECT_EQ(a.confirm_setup(wrong_code(k_now), k_now), confirm_e::wrong);
  EXPECT_EQ(a.confirm_setup(code(k_now), k_now), confirm_e::ok);
  EXPECT_EQ(a.state(), state_e::on);
  // 確認用掉的那一組不可以再拿來配對
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::denied);
  EXPECT_EQ(a.verify(code(k_now + 30), k_now + 30), verify_e::ok);
  EXPECT_EQ(a.confirm_setup(code(k_now + 60), k_now + 60), confirm_e::expired);
}

TEST(BrowserOtp, SetupExpiresAndCanBeCancelled) {
  disk_t d;
  authority_t a {d.io()};
  ASSERT_TRUE(a.begin_setup(k_now));
  const auto later = k_now + k_setup_ttl_s;
  EXPECT_EQ(a.confirm_setup(code(later), later), confirm_e::expired);
  ASSERT_TRUE(a.begin_setup(k_now));
  EXPECT_EQ(a.confirm_setup(code(k_now - 60), k_now - 60), confirm_e::expired);  // 時鐘往回調
  ASSERT_TRUE(a.begin_setup(k_now));
  EXPECT_TRUE(a.disable());
  EXPECT_EQ(a.confirm_setup(code(k_now), k_now), confirm_e::expired);
  ASSERT_TRUE(a.begin_setup(k_now));
  d.writable = false;
  EXPECT_EQ(a.confirm_setup(code(k_now), k_now), confirm_e::storage_failed);
  EXPECT_EQ(a.state(), state_e::off);
}

TEST(BrowserOtp, ANewKeyReplacesTheOldOneOnlyOnceConfirmed) {
  disk_t d;
  d.enable();
  authority_t a {d.io()};
  ASSERT_TRUE(a.begin_setup(k_now));
  // 設定到一半就離開或取消：不可以變成不用輸入
  EXPECT_EQ(a.state(), state_e::on);
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::ok);
  a.cancel_setup();
  EXPECT_EQ(a.state(), state_e::on);
  EXPECT_EQ(a.confirm_setup(code(k_now + 30), k_now + 30), confirm_e::expired);
  ASSERT_TRUE(a.begin_setup(k_now + 30));
  EXPECT_EQ(a.confirm_setup(code(k_now + 30), k_now + 30), confirm_e::ok);
  EXPECT_EQ(a.verify(code(k_now + 30), k_now + 30), verify_e::denied);
}

TEST(BrowserOtp, DamagedFilesAreNotGuessedAt) {
  record_t r;
  r.secret = k_rfc_secret;
  r.last_step = 7;
  r.failures = 3;
  const auto good = nlohmann::json::parse(dump(r));
  const auto back = parse(good.dump());
  ASSERT_TRUE(back);
  EXPECT_EQ(back->secret, k_rfc_secret);
  EXPECT_EQ(back->last_step, 7);
  EXPECT_EQ(back->failures, 3);
  EXPECT_FALSE(back->locked);
  for (const auto *key : {"secret", "lastStep", "failures", "locked"}) {
    auto j = good;
    j.erase(key);
    EXPECT_FALSE(parse(j.dump())) << key;
    j[key] = nullptr;
    EXPECT_FALSE(parse(j.dump())) << key;
  }
  for (const auto &[key, value] : std::vector<std::pair<std::string, nlohmann::json>> {{"secret", "00"}, {"secret", std::string(40, 'z')}, {"lastStep", -1}, {"failures", -1}, {"lastStep", 1.5}}) {
    auto j = good;
    j[key] = value;
    EXPECT_FALSE(parse(j.dump())) << key;
  }
  EXPECT_FALSE(parse(""));
  EXPECT_FALSE(parse("[]"));
  auto j = good;
  j["failures"] = 5'000'000'000;  // 只有次數被改大也照樣停用
  EXPECT_TRUE(parse(j.dump())->locked);

  disk_t d;
  d.file = "{";
  authority_t a {d.io()};
  EXPECT_EQ(a.state(), state_e::locked);  // 讀不出來不等於沒有啟用
  EXPECT_EQ(a.verify(code(k_now), k_now), verify_e::denied);
}
