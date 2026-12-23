/**
 * @file tests/unit/test_nvenc_open_lock.cpp
 * @brief §REVIEW-1223 R5-2：宣告 NVENC 版本與開 session 不會被別的執行緒插進來（src/nvenc/nvenc_open_lock.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_nvenc_open_lock（只依賴標頭）。
 */
#include "../tests_common.h"

#include <atomic>
#include <src/nvenc/nvenc_open_lock.h>
#include <thread>

namespace {
  enum status_e {
    ok = 0,
    out_of_memory = 10,
    invalid_version = 15,
  };

  // 驅動的行為：開 session 時看行程內最後一次宣告的版本
  struct fake_driver_t {
    std::atomic<int> declared {0};

    status_e open(int api) const {
      return declared.load() == api ? ok : invalid_version;
    }
  };
}  // namespace

// 兩條執行緒各用自己的版本一直開：每一次都要一次就成功，不靠重試
TEST(NvencOpenLock, DeclareAndOpenAreOneStep) {
  fake_driver_t driver;
  std::atomic<int> retries {0};
  std::atomic<int> failures {0};
  auto run = [&](int api) {
    for (int i = 0; i < 2000; ++i) {
      int declares = 0;
      const auto st = nvenc::declare_and_open(
        invalid_version,
        [&] {
          ++declares;
          driver.declared = api;
          std::this_thread::yield();
        },
        [&] {
          return driver.open(api);
        }
      );
      retries += declares - 1;
      failures += st != ok;
    }
  };
  std::thread flat {run, 12};
  std::thread vr {run, 13};
  flat.join();
  vr.join();
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(retries.load(), 0);
}

// 鎖管不到的（FFmpeg 的 NVENC）剛好在中間宣告：再宣告一次重試
TEST(NvencOpenLock, RetriesWhenSomeoneOutsideTheLockDeclares) {
  fake_driver_t driver;
  int opens = 0;
  const auto st = nvenc::declare_and_open(
    invalid_version,
    [&] {
      driver.declared = 13;
      if (opens < 2) {
        driver.declared = 12;  // 外面插進來
      }
    },
    [&] {
      ++opens;
      return driver.open(13);
    }
  );
  EXPECT_EQ(st, ok);
  EXPECT_EQ(opens, 3);
}

TEST(NvencOpenLock, GivesUpAfterTheLimit) {
  int opens = 0;
  const auto st = nvenc::declare_and_open(
    invalid_version,
    [] {
    },
    [&] {
      ++opens;
      return invalid_version;
    }
  );
  EXPECT_EQ(st, invalid_version);
  EXPECT_EQ(opens, nvenc::k_open_attempts);
}

// 別的錯誤不重試，鎖也放得掉
TEST(NvencOpenLock, OtherErrorsAreNotRetried) {
  int opens = 0;
  const auto st = nvenc::declare_and_open(
    invalid_version,
    [] {
    },
    [&] {
      ++opens;
      return out_of_memory;
    }
  );
  EXPECT_EQ(st, out_of_memory);
  EXPECT_EQ(opens, 1);
  EXPECT_TRUE(nvenc::version_mutex().try_lock());
  nvenc::version_mutex().unlock();
}
