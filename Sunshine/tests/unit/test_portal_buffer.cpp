/**
 * @file tests/unit/test_portal_buffer.cpp
 * @brief PipeWire 擷取的緩衝：留不留得住、讀得到多少（src/platform/linux/portal_buffer.h）。
 */
#include "../tests_common.h"

#include <src/platform/linux/portal_buffer.h>

#include <deque>
#include <optional>

using namespace portal_buffer;

namespace {
  /**
   * 照 portalgrab.cpp 的順序走：合成器畫完一張就排進佇列，接著立刻要一個空的緩衝畫下一張（wlroots 的 portal 就是這個順序）；
   * on_process 在它之後才輪到。@return 合成器有幾次要不到緩衝
   */
  int starved(int pool, bool hold, int frames) {
    std::deque<int> free_list;
    for (int i = 0; i < pool; ++i) {
      free_list.push_back(i);
    }
    std::deque<int> queued;
    std::optional<int> held;
    std::optional<int> drawing;
    int misses = 0;
    const auto take = [&] {
      if (free_list.empty()) {
        ++misses;
        return;
      }
      drawing = free_list.front();
      free_list.pop_front();
    };
    take();
    for (int f = 0; f < frames; ++f) {
      if (drawing) {
        queued.push_back(*drawing);
        drawing.reset();
      }
      take();
      // on_process：只留最新的一張
      std::optional<int> latest;
      while (!queued.empty()) {
        if (latest) {
          free_list.push_back(*latest);
        }
        latest = queued.front();
        queued.pop_front();
      }
      if (!latest) {
        if (!drawing) {
          take();
        }
        continue;
      }
      if (hold) {
        if (held) {
          free_list.push_back(*held);
        }
        held = latest;
      } else {
        free_list.push_back(*latest);
      }
    }
    return misses;
  }
}  // namespace

TEST(PortalBufferTest, HoldsOneOnlyWhenTheCompositorKeepsEnough) {
  EXPECT_FALSE(may_hold(0));  // 還不知道有幾個
  EXPECT_FALSE(may_hold(2));
  EXPECT_TRUE(may_hold(3));  // KWin
  EXPECT_TRUE(may_hold(16));  // GNOME
}

TEST(PortalBufferTest, HoldingOneOfTwoStarvesTheCompositorAndOneOfThreeDoesNot) {
  EXPECT_EQ(starved(2, false, 100), 0);  // 立刻還：兩個就夠
  EXPECT_GT(starved(2, true, 100), 30);  // 留一個：常常沒得畫，所以 may_hold(2) 是 false
  EXPECT_EQ(starved(3, true, 100), 0);
  EXPECT_EQ(starved(4, true, 100), 0);
}

TEST(PortalBufferTest, ReadsOnlyInsideTheMapping) {
  constexpr std::uint32_t frame = 2560 * 1440 * 4;
  auto r = readable(0, frame, frame);
  EXPECT_EQ(r.offset, 0u);
  EXPECT_EQ(r.size, frame);
  r = readable(4096, frame, frame + 4096);
  EXPECT_EQ(r.offset, 4096u);
  EXPECT_EQ(r.size, frame);
  EXPECT_EQ(readable(4096, frame, frame).size, 0u);  // 只有一部分在對映裡：整張不用
  EXPECT_EQ(readable(frame, 1, frame).size, 0u);
  EXPECT_EQ(readable(0xFFFFFFFFu, 0xFFFFFFFFu, frame).size, 0u);
  EXPECT_EQ(readable(1, 0xFFFFFFFFu, frame).size, 0u);  // 相加會溢位的值
  EXPECT_EQ(readable(0, 0, frame).size, 0u);  // 空的 chunk（KWin 只送游標時）
  EXPECT_EQ(readable(0, frame, 0).size, 0u);
}
