/**
 * @file tests/unit/test_x11_damage_pace.cpp
 * @brief §X11-DAMAGE：X11 擷取的 damage 決策與保險取樣比對。
 * @details 照 x11grab.cpp 的等待迴圈逐毫秒模擬：事件／游標改變時摘下 pending，
 *          到格線沒變化就略過，到保險時刻就抓一張比內容。反例都在這裡：
 *          漏事件、100 ms 才一個事件的慢動畫、事件多過幀率、改幀率、時鐘很久沒叫。
 */
#include "../tests_common.h"

#include <src/platform/linux/x11_damage_pace.h>

#include <algorithm>
#include <functional>
#include <vector>

using namespace x11_damage_pace;
using namespace std::chrono_literals;

namespace {
  const clock::time_point t0 {1h};
  constexpr std::chrono::nanoseconds k_60fps {std::chrono::nanoseconds {1000000000} / 60};

  clock::time_point at_ms(int ms) {
    return t0 + std::chrono::milliseconds {ms};
  }

  struct sim_out_t {
    int delivered = 0;
    int insurance = 0;
    std::uint64_t skipped = 0;
    bool fell_back = false;
  };

  /// 逐毫秒模擬 x11grab 的等待迴圈。events＝damage 事件時刻（ms），
  /// changes＝畫面內容真的變的時刻（ms，可以比事件多，多的就是漏報）。
  sim_out_t simulate(mode_e mode, std::chrono::nanoseconds interval, int duration_ms,
                     const std::vector<int> &events, const std::vector<int> &changes,
                     const std::vector<int> &cursor_changes = {}) {
    pace_t pace;
    pace.reset(mode, t0);
    auto tick_at = t0;
    int delivered_version = 0;
    int delivered = 0;
    const auto version_at = [&](int ms) {
      int v = 0;
      for (const int c : changes) {
        v += ms >= c ? 1 : 0;
      }
      return v;
    };
    const auto has = [](const std::vector<int> &v, int ms) {
      return std::find(v.begin(), v.end(), ms) != v.end();
    };

    for (int ms = 0; ms < duration_ms; ++ms) {
      const auto now = at_ms(ms);
      const auto dec = pace.decide(now, interval, tick_at, has(events, ms), has(cursor_changes, ms));
      switch (dec.action) {
        case action_e::grab:
          ++delivered;
          delivered_version = version_at(ms);
          pace.note_delivered(now);
          tick_at = now + interval;
          break;
        case action_e::insurance:
          pace.note_insurance_grab(now);
          if (version_at(ms) != delivered_version) {
            pace.note_insurance_diff(now);
            ++delivered;
            delivered_version = version_at(ms);
            tick_at = now + interval;
          }
          break;
        case action_e::skip:
          tick_at += interval;
          if (tick_at < now) {
            tick_at = now + interval;
          }
          break;
        case action_e::wait:
          break;
      }
    }

    return {delivered, static_cast<int>(pace.stats().insurance), pace.stats().skipped, pace.mode() == mode_e::fallback_all};
  }
}  // namespace

// 靜止桌面：第一張之後都不交付，保險約每 100 ms 一張，格數照略過，不改回每格抓
TEST(X11DamagePace, StaticScreenSkipsAndInsures) {
  const auto r = simulate(mode_e::active, k_60fps, 2000, {}, {});
  EXPECT_EQ(r.delivered, 1);
  EXPECT_GE(r.insurance, 18);
  EXPECT_LE(r.insurance, 20);
  EXPECT_GE(r.skipped, 100u);
  EXPECT_FALSE(r.fell_back);
}

// 反例（漏事件）：500 ms 時畫面真的變了但沒有 damage 事件。
// 保險取樣下一次（≤100 ms）就發現，整場改回每格都抓，之後交付恢復滿幀率。
TEST(X11DamagePace, MissedEventFallsBackToEveryFrame) {
  const auto r = simulate(mode_e::active, k_60fps, 2000, {100}, {500});
  EXPECT_TRUE(r.fell_back);
  EXPECT_GE(r.insurance, 1);
  EXPECT_GT(r.delivered, 50);  // 改回之後每格都抓：後 1.5 秒約 90 張
}

