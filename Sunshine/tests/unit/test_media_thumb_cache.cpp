/**
 * @file tests/unit/test_media_thumb_cache.cpp
 * @brief Test src/media_thumb_cache.h：有上限的縮圖快取、負面結果過期、同鍵單飛與新檔案不存。
 */
#include <gtest/gtest.h>

#include <src/media_thumb_cache.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

  namespace tc = media_share::thumb_cache;

  tc::key_t make_key(const char *path, std::uint64_t id_a = 1, std::uint64_t id_b = 2, std::uint64_t size = 1000, std::int64_t mtime = 1000) {
    tc::key_t k;
    k.path = path;
    k.id_a = id_a;
    k.id_b = id_b;
    k.size = size;
    k.mtime = mtime;
    return k;
  }

  tc::result_t ok_result(const std::string &data, const std::string &type = "image/jpeg") {
    tc::result_t r;
    r.ok = true;
    r.value = std::make_shared<tc::value_t>(tc::value_t {data, type});
    return r;
  }

  tc::result_t fail_result(const std::string &error) {
    tc::result_t r;
    r.ok = false;
    r.error = error;
    return r;
  }

  void store_success(tc::cache_t &cache, const tc::key_t &key, const std::string &data, std::int64_t wall_s, std::int64_t mono_ms) {
    const auto q = cache.acquire(key, mono_ms);
    ASSERT_EQ(q.kind, tc::kind_e::leader);
    cache.finish(key, q.flight, ok_result(data), wall_s, mono_ms);
  }

  void store_failure(tc::cache_t &cache, const tc::key_t &key, const std::string &error, std::int64_t wall_s, std::int64_t mono_ms) {
    const auto q = cache.acquire(key, mono_ms);
    ASSERT_EQ(q.kind, tc::kind_e::leader);
    cache.finish(key, q.flight, fail_result(error), wall_s, mono_ms);
  }

  tc::config_t test_config() {
    tc::config_t cfg;
    cfg.quiet_after_s = 0;
    return cfg;
  }

}  // namespace

TEST(MediaThumbCacheTest, KeyAndFreshnessRules) {
  const auto k = make_key("/videos/a.mp4");
  EXPECT_TRUE(k == make_key("/videos/a.mp4"));
  EXPECT_FALSE(k == make_key("/videos/b.mp4"));
  EXPECT_FALSE(k == make_key("/videos/a.mp4", 9));
  EXPECT_FALSE(k == make_key("/videos/a.mp4", 1, 9));
  EXPECT_FALSE(k == make_key("/videos/a.mp4", 1, 2, 999));
  EXPECT_FALSE(k == make_key("/videos/a.mp4", 1, 2, 1000, 1001));

  EXPECT_TRUE(tc::usable(k));
  EXPECT_FALSE(tc::usable(make_key("")));
  EXPECT_FALSE(tc::usable(make_key("/videos/a.mp4", 1, 2, 1000, 0)));

  // 修改時間太新（可能還在寫）或比現在晚都不存；距離滿 quiet 秒才存
  EXPECT_FALSE(tc::should_store(k, 1119, 120));
  EXPECT_TRUE(tc::should_store(k, 1120, 120));
  EXPECT_FALSE(tc::should_store(k, 999, 120));
  EXPECT_FALSE(tc::should_store(make_key("/videos/a.mp4", 1, 2, 1000, 0), 2000, 120));
  EXPECT_TRUE(tc::should_store(k, 1000, 0));
  EXPECT_FALSE(tc::should_store(k, 999, 0));
}

TEST(MediaThumbCacheTest, HitPreservesTypeAndAnyKeyChangeMisses) {
  auto cfg = test_config();
  cfg.max_entries = 4;
  cfg.max_bytes = 1000;
  tc::cache_t cache(cfg);
  const auto key = make_key("/videos/a.mp4");
  store_success(cache, key, "jpeg-data", 2000, 10);
  ASSERT_EQ(cache.entries(), 1u);
  ASSERT_EQ(cache.bytes(), 9u);

  const auto hit = cache.lookup(key, 11);
  ASSERT_EQ(hit.kind, tc::kind_e::hit);
  ASSERT_TRUE(hit.value);
  EXPECT_EQ(hit.value->data, "jpeg-data");
  EXPECT_EQ(hit.value->content_type, "image/jpeg");

  EXPECT_EQ(cache.lookup(make_key("/videos/b.mp4"), 11).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.lookup(make_key("/videos/a.mp4", 9), 11).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.lookup(make_key("/videos/a.mp4", 1, 9), 11).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.lookup(make_key("/videos/a.mp4", 1, 2, 999), 11).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.lookup(make_key("/videos/a.mp4", 1, 2, 1000, 1001), 11).kind, tc::kind_e::miss);
}

