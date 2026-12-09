/**
 * @file tests/unit/test_thread_scratch.cpp
 * @brief §TLS-EXIT：util::thread_scratch（src/thread_scratch.h）。
 *
 * 重點是第一個測試：執行緒結束時物件的解構子執行當下，物件所在的 heap 區塊仍然是配置中的。帶解構子的
 * static thread_local 在 MinGW（emutls＋winpthreads）上做不到這點——解構子在 emutls 已經 free 掉儲存區之後才跑
 * （2.0.545 場次結束崩潰）。只看物件內容不準（LFH 啟用後 free 不一定蓋掉內容），所以 Windows 上記下區塊起點、
 * 解構時用 HeapValidate 判斷。
 */
#include "../tests_common.h"

#include <src/thread_scratch.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
  #include <windows.h>
#endif

namespace {
  std::atomic<int> g_constructed {0};
  std::atomic<int> g_destroyed {0};
  std::atomic<int> g_destroyed_live {0};  ///< 解構當下，物件所在的 heap 區塊仍在配置中

  std::mutex g_mtx;
  std::map<const void *, void *> g_block_of;  ///< 物件位址 → 所在 heap 區塊起點（旁表：物件本身被釋放後內容不可信）

#ifdef _WIN32
  /// 物件所在的 heap 區塊起點：new 出來的就是物件位址；emutls 的區塊在物件前 8 個位元組（libgcc emutls_alloc，align <= 8）
  void *find_block(const void *obj) {
    HANDLE heap = GetProcessHeap();
    if (HeapValidate(heap, 0, obj)) {
      return const_cast<void *>(obj);
    }
    auto *prev = static_cast<const char *>(obj) - sizeof(void *);
    if (HeapValidate(heap, 0, prev)) {
      return const_cast<char *>(prev);
    }
    return nullptr;
  }

  bool block_live(void *block) {
    return block != nullptr && HeapValidate(GetProcessHeap(), 0, block);
  }
#else
  void *find_block(const void *obj) {
    return const_cast<void *>(obj);
  }

  bool block_live(void *) {
    return true;  // 非 Windows 只檢查次數
  }
#endif

  struct probe_t {
    std::vector<char> payload = std::vector<char>(4096, 'x');

    probe_t() {
      ++g_constructed;
      std::lock_guard lk(g_mtx);
      g_block_of[this] = find_block(this);
    }

    ~probe_t() {
      void *block = nullptr;
      {
        std::lock_guard lk(g_mtx);
        block = g_block_of[this];
      }
      if (block_live(block)) {
        ++g_destroyed_live;
      }
      ++g_destroyed;
    }
  };

  struct tag_a;
  struct tag_b;

  void reset_counters() {
    g_constructed = 0;
    g_destroyed = 0;
    g_destroyed_live = 0;
    std::lock_guard lk(g_mtx);
    g_block_of.clear();
  }
}  // namespace

TEST(ThreadScratchTests, DestroyedWhileStorageStillAllocated) {
  reset_counters();
  for (int i = 0; i < 8; ++i) {
    std::thread t([] {
      auto &p = util::thread_scratch<probe_t>();
      p.payload[0] = 'y';
    });
    t.join();
  }
  EXPECT_EQ(g_constructed.load(), 8);
  EXPECT_EQ(g_destroyed.load(), 8);
  EXPECT_EQ(g_destroyed_live.load(), 8);
}

TEST(ThreadScratchTests, SameInstanceWithinThreadAndSeparatePerTag) {
  reset_counters();
  std::thread t([] {
    auto &a1 = util::thread_scratch<probe_t, tag_a>();
    auto &a2 = util::thread_scratch<probe_t, tag_a>();
    auto &b = util::thread_scratch<probe_t, tag_b>();
    EXPECT_EQ(&a1, &a2);
    EXPECT_NE(&a1, &b);
  });
  t.join();
  EXPECT_EQ(g_constructed.load(), 2);
  EXPECT_EQ(g_destroyed.load(), 2);
  EXPECT_EQ(g_destroyed_live.load(), 2);
}

TEST(ThreadScratchTests, SeparateInstancePerThread) {
  reset_counters();
  const probe_t *seen[2] = {nullptr, nullptr};
  std::atomic<int> ready {0};
  auto body = [&](int i) {
    seen[i] = &util::thread_scratch<probe_t>();
    ++ready;
    while (ready.load() < 2) {
      std::this_thread::yield();
    }
  };
  std::thread t0(body, 0);
  std::thread t1(body, 1);
  t0.join();
  t1.join();
  EXPECT_NE(seen[0], seen[1]);
  EXPECT_EQ(g_destroyed_live.load(), 2);
}
