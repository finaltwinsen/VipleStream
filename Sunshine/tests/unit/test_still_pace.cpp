/**
 * @file tests/unit/test_still_pace.cpp
 * @brief §ENC-STILL：畫面不動時的重複幀節拍、等影像途中先處理別的要求（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <src/still_pace.h>
#include <src/thread_safe.h>
#include <thread>
#include <vector>

using namespace still_pace;

namespace {
  const clock::time_point t0 {1h};
  constexpr clock::duration frame_30 = 33333us;

  /// 照 encode_run 的用法跑一段：images＝新影像的時刻（毫秒，由小到大），回傳每一張（新的與重複的）送出的時刻
  std::vector<int> run(pace_t &p, clock::duration normal, const std::vector<int> &images, int until_ms) {
    std::vector<int> sent;
    std::size_t next = 0;
    auto now = t0;
    while (now < t0 + std::chrono::milliseconds {until_ms}) {
      const auto due = now + p.period(normal, now);
      if (next < images.size() && t0 + std::chrono::milliseconds {images[next]} <= due) {
        now = std::max(now, t0 + std::chrono::milliseconds {images[next++]});
        p.on_activity(now);
      } else {
        now = due;
        p.on_duplicate();
      }
      sent.push_back(static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count()));
    }
    return sent;
  }

  int count_in(const std::vector<int> &at, int from, int to) {
    return static_cast<int>(std::count_if(at.begin(), at.end(), [&](int t) {
      return t >= from && t < to;
    }));
  }
}  // namespace

TEST(StillPace, SlowsDownAfterOneQuietSecond) {
  pace_t p {5, t0};
  const auto sent = run(p, frame_30, {}, 31000);
  EXPECT_NEAR(count_in(sent, 0, 1000), 30, 1);  // 畫質補完之前照原本的張數
  EXPECT_NEAR(count_in(sent, 1000, 31000), 150, 2);  // 之後 30 秒 900 張變 150 張
  EXPECT_TRUE(p.is_slow());
}

TEST(StillPace, NewImageRestoresTheRateAtOnce) {
  pace_t p {5, t0};
  const auto sent = run(p, frame_30, {3050}, 4000);
  EXPECT_EQ(count_in(sent, 3050, 3051), 1);  // 影像一到就送，不等下一格
  EXPECT_NEAR(count_in(sent, 3051, 4000), 28, 1);  // 而且後面馬上恢復原本的張數
}

TEST(StillPace, MovingPictureIsNeverSlowed) {
  pace_t p {5, t0};
  std::vector<int> images;
  for (int t = 0; t < 10000; t += 900) {  // 每 0.9 秒動一下，不到 1 秒的門檻
    images.push_back(t);
  }
  const auto sent = run(p, frame_30, images, 10000);
  EXPECT_NEAR(static_cast<int>(sent.size()), 300, 15);
  EXPECT_FALSE(p.is_slow());
}

TEST(StillPace, OtherSessionsAreUntouched) {
  pace_t off {0, t0};
  EXPECT_EQ(off.period(frame_30, t0 + 1h), frame_30);
  EXPECT_FALSE(off.on_activity(t0 + 1h));
  pace_t event_driven {5, t0};  // 事件驅動的擷取本來就是 1 秒一張，不可以反而變密
  EXPECT_EQ(event_driven.period(1000ms, t0 + 1h), clock::duration {1000ms});
  EXPECT_FALSE(event_driven.is_slow());
}

TEST(StillPace, KeyFrameGetsAFullSecondToSharpen) {
  pace_t p {5, t0};
  EXPECT_EQ(p.period(frame_30, t0 + 1500ms), clock::duration {200ms});
  p.on_duplicate();
  EXPECT_TRUE(p.on_activity(t0 + 1700ms));
  EXPECT_EQ(p.duplicates(), 1u);
  EXPECT_EQ(p.since(), t0 + 1500ms);
  EXPECT_FALSE(p.on_activity(t0 + 1701ms));  // 已經離開了：不重複通知
  EXPECT_EQ(p.period(frame_30, t0 + 2600ms), frame_30);
  EXPECT_EQ(p.period(frame_30, t0 + 2701ms), clock::duration {200ms});
}

// 事件驅動的擷取：停下來之後先補一秒，再回到 1 秒一張；中途的關鍵幀同樣再補一秒。
TEST(StillPace, EventDrivenCaptureSharpensForOneSecond) {
  pace_t p {0, t0, true};
  const auto sent = run(p, 1000ms, {500, 3000}, 6000);
  EXPECT_GE(count_in(sent, 501, 1500), 18);
  EXPECT_LE(count_in(sent, 1551, 2999), 2);
  EXPECT_GE(count_in(sent, 3001, 4000), 18);
  EXPECT_LE(count_in(sent, 4051, 6000), 3);
}

// 沒開（VR）或間隔本來就短：不變。
TEST(StillPace, SharpeningNeedsLongIntervalAndDesktop) {
  pace_t off {0, t0};
  EXPECT_EQ(off.period(1000ms, t0 + 100ms), clock::duration {1000ms});
  pace_t on {0, t0, true};
  EXPECT_EQ(on.period(frame_30, t0 + 100ms), frame_30);
  EXPECT_EQ(on.period(100ms, t0 + 100ms), clock::duration {100ms});
}

TEST(StillPace, LogsAtMostOnePairPerWindow) {
  log_gate_t g;
  EXPECT_TRUE(g.on(t0));
  EXPECT_TRUE(g.off());
  EXPECT_FALSE(g.on(t0 + 5s));
  EXPECT_FALSE(g.off());
  EXPECT_FALSE(g.on(t0 + 29s));
  EXPECT_FALSE(g.off());
  EXPECT_TRUE(g.on(t0 + 30s));
  EXPECT_EQ(g.skipped, 2u);
  EXPECT_TRUE(g.off());
  EXPECT_FALSE(g.off());
}

TEST(StillPace, ShortWaitsAreNotSliced) {
  EXPECT_EQ(wake_at(t0, t0 + 16ms, 16ms), t0 + 16ms);
  EXPECT_EQ(wake_at(t0, t0 + 100ms, 100ms), t0 + 100ms);  // VR 的 100 ms
  EXPECT_EQ(wake_at(t0, t0 + 200ms, 200ms), t0 + k_look_every);
  EXPECT_EQ(wake_at(t0, t0 + 5ms, 1000ms), t0 + 5ms);  // 剩下的不到一段
}

namespace {
  using images_t = safe::event_t<std::shared_ptr<int>>;

  struct waited_t {
    bool image;
    bool interrupted;
    double ms;
    int looks;
  };

  /// 用正式的 event_t 真的等一次
  waited_t wait(images_t &images, clock::duration period, const std::function<bool()> &urgent) {
    int looks = 0;
    bool interrupted = false;
    const auto from = clock::now();
    const auto image = pop(images, from + period, period, [](clock::time_point) {}, [&] {
      ++looks;
      return urgent();
    }, interrupted);
    return {static_cast<bool>(image), interrupted, std::chrono::duration<double, std::milli>(clock::now() - from).count(), looks};
  }
}  // namespace

// 舊的寫法（一次等到底）在這裡要等滿 1000 ms
TEST(StillPace, RequestDuringALongWaitIsSeenQuickly) {
  images_t images;
  safe::event_t<bool> idr;
  std::thread asks {[&] {
    std::this_thread::sleep_for(150ms);
    idr.raise(true);
  }};
  const auto w = wait(images, 1000ms, [&] {
    return idr.peek();
  });
  asks.join();
  EXPECT_FALSE(w.image);
  EXPECT_TRUE(w.interrupted);
  EXPECT_GE(w.ms, 149);
  EXPECT_LT(w.ms, 260);  // 150 ＋一段（20 ms，MinGW 的逾時會被拉長到約 32 ms）；留餘地給忙碌的機器
  EXPECT_TRUE(idr.peek());  // 只看，不取走
}

TEST(StillPace, LongWaitTimesOutOnceAndDoesNotSpin) {
  images_t images;
  const auto w = wait(images, 400ms, [] {
    return false;
  });
  EXPECT_FALSE(w.image);
  EXPECT_FALSE(w.interrupted);
  EXPECT_GE(w.ms, 399);
  EXPECT_LE(w.looks, 20);  // 每 20 ms 看一次，不是忙等
}

TEST(StillPace, ImageWinsOverEverything) {
  images_t images;
  images.raise(std::make_shared<int>(7));
  const auto ready = wait(images, 1000ms, [] {
    return true;
  });
  EXPECT_TRUE(ready.image);
  EXPECT_FALSE(ready.interrupted);

  std::thread captures {[&] {
    std::this_thread::sleep_for(100ms);
    images.raise(std::make_shared<int>(8));
  }};
  const auto later = wait(images, 1000ms, [] {
    return false;
  });
  captures.join();
  EXPECT_TRUE(later.image);
  EXPECT_LT(later.ms, 200);
}

TEST(StillPace, StoppedQueueReturns) {
  images_t images;
  std::thread stops {[&] {
    std::this_thread::sleep_for(60ms);
    images.stop();
  }};
  const auto w = wait(images, 1000ms, [] {
    return false;
  });
  stops.join();
  EXPECT_FALSE(w.image);
  EXPECT_FALSE(w.interrupted);
  EXPECT_LT(w.ms, 300);
}