TEST(MediaThumbCacheTest, CountLimitEvictsLeastRecentlyUsedAndReplacesSameKey) {
  auto cfg = test_config();
  cfg.max_entries = 2;
  cfg.max_bytes = 100;
  tc::cache_t cache(cfg);
  const auto k1 = make_key("/v/c1", 1, 1);
  const auto k2 = make_key("/v/c2", 1, 2);
  const auto k3 = make_key("/v/c3", 1, 3);
  store_success(cache, k1, "aaaa", 2000, 1);
  store_success(cache, k2, "bb", 2000, 2);
  ASSERT_EQ(cache.bytes(), 6u);
  ASSERT_EQ(cache.lookup(k1, 3).kind, tc::kind_e::hit);  // k1 變成最近用過

  store_success(cache, k3, "ccc", 2000, 4);
  EXPECT_EQ(cache.entries(), 2u);
  EXPECT_EQ(cache.bytes(), 7u);
  EXPECT_EQ(cache.lookup(k2, 5).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.lookup(k1, 5).kind, tc::kind_e::hit);
  EXPECT_EQ(cache.lookup(k3, 5).kind, tc::kind_e::hit);

  // 同鍵換內容（例如舊 worker 晚到）：舊的位元組要扣掉
  auto replace_cfg = test_config();
  replace_cfg.max_entries = 2;
  replace_cfg.max_bytes = 100;
  replace_cfg.flight_ttl_ms = 10;
  tc::cache_t replace(replace_cfg);
  const auto first = replace.acquire(k1, 0);
  ASSERT_EQ(first.kind, tc::kind_e::leader);
  const auto second = replace.acquire(k1, 10);
  ASSERT_EQ(second.kind, tc::kind_e::leader);
  replace.finish(k1, second.flight, ok_result("aaaa"), 2000, 11);
  ASSERT_EQ(replace.bytes(), 4u);
  replace.finish(k1, first.flight, ok_result("d"), 2000, 12);
  EXPECT_EQ(replace.entries(), 1u);
  EXPECT_EQ(replace.bytes(), 1u);
  const auto replaced = replace.lookup(k1, 13);
  ASSERT_EQ(replaced.kind, tc::kind_e::hit);
  EXPECT_EQ(replaced.value->data, "d");
}

TEST(MediaThumbCacheTest, ByteLimitEvictsOldestAndSkipsOversized) {
  auto cfg = test_config();
  cfg.max_entries = 10;
  cfg.max_bytes = 10;
  tc::cache_t cache(cfg);
  const auto k1 = make_key("/v/b1", 1, 1);
  const auto k2 = make_key("/v/b2", 1, 2);
  const auto k3 = make_key("/v/b3", 1, 3);
  const auto k4 = make_key("/v/b4", 1, 4);
  store_success(cache, k1, "aaaa", 2000, 1);
  store_success(cache, k2, "bbbb", 2000, 2);
  ASSERT_EQ(cache.bytes(), 8u);

  store_success(cache, k3, "cccc", 2000, 3);  // 12 > 10，淘汰最舊的 k1
  EXPECT_EQ(cache.entries(), 2u);
  EXPECT_EQ(cache.bytes(), 8u);
  EXPECT_EQ(cache.lookup(k1, 4).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.lookup(k2, 4).kind, tc::kind_e::hit);
  EXPECT_EQ(cache.lookup(k3, 4).kind, tc::kind_e::hit);

  store_success(cache, k4, "12345678901", 2000, 5);  // 單張超過總上限，不存也不影響別人
  EXPECT_EQ(cache.entries(), 2u);
  EXPECT_EQ(cache.bytes(), 8u);
  EXPECT_EQ(cache.lookup(k4, 6).kind, tc::kind_e::miss);

  auto zero_cfg = test_config();
  zero_cfg.max_entries = 0;
  tc::cache_t zero(zero_cfg);
  store_success(zero, k1, "a", 2000, 1);
  EXPECT_EQ(zero.entries(), 0u);
  EXPECT_EQ(zero.bytes(), 0u);
}

