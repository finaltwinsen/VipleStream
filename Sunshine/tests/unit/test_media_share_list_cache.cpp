/**
 * @file tests/unit/test_media_share_list_cache.cpp
 * @brief Test src/media_share_list_cache.h：有上限、目錄時間／身分一改就失效的清單快取。
 */
#include <gtest/gtest.h>

#include <src/media_share_list_cache.h>

#include <string>
#include <vector>

namespace {

  using media_share::list_cache::cache_t;
  using media_share::list_cache::key_t;

  key_t make_key(const char *path, std::uint64_t id, std::int64_t mtime, std::int64_t ctime = 7) {
    key_t k;
    k.path = path;
    k.id_a = 1;
    k.id_b = id;
    k.time_a = mtime;
    k.time_b = ctime;
    return k;
  }

  std::vector<std::string> names(std::size_t n) {
    std::vector<std::string> v;
    for (std::size_t i = 0; i < n; i++) {
      v.push_back("e" + std::to_string(i));
    }
    return v;
  }

}  // namespace

TEST(MediaShareListCacheTest, HitAndAnyKeyChangeMisses) {
  cache_t<std::string> cache(4, 100);
  const auto key = make_key("dir/a", 10, 1000);
  cache.put(key, {"one", "two"});
  ASSERT_EQ(cache.directories(), 1u);
  ASSERT_EQ(cache.entries(), 2u);

  auto hit = cache.get(key);
  ASSERT_TRUE(hit);
  EXPECT_EQ(*hit, (std::vector<std::string> {"one", "two"}));

  EXPECT_FALSE(cache.get(make_key("dir/a", 10, 1001)));  // 目錄修改時間變了
  EXPECT_FALSE(cache.get(make_key("dir/a", 10, 1000, 8)));  // change time 變了
  EXPECT_FALSE(cache.get(make_key("dir/a", 11, 1000)));  // 換了目錄
  EXPECT_FALSE(cache.get(make_key("dir/b", 10, 1000)));  // 路徑不同
}

TEST(MediaShareListCacheTest, EvictsLeastRecentlyUsedDirectory) {
  cache_t<std::string> cache(2, 100);
  const auto k1 = make_key("d1", 1, 10);
  const auto k2 = make_key("d2", 2, 10);
  const auto k3 = make_key("d3", 3, 10);
  cache.put(k1, {"a"});
  cache.put(k2, {"b"});
  ASSERT_TRUE(cache.get(k1));  // k1 最近用過
  cache.put(k3, {"c"});

  EXPECT_EQ(cache.directories(), 2u);
  EXPECT_TRUE(cache.get(k1));
  EXPECT_FALSE(cache.get(k2));
  EXPECT_TRUE(cache.get(k3));
}

TEST(MediaShareListCacheTest, TotalEntryLimitEvictsOldestAndSkipsOversized) {
  cache_t<std::string> cache(10, 5);
  const auto k1 = make_key("d1", 1, 10);
  const auto k2 = make_key("d2", 2, 10);
  const auto k3 = make_key("d3", 3, 10);
  const auto k4 = make_key("d4", 4, 10);
  cache.put(k1, names(3));
  cache.put(k2, names(2));
  EXPECT_EQ(cache.entries(), 5u);

  cache.put(k3, names(2));  // 需要淘汰最舊的 k1（3 筆）
  EXPECT_FALSE(cache.get(k1));
  EXPECT_TRUE(cache.get(k2));
  EXPECT_TRUE(cache.get(k3));
  EXPECT_EQ(cache.entries(), 4u);

  cache.put(k4, names(6));  // 超過總上限，不存
  EXPECT_FALSE(cache.get(k4));
  EXPECT_EQ(cache.entries(), 4u);
  EXPECT_EQ(cache.directories(), 2u);
}

TEST(MediaShareListCacheTest, ReplacingSameKeyAndEmptyListingStayBounded) {
  cache_t<std::string> cache(2, 4);
  const auto k1 = make_key("d1", 1, 10);
  const auto k2 = make_key("d2", 2, 10);
  cache.put(k1, names(4));
  cache.put(k1, names(1));  // 同一個 key 更新，舊的計數要扣掉
  EXPECT_EQ(cache.entries(), 1u);

  cache.put(k2, {});
  EXPECT_EQ(cache.entries(), 1u);
  EXPECT_EQ(cache.directories(), 2u);
  auto empty = cache.get(k2);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->empty());
  EXPECT_EQ(cache.entries(), 1u);
}

TEST(MediaShareListCacheTest, ReturnedEntriesAreImmutableAndClearResets) {
  cache_t<std::string> cache(2, 10);
  const auto key = make_key("d", 1, 10);
  cache.put(key, {"a"});
  auto hit = cache.get(key);
  ASSERT_TRUE(hit);
  EXPECT_EQ(hit->size(), 1u);
  cache.clear();
  EXPECT_FALSE(cache.get(key));
  EXPECT_EQ(cache.directories(), 0u);
  EXPECT_EQ(cache.entries(), 0u);
}

TEST(MediaShareListCacheTest, ExpiresAfterTtl) {
  cache_t<std::string> cache(4, 100, 30);
  const auto key = make_key("dir/a", 10, 1000);
  cache.put(key, {"one"}, 100);
  EXPECT_TRUE(cache.get(key, 100));
  EXPECT_TRUE(cache.get(key, 129));
  EXPECT_FALSE(cache.get(key, 130));
  EXPECT_EQ(cache.entries(), 0u);
  EXPECT_FALSE(cache.get(key, 101));
}