// 反例（慢動畫）：每 100 ms 才有一個事件。上一張早已超過一格，事件到就抓，
// 不多等一格，也不必等保險（保險時刻剛好遇到事件時事件優先）。
TEST(X11DamagePace, SlowAnimationGrabsOnTheEvent) {
  std::vector<int> events;
  for (int ms = 100; ms < 1000; ms += 100) {
    events.push_back(ms);
  }
  const auto r = simulate(mode_e::active, k_60fps, 1000, events, events);
  EXPECT_EQ(r.delivered, 10);  // 開場 1 張 + 事件 9 張
  EXPECT_EQ(r.insurance, 0);
  EXPECT_FALSE(r.fell_back);

  pace_t pace;
  pace.reset(mode_e::active, t0);
  pace.note_delivered(t0);
  // 事件在格線（t0+1000ms）之前到、且上限（t0+16ms）已過：立刻抓，不等格線
  const auto dec = pace.decide(at_ms(50), k_60fps, at_ms(1000), true, false);
  EXPECT_EQ(dec.action, action_e::grab);
  EXPECT_EQ(dec.wake_at, at_ms(50));
}

// 反例（事件多過幀率）：每 1 ms 一個事件，交付被幀率上限擋在約 60 fps。
TEST(X11DamagePace, EventFloodIsCappedAtTheFrameRate) {
  std::vector<int> events;
  for (int ms = 1; ms < 1000; ++ms) {
    events.push_back(ms);
  }
  const auto r = simulate(mode_e::active, k_60fps, 1000, events, events);
  EXPECT_LE(r.delivered, 61);
  EXPECT_GE(r.delivered, 55);
  EXPECT_EQ(r.insurance, 0);
  EXPECT_FALSE(r.fell_back);

  pace_t pace;
  pace.reset(mode_e::active, t0);
  pace.note_delivered(t0);
  // 上一張才剛交付：事件先記著，等到上限那一刻，不提前抓
  const auto early = pace.decide(at_ms(1), k_60fps, at_ms(1000), true, false);
  EXPECT_EQ(early.action, action_e::wait);
  EXPECT_TRUE(early.pending);
  EXPECT_EQ(early.wake_at, t0 + k_60fps);
  EXPECT_EQ(pace.decide(t0 + k_60fps, k_60fps, at_ms(1000), false, false).action, action_e::grab);
}

// 反例（改幀率）：上限照「上次交付＋現在的間隔」算。變慢就往後、變快就提前，
// 兩邊都只重算這一次，不用等舊間隔走完，也不會因為變快就爆量。
TEST(X11DamagePace, FrameRateChangeMovesTheCap) {
  pace_t pace;
  pace.reset(mode_e::active, t0);
  pace.note_delivered(t0);
  EXPECT_EQ(pace.decide(at_ms(10), k_60fps, at_ms(1000), true, false).action, action_e::wait);

  const auto slow = std::chrono::nanoseconds {std::chrono::seconds {1}} / 1;
  const auto slowed = pace.decide(at_ms(10), slow, at_ms(1000), false, false);
  EXPECT_EQ(slowed.action, action_e::wait);
  EXPECT_EQ(slowed.wake_at, t0 + slow);

  const auto fast = std::chrono::nanoseconds {std::chrono::seconds {1}} / 1000;
  EXPECT_EQ(pace.decide(at_ms(10), fast, at_ms(1000), false, false).action, action_e::grab);
}