TEST(MediaThumbCacheTest, FailureExpiresAndDoesNotOverwriteSuccess) {
  auto cfg = test_config();
  cfg.failure_ttl_ms = 500;
  cfg.max_failures = 2;
  tc::cache_t cache(cfg);
  const auto key = make_key("/v/fail.mp4");
  store_failure(cache, key, "ffmpeg timed out", 2000, 100);
  ASSERT_EQ(cache.failures(), 1u);

  const auto before = cache.lookup(key, 599);
  ASSERT_EQ(before.kind, tc::kind_e::failed);
  EXPECT_EQ(before.error, "ffmpeg timed out");

  // 到期後不能再用；之後的 acquire 可以重新當 leader
  EXPECT_EQ(cache.lookup(key, 600).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.failures(), 0u);
  const auto again = cache.acquire(key, 600);
  ASSERT_EQ(again.kind, tc::kind_e::leader);
  ASSERT_TRUE(again.flight);
  cache.finish(key, again.flight, ok_result("ok"), 2000, 601);
  EXPECT_EQ(cache.lookup(key, 602).kind, tc::kind_e::hit);

  // 已經有成功結果時，晚到的失敗不能把它蓋掉
  auto stale_cfg = test_config();
  stale_cfg.flight_ttl_ms = 100;
  stale_cfg.failure_ttl_ms = 500;
  tc::cache_t stale(stale_cfg);
  const auto good_key = make_key("/v/good.mp4");
  const auto first = stale.acquire(good_key, 0);
  ASSERT_EQ(first.kind, tc::kind_e::leader);
  const auto second = stale.acquire(good_key, 100);
  ASSERT_EQ(second.kind, tc::kind_e::leader);
  stale.finish(good_key, second.flight, ok_result("good"), 2000, 101);
  stale.finish(good_key, first.flight, fail_result("late failure"), 2000, 102);
  const auto good = stale.lookup(good_key, 103);
  ASSERT_EQ(good.kind, tc::kind_e::hit);
  EXPECT_EQ(good.value->data, "good");
}

TEST(MediaThumbCacheTest, FailureCountIsBounded) {
  auto cfg = test_config();
  cfg.failure_ttl_ms = 1000;
  cfg.max_failures = 2;
  tc::cache_t cache(cfg);
  const auto k1 = make_key("/v/n1", 1, 1);
  const auto k2 = make_key("/v/n2", 1, 2);
  const auto k3 = make_key("/v/n3", 1, 3);
  store_failure(cache, k1, "e1", 2000, 10);
  store_failure(cache, k2, "e2", 2000, 11);
  store_failure(cache, k3, "e3", 2000, 12);
  EXPECT_EQ(cache.failures(), 2u);
  EXPECT_EQ(cache.lookup(k1, 20).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.lookup(k2, 20).kind, tc::kind_e::failed);
  EXPECT_EQ(cache.lookup(k3, 20).kind, tc::kind_e::failed);
}

