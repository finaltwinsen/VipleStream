/**
 * @file tests/unit/test_published_value.cpp
 * @brief §REVIEW-1213 U092#4：http::unique_id 經 published_value_t 發布，relay 執行緒讀複本、不與 nvhttp 的寫入競爭。
 */
#include "../tests_common.h"

#include <src/published_value.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using util::published_value_t;

TEST(PublishedValue, EmptyUntilSet) {
  published_value_t<std::string> v;
  EXPECT_TRUE(v.get().empty());
  v.set("0123456789abcdef0123456789abcdef0123");
  EXPECT_EQ(v.get(), "0123456789abcdef0123456789abcdef0123");
}

TEST(PublishedValue, LaterSetReplaces) {
  // load_state() 先寫一個新產生的 UUID，再在讀到檔案時換成檔案裡的：讀取端要看到最後一次。
  published_value_t<std::string> v;
  v.set("generated-uuid-aaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  v.set("stored-uuid-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
  EXPECT_EQ(v.get(), "stored-uuid-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
}

TEST(PublishedValue, ConcurrentReadersSeeOnlyWholeValues) {
  // 寫入端反覆換兩個長字串（超過 SSO，會換 heap buffer），讀取端只能看到空字串或兩者之一，不會看到半個。
  const std::string a(40, 'a');
  const std::string b(48, 'b');
  published_value_t<std::string> v;
  std::atomic<bool> stop {false};
  std::atomic<int> bad {0};
  std::atomic<long> reads {0};

  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        const auto s = v.get();
        if (!s.empty() && s != a && s != b) {
          bad.fetch_add(1);
        }
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (int i = 0; i < 20000; ++i) {
    v.set((i & 1) ? a : b);
  }
  // §REVIEW-1215 SV-R087：滿載或單核時讀取執行緒可能還沒跑到第一次 get；設 stop 前先等到至少讀過一次（最多 5 秒），斷言不變
  const auto reads_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (reads.load(std::memory_order_relaxed) == 0 && std::chrono::steady_clock::now() < reads_deadline) {
    std::this_thread::yield();
  }
  stop = true;
  for (auto &t : readers) {
    t.join();
  }
  EXPECT_EQ(bad.load(), 0);
  EXPECT_GT(reads.load(), 0);
}

TEST(PublishedValue, ReaderPollingSeesValuePublishedByOtherThread) {
  // relay 執行緒的等法：輪詢 get() 直到非空。寫入端在另一條執行緒 set 之後，輪詢一定會結束並拿到完整值。
  published_value_t<std::string> v;
  const std::string uuid = "6f1c2b3a-0000-4000-8000-123456789abc";
  std::thread writer([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    v.set(uuid);
  });
  std::string got;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((got = v.get()).empty() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  writer.join();
  EXPECT_EQ(got, uuid);
}