// 反例（時鐘很久沒叫）：隔一小時再問，只做一張保險（或一張事件畫面），
// 不會補算這一小時的格數、也不會連續觸發。統計視窗也只結算一次。
TEST(X11DamagePace, LongClockGapDoesNotBurst) {
  pace_t pace;
  pace.reset(mode_e::active, t0);
  pace.note_delivered(t0);

  const auto far = t0 + 1h;
  EXPECT_EQ(pace.decide(far, k_60fps, at_ms(16), false, false).action, action_e::insurance);
  pace.note_insurance_grab(far);
  EXPECT_EQ(pace.decide(far, k_60fps, at_ms(16), false, false).action, action_e::skip);
  // 格線被推走之後就只是等待下一格，不會再爆
  EXPECT_EQ(pace.decide(far, k_60fps, far + k_60fps, false, false).action, action_e::wait);

  stats_t st;
  EXPECT_TRUE(pace.take_stats_if_due(far, st));
  EXPECT_EQ(st.insurance, 1u);
  EXPECT_FALSE(pace.take_stats_if_due(far, st));

  pace_t with_event;
  with_event.reset(mode_e::active, t0);
  with_event.note_delivered(t0);
  EXPECT_EQ(with_event.decide(far, k_60fps, at_ms(16), true, false).action, action_e::grab);
}

// 游標：位置或圖案變了（呼叫端用 XFixes 指紋比）也算變化，但一樣受幀率上限管。
// 沒變化就不觸發；第一張之前沒基準時照舊先抓一張建立基準。
TEST(X11DamagePace, CursorChangeCountsButRespectsTheCap) {
  pace_t pace;
  pace.reset(mode_e::active, t0);
  EXPECT_EQ(pace.decide(t0, k_60fps, t0, false, false).action, action_e::grab);
  pace.note_delivered(t0);

  const auto early = pace.decide(at_ms(5), k_60fps, at_ms(100), false, true);
  EXPECT_EQ(early.action, action_e::wait);
  EXPECT_TRUE(early.pending);
  EXPECT_EQ(early.wake_at, t0 + k_60fps);
  EXPECT_EQ(pace.decide(at_ms(5), k_60fps, at_ms(100), false, false).action, action_e::wait);
  EXPECT_EQ(pace.decide(t0 + k_60fps, k_60fps, at_ms(100), false, false).action, action_e::grab);

  // 慢幀率時保險來得比格線早：游標在保險之前變了，格線那一次要抓而不是略過
  pace_t slow_pace;
  slow_pace.reset(mode_e::active, t0);
  slow_pace.note_delivered(t0);
  const auto interval10 = std::chrono::nanoseconds {std::chrono::seconds {1}} / 10;
  EXPECT_EQ(slow_pace.decide(at_ms(50), interval10, at_ms(100), false, true).action, action_e::wait);
  EXPECT_EQ(slow_pace.decide(at_ms(100), interval10, at_ms(100), false, false).action, action_e::grab);
}

// 沒有 XDamage（unavailable）：完全照舊，等到格線就抓，事件早到也不提前。
TEST(X11DamagePace, UnavailableGrabsEveryTickLikeBefore) {
  pace_t pace;
  pace.reset(mode_e::unavailable, t0);
  EXPECT_TRUE(pace.grabbing_every_frame());
  EXPECT_EQ(pace.decide(at_ms(5), k_60fps, at_ms(16), true, true).action, action_e::wait);
  EXPECT_EQ(pace.decide(at_ms(16), k_60fps, at_ms(16), false, false).action, action_e::grab);
}

// 改回每格抓只發生一次：之後的保險差異不再重複回報（log 不會洗版）。
TEST(X11DamagePace, FallbackHappensOnce) {
  pace_t pace;
  pace.reset(mode_e::active, t0);
  pace.note_delivered(t0);
  pace.note_insurance_grab(at_ms(100));
  EXPECT_TRUE(pace.note_insurance_diff(at_ms(100)));
  EXPECT_EQ(pace.mode(), mode_e::fallback_all);
  EXPECT_FALSE(pace.note_insurance_diff(at_ms(200)));
  EXPECT_FALSE(pace.force_fallback());
  EXPECT_EQ(pace.stats().insurance_diff, 2u);
  EXPECT_EQ(pace.stats().grabbed, 3u);

  pace_t conn;
  conn.reset(mode_e::active, t0);
  EXPECT_TRUE(conn.force_fallback());
  EXPECT_FALSE(conn.force_fallback());
}