TEST(MediaThumbCacheTest, SingleFlightJoinsOnceAndFreshFileIsNotStored) {
  auto cfg = test_config();
  cfg.quiet_after_s = 120;
  tc::cache_t cache(cfg);
  const auto key = make_key("/v/once.mp4", 1, 2, 1000, 1000);

  const auto leader = cache.acquire(key, 10);
  ASSERT_EQ(leader.kind, tc::kind_e::leader);
  ASSERT_TRUE(leader.flight);
  const auto joiner = cache.acquire(key, 11);
  ASSERT_EQ(joiner.kind, tc::kind_e::join);
  EXPECT_EQ(joiner.flight.get(), leader.flight.get());
  EXPECT_EQ(cache.lookup(key, 12).kind, tc::kind_e::miss);  // lookup 不建立 flight，也看不到進行中的
  EXPECT_EQ(cache.flights(), 1u);
  EXPECT_FALSE(cache.wait(leader.flight, 0).completed);

  cache.finish(key, leader.flight, ok_result("shared"), 2000, 13);
  const auto waited = cache.wait(joiner.flight, 0);
  ASSERT_TRUE(waited.completed);
  ASSERT_TRUE(waited.result.ok);
  ASSERT_TRUE(waited.result.value);
  EXPECT_EQ(waited.result.value->data, "shared");
  EXPECT_EQ(cache.lookup(key, 14).kind, tc::kind_e::hit);

  // 剛寫入的檔（修改時間在 quiet 內）：結果照樣交給等的人，但不存進快取
  const auto fresh = make_key("/v/fresh.mp4", 1, 2, 1000, 1000);
  const auto fresh_leader = cache.acquire(fresh, 20);
  ASSERT_EQ(fresh_leader.kind, tc::kind_e::leader);
  cache.finish(fresh, fresh_leader.flight, ok_result("fresh"), 1050, 21);
  const auto fresh_wait = cache.wait(fresh_leader.flight, 0);
  ASSERT_TRUE(fresh_wait.completed);
  ASSERT_TRUE(fresh_wait.result.ok);
  EXPECT_EQ(cache.lookup(fresh, 22).kind, tc::kind_e::miss);
  const auto retry = cache.acquire(fresh, 23);
  EXPECT_EQ(retry.kind, tc::kind_e::leader);

  // 失敗也一樣：太新就不記負面結果
  cache.finish(fresh, retry.flight, fail_result("too new"), 1060, 24);
  EXPECT_EQ(cache.lookup(fresh, 25).kind, tc::kind_e::miss);
}

TEST(MediaThumbCacheTest, StaleFlightCanBeReplacedAndOldFinishKeepsNewFlight) {
  auto cfg = test_config();
  cfg.flight_ttl_ms = 1000;
  tc::cache_t cache(cfg);
  const auto key = make_key("/v/stuck.mp4");
  const auto first = cache.acquire(key, 0);
  ASSERT_EQ(first.kind, tc::kind_e::leader);
  const auto join = cache.acquire(key, 999);
  ASSERT_EQ(join.kind, tc::kind_e::join);
  EXPECT_EQ(join.flight.get(), first.flight.get());

  const auto second = cache.acquire(key, 1000);  // 到期：可以再起一個 leader，不會永遠卡住
  ASSERT_EQ(second.kind, tc::kind_e::leader);
  ASSERT_TRUE(second.flight);
  EXPECT_NE(second.flight.get(), first.flight.get());
  EXPECT_EQ(cache.flights(), 1u);

  // 舊的 worker 收尾時不能把新的 flight 登記刪掉
  cache.finish(key, first.flight, ok_result("old"), 2000, 1001, false);
  EXPECT_EQ(cache.flights(), 1u);
  const auto join2 = cache.acquire(key, 1002);
  ASSERT_EQ(join2.kind, tc::kind_e::join);
  EXPECT_EQ(join2.flight.get(), second.flight.get());
  ASSERT_TRUE(cache.wait(first.flight, 0).completed);

  cache.finish(key, second.flight, ok_result("new"), 2000, 1003);
  EXPECT_EQ(cache.flights(), 0u);
  const auto hit = cache.lookup(key, 1004);
  ASSERT_EQ(hit.kind, tc::kind_e::hit);
  EXPECT_EQ(hit.value->data, "new");
}

TEST(MediaThumbCacheTest, FlightTtlCountsFromActualStart) {
  auto cfg = test_config();
  cfg.flight_ttl_ms = 1000;
  tc::cache_t cache(cfg);
  const auto key = make_key("/v/queued.mp4");
  const auto first = cache.acquire(key, 0);
  ASSERT_EQ(first.kind, tc::kind_e::leader);
  first.flight->started_ms.store(800);
  const auto still_running = cache.acquire(key, 1500);  // 排隊時間不算，開始後才 700ms
  ASSERT_EQ(still_running.kind, tc::kind_e::join);
  EXPECT_EQ(still_running.flight.get(), first.flight.get());
  const auto expired = cache.acquire(key, 1800);  // 開始後滿 1000ms
  ASSERT_EQ(expired.kind, tc::kind_e::leader);
  EXPECT_NE(expired.flight.get(), first.flight.get());
}

