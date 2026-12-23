/**
 * @file tests/unit/test_retry_load.cpp
 * @brief §REVIEW-1223 R5-3：函式庫第一次載入失敗，之後還會再試（src/retry_load.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_retry_load（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/retry_load.h>
#include <string>

using namespace std::chrono_literals;

namespace {
  int loads = 0;
  bool present = false;
  std::string reason = "missing";

  struct fake_lib_t {
    bool ready = false;
    std::string error;

    bool load() {
      ++loads;
      ready = present;
      if (!ready) {
        error = reason;
      }
      return ready;
    }
  };

  void reset() {
    loads = 0;
    present = false;
    reason = "missing";
  }

  const auto t0 = std::chrono::steady_clock::time_point {} + 1h;
}  // namespace

// 重現：服務執行中才裝好驅動。原本的 call_once 之後一直是失敗
TEST(RetryLoad, SucceedsOnceTheLibraryAppears) {
  reset();
  retry_load::holder_t<fake_lib_t> h;
  EXPECT_FALSE(h.get(t0).ready);
  present = true;
  EXPECT_TRUE(h.get(t0 + retry_load::k_retry_interval).ready);
  EXPECT_EQ(loads, 2);
}

TEST(RetryLoad, DoesNotRetryOnEveryCall) {
  reset();
  retry_load::holder_t<fake_lib_t> h;
  for (int i = 0; i < 50; ++i) {
    EXPECT_FALSE(h.get(t0 + i * 10ms).ready);
  }
  EXPECT_EQ(loads, 1);
}

TEST(RetryLoad, SuccessIsFinal) {
  reset();
  present = true;
  retry_load::holder_t<fake_lib_t> h;
  auto *first = &h.get(t0);
  present = false;
  EXPECT_EQ(&h.get(t0 + 1h), first);
  EXPECT_EQ(loads, 1);
}

// 拿著舊的失敗結果的人不受影響；同一個原因不會一直多出新物件
TEST(RetryLoad, OldFailureStaysValid) {
  reset();
  retry_load::holder_t<fake_lib_t> h;
  auto &old = h.get(t0);
  EXPECT_EQ(&h.get(t0 + 10s), &old);
  reason = "too old";
  auto &newer = h.get(t0 + 20s);
  EXPECT_NE(&newer, &old);
  EXPECT_EQ(newer.error, "too old");
  present = true;
  EXPECT_TRUE(h.get(t0 + 30s).ready);
  EXPECT_FALSE(old.ready);
  EXPECT_EQ(old.error, "missing");
}