TEST(X11DamagePace, StatsWindowIsTenSeconds) {
  pace_t pace;
  pace.reset(mode_e::active, t0);
  pace.note_delivered(t0);
  stats_t st;
  EXPECT_FALSE(pace.take_stats_if_due(t0 + 9s, st));
  EXPECT_TRUE(pace.take_stats_if_due(t0 + 10s, st));
  EXPECT_EQ(st.grabbed, 1u);
  EXPECT_EQ(st.skipped, 0u);
  EXPECT_FALSE(pace.take_stats_if_due(t0 + 10s, st));
}

namespace {
  std::vector<std::uint8_t> frame(int w, int h) {
    std::vector<std::uint8_t> img(static_cast<std::size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        auto *p = &img[(static_cast<std::size_t>(y) * w + x) * 4];
        p[0] = static_cast<std::uint8_t>(x);
        p[1] = static_cast<std::uint8_t>(y);
        p[2] = static_cast<std::uint8_t>(x ^ y);
        p[3] = 255;
      }
    }
    return img;
  }

  void paint(std::vector<std::uint8_t> &img, int w, int x0, int y0, int bw, int bh, std::uint8_t v) {
    for (int y = y0; y < y0 + bh; ++y) {
      for (int x = x0; x < x0 + bw; ++x) {
        auto *p = &img[(static_cast<std::size_t>(y) * w + x) * 4];
        p[0] = v;
        p[1] = static_cast<std::uint8_t>(v + 1);
        p[2] = static_cast<std::uint8_t>(v + 2);
      }
    }
  }
}  // namespace

TEST(X11DamageSample, SameFrameDoesNotDiffer) {
  const auto img = frame(64, 64);
  const auto a = make_sample(img.data(), 64, 64, 64 * 4, 4, 0);
  const auto b = make_sample(img.data(), 64, 64, 64 * 4, 4, 1);
  EXPECT_TRUE(a.valid());
  EXPECT_FALSE(samples_differ(a, make_sample(img.data(), 64, 64, 64 * 4, 4, 0)));
  EXPECT_FALSE(samples_differ(b, make_sample(img.data(), 64, 64, 64 * 4, 4, 1)));
}

// 大面積變化不管落在格線哪裡都偵測得到（漏事件的三種情境都是這種）
TEST(X11DamageSample, LargeChangeIsAlwaysCaught) {
  const auto base = frame(64, 64);
  const int spots[][2] {{0, 0}, {13, 29}, {31, 7}, {32, 32}};
  for (const auto &s : spots) {
    auto img = base;
    paint(img, 64, s[0], s[1], 32, 32, 200);
    EXPECT_TRUE(samples_differ(make_sample(base.data(), 64, 64, 256, 4, 0), make_sample(img.data(), 64, 64, 256, 4, 0))) << s[0] << "," << s[1];
    EXPECT_TRUE(samples_differ(make_sample(base.data(), 64, 64, 256, 4, 1), make_sample(img.data(), 64, 64, 256, 4, 1))) << s[0] << "," << s[1];
  }
}

// 取樣法文件誠實寫的盲點：16 像素格線之間的小變化兩個 phase 都可能漏掉；
// 落在格線點上就抓得到。游標這種小目標另有 XFixes 指紋，不靠取樣。
TEST(X11DamageSample, TinyChangeBetweenGridPointsCanBeMissed) {
  const auto base = frame(64, 64);
  auto tiny = base;
  paint(tiny, 64, 4, 4, 1, 1, 200);
  EXPECT_FALSE(samples_differ(make_sample(base.data(), 64, 64, 256, 4, 0), make_sample(tiny.data(), 64, 64, 256, 4, 0)));
  EXPECT_FALSE(samples_differ(make_sample(base.data(), 64, 64, 256, 4, 1), make_sample(tiny.data(), 64, 64, 256, 4, 1)));

  auto on_grid = base;
  paint(on_grid, 64, 16, 16, 1, 1, 200);
  EXPECT_TRUE(samples_differ(make_sample(base.data(), 64, 64, 256, 4, 0), make_sample(on_grid.data(), 64, 64, 256, 4, 0)));
}