TEST(MediaThumbCacheTest, MaxFlightsBypassesWithoutBlocking) {
  auto cfg = test_config();
  cfg.max_flights = 1;
  tc::cache_t cache(cfg);
  const auto k1 = make_key("/v/m1", 1, 1);
  const auto k2 = make_key("/v/m2", 1, 2);
  const auto q1 = cache.acquire(k1, 1);
  ASSERT_EQ(q1.kind, tc::kind_e::leader);
  const auto q2 = cache.acquire(k2, 2);
  EXPECT_EQ(q2.kind, tc::kind_e::bypass);
  EXPECT_EQ(cache.lookup(k2, 2).kind, tc::kind_e::miss);
  cache.finish(k1, q1.flight, ok_result("one"), 2000, 3, false);
  const auto q3 = cache.acquire(k2, 4);
  EXPECT_EQ(q3.kind, tc::kind_e::leader);
}

TEST(MediaThumbCacheTest, ConcurrentCallersElectOneLeader) {
  auto cfg = test_config();
  cfg.max_entries = 16;
  cfg.max_bytes = 10000;
  tc::cache_t cache(cfg);
  const auto key = make_key("/v/concurrent.mp4");
  constexpr int kThreads = 8;

  std::mutex mu;
  std::condition_variable cv;
  int acquired = 0;
  std::vector<tc::acquire_t> results(kThreads);
  std::vector<tc::wait_t> waits(kThreads);
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; i++) {
    threads.emplace_back([&, i]() {
      const auto q = cache.acquire(key, 100);
      {
        std::lock_guard lk(mu);
        results[i] = q;
        acquired++;
      }
      cv.notify_all();
      if (q.flight) {
        waits[i] = cache.wait(q.flight, 5000);
      }
    });
  }
  {
    std::unique_lock lk(mu);
    ASSERT_TRUE(cv.wait_for(lk, std::chrono::seconds(5), [&]() {
      return acquired == kThreads;
    }));
  }
  int leaders = 0;
  int joins = 0;
  for (const auto &q : results) {
    if (q.kind == tc::kind_e::leader) {
      leaders++;
    } else if (q.kind == tc::kind_e::join) {
      joins++;
    }
  }
  EXPECT_EQ(leaders, 1);
  EXPECT_EQ(joins, kThreads - 1);
  std::shared_ptr<tc::flight_t> leader_flight;
  for (const auto &q : results) {
    ASSERT_TRUE(q.flight);
    if (!leader_flight) {
      leader_flight = q.flight;
    }
    EXPECT_EQ(q.flight.get(), leader_flight.get());
  }
  cache.finish(key, leader_flight, ok_result("concurrent"), 2000, 101);
  for (auto &t : threads) {
    t.join();
  }
  for (int i = 0; i < kThreads; i++) {
    ASSERT_TRUE(waits[i].completed);
    ASSERT_TRUE(waits[i].result.ok);
    ASSERT_TRUE(waits[i].result.value);
    EXPECT_EQ(waits[i].result.value->data, "concurrent");
  }
  EXPECT_EQ(cache.lookup(key, 102).kind, tc::kind_e::hit);
}

TEST(MediaThumbCacheTest, ClearResetsEverything) {
  tc::cache_t cache(test_config());
  const auto k1 = make_key("/v/clr1", 1, 1);
  const auto k2 = make_key("/v/clr2", 1, 2);
  store_success(cache, k1, "data", 2000, 1);
  store_failure(cache, k2, "bad", 2000, 2);
  const auto pending = cache.acquire(make_key("/v/clr3", 1, 3), 3);
  ASSERT_EQ(pending.kind, tc::kind_e::leader);
  ASSERT_EQ(cache.entries(), 1u);
  ASSERT_EQ(cache.failures(), 1u);
  ASSERT_EQ(cache.flights(), 1u);

  cache.clear();
  EXPECT_EQ(cache.entries(), 0u);
  EXPECT_EQ(cache.bytes(), 0u);
  EXPECT_EQ(cache.failures(), 0u);
  EXPECT_EQ(cache.flights(), 0u);
  EXPECT_EQ(cache.lookup(k1, 4).kind, tc::kind_e::miss);
  EXPECT_EQ(cache.lookup(k2, 4).kind, tc::kind_e::miss);
}
