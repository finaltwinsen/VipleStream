/**
 * @file tests/unit/test_dualgpu_upload_par.cpp
 * @brief §UPLOAD-PAR：第二張卡上傳輔助執行緒佇列、等待與範圍切割（tools/linux_vr/dualgpu/viple_layer_upload_par.h）。
 */
#include <gtest/gtest.h>
#include <tools/linux_vr/dualgpu/viple_layer_upload_par.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using namespace viple_dual_upload;

TEST(DualGpuUploadPar, SplitRangeCoversExactlyAndRespectsChunk) {
  const auto v = split_range(100, 300001, 65536);
  ASSERT_FALSE(v.empty());
  EXPECT_EQ(v.front().off, 100u);
  uint64_t p = 100;
  for (const auto &s : v) {
    EXPECT_EQ(s.off, p);
    EXPECT_GT(s.len, 0u);
    EXPECT_LE(s.len, 65536u);
    p += s.len;
  }
  EXPECT_EQ(p, 300101u);
  EXPECT_TRUE(split_range(7, 0, 4096).empty());
  const auto tiny = split_range(0, 10, 0);  // max_chunk 0 當成 1，不可以無限迴圈
  ASSERT_EQ(tiny.size(), 10u);
  for (const auto &s : tiny) EXPECT_EQ(s.len, 1u);
}

TEST(DualGpuUploadPar, SmallTransfersStayOnCallingThread) {
  EXPECT_FALSE(should_parallelize(true, 0));
  EXPECT_FALSE(should_parallelize(true, kInlineThreshold - 1));
  EXPECT_FALSE(should_parallelize(false, kInlineThreshold * 4));
  EXPECT_TRUE(should_parallelize(true, kInlineThreshold));
  EXPECT_TRUE(should_parallelize(true, kInlineThreshold * 4));
}

TEST(DualGpuUploadPar, WaitRangeAndWaitKeyMatchPendingCopies) {
  std::vector<uint8_t> src(16384, 0x5a), dst(16384, 0);
  UploadWorker w;
  w.copy_async(dst.data(), src.data(), 0, src.size(), src.data());
  w.wait_range(src.data(), 0, 4096);
  w.wait_key(src.data());
  w.wait_all();
  EXPECT_EQ(dst, src);
  // 沒有工作時也不會卡住
  w.wait_range(src.data() + 1, 0, 100);
  w.wait_key(nullptr);
}

TEST(DualGpuUploadPar, StressRewriteSameSegmentWithChangingSourceAndDisable) {
  constexpr uint64_t kBytes = 512 * 1024;
  constexpr size_t kWords = kBytes / sizeof(uint64_t);
  std::vector<uint64_t> source(kWords, 0), frozen(kWords, 0), dst_a(kWords, 0), dst_b(kWords, 0);
  UploadWorker worker;
  std::mutex src_mu;
  std::atomic<bool> stop {false};
  std::atomic<uint64_t> version {0};
  std::thread writer([&] {
    uint64_t v = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      {
        std::lock_guard<std::mutex> lk(src_mu);
        v++;
        version.store(v, std::memory_order_relaxed);
        for (size_t i = 0; i < kWords; i++) source[i] = v;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
  });
  const auto spans = split_range(0, kBytes, kChunkBytes);
  ASSERT_GT(spans.size(), 1u);
  for (int iter = 0; iter < 32; iter++) {
    // 同一段 last 要重寫之前，先等上一次從它寫第二張卡的工作做完
    worker.wait_range(frozen.data(), 0, kBytes);
    uint64_t expected = 0;
    {
      std::lock_guard<std::mutex> lk(src_mu);
      std::memcpy(frozen.data(), source.data(), (size_t) kBytes);
      expected = version.load(std::memory_order_relaxed);
    }
    // 啟動時來源一定是同一個版本（writer 一直在改成新版本，只有來源剛好被鎖住時定格）
    ASSERT_EQ(frozen.front(), expected);
    ASSERT_EQ(frozen[kWords / 2], expected);
    ASSERT_EQ(frozen.back(), expected);
    // 像 layer 一樣：每段先寫第一張卡，再把從 last 寫第二張卡排給輔助執行緒
    for (const auto &s : spans) {
      std::memcpy(reinterpret_cast<uint8_t *>(dst_a.data()) + s.off, reinterpret_cast<const uint8_t *>(frozen.data()) + s.off, (size_t) s.len);
      worker.copy_async(dst_b.data(), frozen.data(), s.off, s.len, frozen.data());
    }
    if (iter == 13) {
      // 中途停用：先把已排的做完，之後的 copy_async 直接在呼叫端做
      worker.set_enabled(false);
      ASSERT_FALSE(worker.enabled());
    }
    if (iter % 8 == 0) {
      worker.wait_all();
      ASSERT_EQ(0, std::memcmp(dst_a.data(), dst_b.data(), (size_t) kBytes)) << "iter=" << iter;
      ASSERT_EQ(0, std::memcmp(dst_a.data(), frozen.data(), (size_t) kBytes)) << "iter=" << iter;
      bool uniform = true;
      for (size_t i = 0; i < kWords; i++) uniform = uniform && dst_b[i] == expected;
      ASSERT_TRUE(uniform) << "iter=" << iter;
    }
  }
  stop.store(true, std::memory_order_relaxed);
  writer.join();
  worker.wait_all();
  EXPECT_EQ(0, std::memcmp(dst_a.data(), dst_b.data(), (size_t) kBytes));
  EXPECT_EQ(0, std::memcmp(dst_a.data(), frozen.data(), (size_t) kBytes));
  const UploadWorker::Stats st = worker.stats();
  EXPECT_GT(st.jobs, 0u);
  EXPECT_GT(st.bytes, 0u);
  EXPECT_GT(st.copy_ns, 0u);
  EXPECT_GT(st.inline_jobs, 0u);
  worker.shutdown();
  worker.shutdown();  // 可重複
}
