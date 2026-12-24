/**
 * @file tests/unit/test_media_work_slots.cpp
 * @brief §MEDIA-WORK-SLOTS：目錄、縮圖與 Range 串流的名額分開計數（src/media_work_slots.h）。
 */
#include <gtest/gtest.h>

#include <src/media_work_slots.h>

#include <chrono>
#include <future>
#include <thread>

using namespace media_work_slots;

TEST(MediaWorkSlotsTest, DefaultLimitsAreSeparate) {
  const limits_t limits;
  EXPECT_EQ(limits.short_jobs, 8);
  EXPECT_EQ(limits.range_streams, 8);
  EXPECT_EQ(limits.thumbnails, 4);
}

// 等 client 讀走時讓出讀檔名額，但開著的連線總數仍有上限
TEST(MediaWorkSlotsTest, OpenConnectionsStayCappedWhileReadersYield) {
  slots_t slots(limits_t {1, 1, 1, 2});
  lease_t openA(slots, kind_e::range_open), openB(slots, kind_e::range_open), openC(slots, kind_e::range_open);
  lease_t readA(slots, kind_e::range_stream), readB(slots, kind_e::range_stream);
  EXPECT_TRUE(openA.try_acquire() && readA.try_acquire());
  readA.release();
  EXPECT_TRUE(openB.try_acquire() && readB.try_acquire());
  readB.release();
  EXPECT_FALSE(openC.try_acquire());
  EXPECT_EQ(slots.snapshot().ranges_open, 2);
  openA.release();
  EXPECT_TRUE(openC.try_acquire());
}

TEST(MediaWorkSlotsTest, RangeFullDoesNotBlockShortOrThumb) {
  slots_t slots;
  for (int i = 0; i < 8; i++) {
    ASSERT_TRUE(slots.try_acquire(kind_e::range_stream));
  }
  counts_t busy;
  EXPECT_FALSE(slots.try_acquire(kind_e::range_stream, &busy));
  EXPECT_EQ(busy.range_streams, 8);
  EXPECT_EQ(busy.short_jobs, 0);
  EXPECT_EQ(busy.thumbnails, 0);

  // Range 滿了，目錄與縮圖還是有自己的名額。
  EXPECT_TRUE(slots.try_acquire(kind_e::short_job));
  EXPECT_TRUE(slots.try_acquire(kind_e::thumbnail));
  EXPECT_EQ(slots.snapshot().range_streams, 8);
  EXPECT_EQ(slots.snapshot().short_jobs, 1);
  EXPECT_EQ(slots.snapshot().thumbnails, 1);

  slots.release(kind_e::range_stream);
  EXPECT_TRUE(slots.try_acquire(kind_e::range_stream));
}

TEST(MediaWorkSlotsTest, ShortAndThumbLimitsAreEnforcedIndependently) {
  slots_t slots(limits_t {2, 1, 2});

  ASSERT_TRUE(slots.try_acquire(kind_e::short_job));
  ASSERT_TRUE(slots.try_acquire(kind_e::short_job));
  counts_t busy;
  EXPECT_FALSE(slots.try_acquire(kind_e::short_job, &busy));
  EXPECT_EQ(busy.short_jobs, 2);
  EXPECT_EQ(busy.range_streams, 0);

  EXPECT_TRUE(slots.try_acquire(kind_e::thumbnail));
  EXPECT_TRUE(slots.try_acquire(kind_e::thumbnail));
  EXPECT_FALSE(slots.try_acquire(kind_e::thumbnail, &busy));
  EXPECT_EQ(busy.thumbnails, 2);

  EXPECT_TRUE(slots.try_acquire(kind_e::range_stream));
  EXPECT_FALSE(slots.try_acquire(kind_e::range_stream));
  EXPECT_EQ(slots.snapshot().range_streams, 1);

  slots.release(kind_e::short_job);
  slots.release(kind_e::thumbnail);
  slots.release(kind_e::range_stream);
  EXPECT_EQ(slots.snapshot().short_jobs, 1);
  EXPECT_EQ(slots.snapshot().thumbnails, 1);
  EXPECT_EQ(slots.snapshot().range_streams, 0);
}

TEST(MediaWorkSlotsTest, LeaseReleasesOnDestructionAndFailedTryChangesNothing) {
  slots_t slots(limits_t {1, 1, 1});
  {
    lease_t lease(slots, kind_e::range_stream);
    ASSERT_TRUE(lease.try_acquire());
    EXPECT_TRUE(lease.held());
    EXPECT_EQ(slots.snapshot().range_streams, 1);

    lease_t blocked(slots, kind_e::range_stream);
    counts_t full;
    EXPECT_FALSE(blocked.try_acquire(&full));
    EXPECT_EQ(full.range_streams, 1);
    EXPECT_FALSE(blocked.held());
    EXPECT_EQ(slots.snapshot().range_streams, 1);
  }
  EXPECT_EQ(slots.snapshot().range_streams, 0);

  lease_t again(slots, kind_e::range_stream);
  EXPECT_TRUE(again.try_acquire());
  EXPECT_EQ(slots.snapshot().range_streams, 1);
}

TEST(MediaWorkSlotsTest, YieldLetsOthersInAndResumeWaitsForRoom) {
  // Range worker 等 client 讀走一塊時先還名額；回頭讀下一塊前再拿，滿了要等別人放掉。
  slots_t slots(limits_t {1, 1, 1});
  lease_t first(slots, kind_e::range_stream);
  ASSERT_TRUE(first.try_acquire());
  first.release();
  EXPECT_EQ(slots.snapshot().range_streams, 0);

  lease_t second(slots, kind_e::range_stream);
  ASSERT_TRUE(second.try_acquire());
  EXPECT_EQ(slots.snapshot().range_streams, 1);

  std::promise<void> resumed;
  auto resumedFuture = resumed.get_future();
  std::thread waiter([&]() {
    first.acquire();
    resumed.set_value();
  });
  EXPECT_EQ(resumedFuture.wait_for(std::chrono::milliseconds(30)), std::future_status::timeout);

  second.release();
  ASSERT_EQ(resumedFuture.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  waiter.join();
  EXPECT_EQ(slots.snapshot().range_streams, 1);
  first.release();
  EXPECT_EQ(slots.snapshot().range_streams, 0);
}
