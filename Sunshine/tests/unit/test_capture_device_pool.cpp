/**
 * @file tests/unit/test_capture_device_pool.cpp
 * @brief §REVIEW-1224 P11-1：開擷取時共用 D3D11 裝置的規則。
 */
#include "../tests_common.h"

#include <memory>
#include <src/platform/windows/capture_device_pool.h>

namespace {
  struct fake_dev_t {
    bool removed = false;
  };

  struct fake_ops_t {
    using device = std::shared_ptr<fake_dev_t>;

    static device share(device &d) {
      return d;
    }

    static bool usable(device &d) {
      return !d->removed;
    }
  };

  using pool_t = platf::dxgi::device_pool::pool_t<fake_ops_t>;

  /// 照 display_base.cpp 的用法：有就沿用、沒有才建
  std::shared_ptr<fake_dev_t> get(pool_t &p, std::uint64_t luid) {
    if (auto d = p.take(luid)) {
      return d;
    }
    auto d = std::make_shared<fake_dev_t>();
    p.count_created();
    p.put(luid, d);
    return d;
  }
}  // namespace

// 開場：列舉測一次、init() 測一次、init_device() 用一次，三次都是同一個裝置
TEST(CaptureDevicePool, OneAdapterIsCreatedOnce) {
  pool_t p;
  const auto a = get(p, 1);
  EXPECT_EQ(get(p, 1), a);
  EXPECT_EQ(get(p, 1), a);
  EXPECT_EQ(p.created(), 1);
  EXPECT_EQ(p.reused(), 2);
}

// 混合顯卡：輸出接在哪張卡就用哪張卡的裝置，不可以拿到另一張的
TEST(CaptureDevicePool, AdaptersDoNotShare) {
  pool_t p;
  const auto igpu = get(p, 1);
  const auto dgpu = get(p, 2);
  EXPECT_NE(igpu, dgpu);
  EXPECT_EQ(get(p, 1), igpu);
  EXPECT_EQ(get(p, 2), dgpu);
  EXPECT_EQ(p.created(), 2);
}

// 驅動重置之後不可以再交出舊的裝置，而且馬上放手
TEST(CaptureDevicePool, RemovedDeviceIsReplaced) {
  pool_t p;
  auto a = get(p, 1);
  std::weak_ptr<fake_dev_t> old = a;
  a->removed = true;
  a.reset();
  const auto b = get(p, 1);
  EXPECT_TRUE(old.expired());
  EXPECT_FALSE(b->removed);
  EXPECT_EQ(p.created(), 2);
  EXPECT_EQ(p.reused(), 0);
}

// 沿用的裝置複製不了輸出、換新的就可以：之後都用新的那個
TEST(CaptureDevicePool, PutReplacesTheEntry) {
  pool_t p;
  const auto a = get(p, 1);
  auto fresh = std::make_shared<fake_dev_t>();
  p.put(1, fresh);
  EXPECT_EQ(p.take(1), fresh);
  EXPECT_NE(p.take(1), a);
}

// 開擷取失敗過：剩下的時間每次都建新的，也不再留著任何裝置
TEST(CaptureDevicePool, StopSharingAfterAFailure) {
  pool_t p;
  auto a = get(p, 1);
  std::weak_ptr<fake_dev_t> old = a;
  a.reset();
  p.stop_sharing();
  EXPECT_TRUE(old.expired());
  const auto b = get(p, 1);
  const auto c = get(p, 1);
  EXPECT_NE(b, c);
  EXPECT_EQ(b.use_count(), 1);
  EXPECT_EQ(p.created(), 3);
}

// 範圍結束就全部放掉（不留常駐裝置），還在用的那個由使用者自己持有
TEST(CaptureDevicePool, NothingOutlivesThePool) {
  std::shared_ptr<fake_dev_t> in_use;
  std::weak_ptr<fake_dev_t> idle;
  {
    pool_t p;
    in_use = get(p, 1);
    idle = get(p, 2);
    EXPECT_FALSE(idle.expired());
  }
  EXPECT_TRUE(idle.expired());
  EXPECT_EQ(in_use.use_count(), 1);
}

// 沒有建成裝置時不會留下空的一筆
TEST(CaptureDevicePool, EmptyDeviceIsIgnored) {
  pool_t p;
  std::shared_ptr<fake_dev_t> none;
  p.put(1, none);
  EXPECT_FALSE(p.take(1));
  EXPECT_EQ(p.reused(), 0);
}

// §LAUNCH-WARM：探測完先握著的那幾份，範圍結束後還活著；放掉就真的沒了。已經遺失的不握
TEST(CaptureDevicePool, SharedDevicesOutliveThePoolUntilReleased) {
  std::weak_ptr<fake_dev_t> good;
  std::vector<std::shared_ptr<fake_dev_t>> kept;
  {
    pool_t p;
    good = get(p, 1);
    get(p, 2)->removed = true;
    kept = p.share_all();
    EXPECT_EQ(kept.size(), 1u);
  }
  EXPECT_FALSE(good.expired());
  kept.clear();
  EXPECT_TRUE(good.expired());
}

// 開擷取失敗過的範圍沒有東西可以握
TEST(CaptureDevicePool, NothingToShareAfterAFailure) {
  pool_t p;
  get(p, 1);
  p.stop_sharing();
  EXPECT_TRUE(p.share_all().empty());
}