// row_pitch 大於寬×pixel_pitch（XImage 常見）、pixel_pitch 不是 4 時也照一樣取樣
TEST(X11DamageSample, HandlesPitchAndStride) {
  constexpr int w = 48, h = 32, pitch = 4, row_pitch = w * pitch + 16;
  std::vector<std::uint8_t> img(static_cast<std::size_t>(row_pitch) * h, 0);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      auto *p = &img[static_cast<std::size_t>(y) * row_pitch + x * pitch];
      p[0] = static_cast<std::uint8_t>(x * 3);
      p[1] = static_cast<std::uint8_t>(y * 5);
      p[3] = 255;
    }
  }
  const auto a = make_sample(img.data(), w, h, row_pitch, pitch, 0);
  EXPECT_TRUE(a.valid());
  EXPECT_FALSE(samples_differ(a, make_sample(img.data(), w, h, row_pitch, pitch, 0)));

  auto changed = img;
  auto *p = &changed[0];
  p[0] = static_cast<std::uint8_t>(p[0] ^ 0xff);
  EXPECT_TRUE(samples_differ(a, make_sample(changed.data(), w, h, row_pitch, pitch, 0)));

  EXPECT_FALSE(make_sample(nullptr, w, h, row_pitch, pitch, 0).valid());
  EXPECT_FALSE(make_sample(img.data(), 0, h, row_pitch, pitch, 0).valid());
  EXPECT_FALSE(make_sample(img.data(), w, h, 0, pitch, 0).valid());
}

// 尺寸對不上當作有變化（解析度已換，重建會把基準清掉，這裡不讓它裝沒事）
TEST(X11DamageSample, GeometryMismatchDiffers) {
  const auto img = frame(64, 64);
  const auto a = make_sample(img.data(), 64, 64, 256, 4, 0);
  const auto b = make_sample(img.data(), 32, 64, 128, 4, 0);
  EXPECT_TRUE(samples_differ(a, b));
  EXPECT_TRUE(samples_differ(a, make_sample(img.data(), 64, 64, 256, 4, 1)));
}

// 內容比幀率快、抓一張要 5 ms、每次都晚醒 0.2 ms：十秒仍要有 600 張，不可以每格都多出抓圖的時間
TEST(X11DamagePaceRate, SlowGrabsAndLateWakesKeepTheFullRate) {
  using namespace x11_damage_pace;
  using namespace std::chrono_literals;
  const std::chrono::nanoseconds interval {16'666'667};
  const clock::time_point t0 {100s};
  pace_t pace;
  pace.reset(mode_e::active, t0);
  auto now = t0;
  int frames = 0;
  while (now < t0 + 10s) {
    const auto d = pace.decide(now, interval, now, true, false);
    if (d.action == action_e::grab) {
      pace.note_delivered(now, interval);
      ++frames;
      now += 5ms;
    } else {
      ASSERT_EQ(d.action, action_e::wait);
      ASSERT_GT(d.wake_at, now);
      now = d.wake_at + 200us;
    }
  }
  EXPECT_GE(frames, 598);
  EXPECT_LE(frames, 602);
}

TEST(X11DamagePaceRate, ChangeDuringAGrabAsksForAnother) {
  using namespace x11_damage_pace;
  using namespace std::chrono_literals;
  const clock::time_point t0 {100s};
  pace_t pace;
  pace.reset(mode_e::active, t0);
  pace.note_delivered(t0, 16ms);
  pace.mark_pending();
  EXPECT_EQ(pace.decide(t0 + 5ms, 16ms, t0 + 16ms, false, false).action, action_e::wait);
  EXPECT_EQ(pace.decide(t0 + 16ms, 16ms, t0 + 16ms, false, false).action, action_e::grab);
}
