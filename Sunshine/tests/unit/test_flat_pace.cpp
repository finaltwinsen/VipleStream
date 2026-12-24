/**
 * @file tests/unit/test_flat_pace.cpp
 * @brief §PACE-2D：平面場次尾段遺失的分類、自動分散送出的開關與碼率天花板（src/flat_pace.h）。
 */
#include "../tests_common.h"

#include <random>
#include <src/flat_pace.h>
#include <vector>

namespace fp = flat_pace;
using namespace std::chrono_literals;

namespace {
  using tp = fp::clock::time_point;
  constexpr tp k_t0 {1000s};

  /// 收到前 recv 個、後面都沒到
  fp::report_t tail_report(std::uint32_t frame, int data, int parity, int recv) {
    fp::report_t r;
    r.frame = frame;
    r.total_data = data;
    r.total_parity = parity;
    r.recv_data = std::min(recv, data);
    r.recv_parity = recv - r.recv_data;
    r.highest = (std::uint16_t) (60000 + recv - 1);
    r.next_contig = (std::uint16_t) (60000 + recv);
    return r;
  }

  /// client 換到下一張時補的那一筆：frames 張、最後一張是 frame
  fp::report_t whole_report(std::uint32_t frame, int data, int parity, int frames) {
    fp::report_t r;
    r.frame = frame;
    r.total_data = data;
    r.total_parity = parity;
    r.missing = (data + parity) * frames;
    return r;
  }

  /// 照 client 的規則由「哪幾個有收到」算出回報
  fp::report_t from_marks(std::uint32_t frame, int data, const std::vector<bool> &got, std::uint16_t base) {
    fp::report_t r;
    r.frame = frame;
    r.total_data = data;
    r.total_parity = (int) got.size() - data;
    int highest = -1;
    int first_missing = (int) got.size();
    for (int i = 0; i < (int) got.size(); ++i) {
      if (got[i]) {
        ++(i < data ? r.recv_data : r.recv_parity);
        highest = i;
      } else {
        first_missing = std::min(first_missing, i);
      }
    }
    for (int i = 0; i < highest; ++i) {
      r.missing += !got[i];
    }
    r.highest = (std::uint16_t) (base + std::max(highest, 0));
    r.next_contig = (std::uint16_t) (base + first_missing);
    return r;
  }

  /// 每隔 every 掉一次尾段，直到開；回傳開的時刻（limit 內沒開回 k_t0）
  tp run_until_on(fp::auto_t &a, tp from, std::chrono::milliseconds every, std::chrono::seconds limit) {
    std::uint32_t frame = 1000;
    for (tp t = from; t < from + limit; t += every, frame += 40) {
      if (a.note(tail_report(frame, 110, 11, 95), true, false, t) == fp::change_e::on) {
        return t;
      }
    }
    return k_t0;
  }
}  // namespace

TEST(FlatPace, SpreadFollowsPacketCountIntervalAndCap) {
  EXPECT_EQ(fp::spread_us(0, 40), 0);
  EXPECT_EQ(fp::spread_us(48, 40), 0);  // 小畫面不多延遲
  EXPECT_EQ(fp::spread_us(60, 40), 4800);
  EXPECT_EQ(fp::spread_us(100, 40), 8000);
  EXPECT_EQ(fp::spread_us(400, 40), 8000);  // 絕對上限
  EXPECT_EQ(fp::spread_us(100, 60), 1000000 / 60 / 3);  // 一張間隔的 1/3
  EXPECT_EQ(fp::spread_us(100, 120), 1000000 / 120 / 3);
  EXPECT_EQ(fp::spread_us(100, 0), 8000);
}

TEST(FlatPace, SpreadFollowsTheRateTheClientAskedForLater) {
  fp::shared_t tx;
  EXPECT_EQ(fp::spread_us(100, tx.fps_or(40)), 8000);  // 沒改過：照開場的
  tx.fps = 120;  // 停補，主機改送完整幀率：一張不可以攤掉將近整個間隔（8.3 ms）
  EXPECT_EQ(fp::spread_us(100, tx.fps_or(40)), 1000000 / 120 / 3);
  tx.fps = 40;  // 恢復補幀
  EXPECT_EQ(fp::spread_us(100, tx.fps_or(40)), 8000);
}

TEST(FlatPace, RateIsNeverFasterThanTheLineRate) {
  EXPECT_EQ(fp::packets_per_ms(100, 8000, 96), 13u);
  EXPECT_EQ(fp::packets_per_ms(400, 8000, 96), 50u);
  EXPECT_EQ(fp::packets_per_ms(2000, 8000, 96), 96u);
  EXPECT_EQ(fp::packets_per_ms(100, 0, 96), 96u);
  EXPECT_EQ(fp::packets_per_ms(100, 8000, 6), 6u);  // smooth_pacing 已經更慢
  EXPECT_EQ(fp::packets_per_ms(49, 8000000, 96), 1u);
}

TEST(FlatPace, ParsesTheBigEndianReport) {
  const std::uint8_t raw[21] = {0x00, 0x01, 0x02, 0x03, 0xff, 0xfe, 0xff, 0xf0, 0x00, 0x05, 0x00, 0x6e, 0x00, 0x0b, 0x00, 0x5f, 0x00, 0x01, 10, 0, 1};
  const auto r = fp::parse(raw);
  EXPECT_EQ(r.frame, 0x00010203u);
  EXPECT_EQ(r.highest, 0xfffe);
  EXPECT_EQ(r.next_contig, 0xfff0);
  EXPECT_EQ(r.missing, 5);
  EXPECT_EQ(r.total(), 121);
  EXPECT_EQ(r.received(), 96);
}

TEST(FlatPace, ClassifiesWhereThePacketsWereLost) {
  EXPECT_EQ(fp::classify(tail_report(1, 110, 11, 95)), fp::loss_e::tail);
  EXPECT_EQ(fp::classify(tail_report(1, 110, 55, 72)), fp::loss_e::tail);  // FEC 50% 也一樣整段掉
  EXPECT_EQ(fp::classify(tail_report(1, 110, 11, 115)), fp::loss_e::recovered);
  EXPECT_EQ(fp::classify(tail_report(1, 30, 3, 20)), fp::loss_e::scattered);  // 小到不會分散：不算
  EXPECT_EQ(fp::classify(whole_report(1, 110, 11, 1)), fp::loss_e::whole);
  EXPECT_EQ(fp::classify(fp::report_t {}), fp::loss_e::recovered);

  // 前面零星缺 2 個、尾巴缺 40 個：主因還是尾段
  std::vector<bool> got(121, true);
  std::fill(got.begin() + 81, got.end(), false);
  got[10] = got[50] = false;
  EXPECT_EQ(fp::classify(from_marks(1, 110, got, 65500)), fp::loss_e::tail);  // 序號繞回

  // 中間一段 40 個沒到、後面又收到
  got.assign(121, true);
  std::fill(got.begin() + 40, got.begin() + 80, false);
  EXPECT_EQ(fp::classify(from_marks(1, 110, got, 65500)), fp::loss_e::gap);
}

TEST(FlatPace, RandomLossIsNeverMistakenForTailLoss) {
  // 12% 與 20% 的隨機遺失：救不回的那些幾乎都要判成零散，而且不會把分散送出打開
  std::mt19937 rng(7);
  for (const double p : {0.12, 0.20}) {
    std::bernoulli_distribution drop(p);
    int bad = 0;
    int burst = 0;
    for (int i = 0; i < 4000; ++i) {
      std::vector<bool> got(121);
      for (std::size_t k = 0; k < got.size(); ++k) {
        got[k] = !drop(rng);
      }
      const auto kind = fp::classify(from_marks((std::uint32_t) i, 110, got, (std::uint16_t) (i * 121)));
      if (kind != fp::loss_e::recovered) {
        ++bad;
        burst += kind != fp::loss_e::scattered;
      }
    }
    EXPECT_GT(bad, 500);
    EXPECT_LE(burst * 200, bad) << p;  // 不到 0.5%
  }
}

TEST(FlatPace, TurnsOnAfterThreeLossesCloseTogether) {
  fp::auto_t a;
  EXPECT_EQ(a.note(tail_report(1, 110, 11, 95), true, false, k_t0), fp::change_e::none);
  EXPECT_EQ(a.note(tail_report(50, 110, 11, 95), true, false, k_t0 + 1s), fp::change_e::none);
  EXPECT_EQ(a.note(tail_report(90, 110, 11, 95), true, false, k_t0 + 2s), fp::change_e::on);
  EXPECT_TRUE(a.on());
  EXPECT_DOUBLE_EQ(a.before_per_min(), 18);  // 只看了 2 秒：用 10 秒當分母，不把剛開始掉的幾張放大
  EXPECT_EQ(a.before_s(), 2);
  a.note(tail_report(200, 110, 11, 95), true, false, k_t0 + 22s);
  EXPECT_DOUBLE_EQ(a.after_per_min(k_t0 + 62s), 1);

  // 每 6 秒一次（10 秒內不到三次）不開
  fp::auto_t sparse;
  EXPECT_EQ(run_until_on(sparse, k_t0 + 1s, 6s, 300s), k_t0);

  // 一次中斷連掉幾張、同一張的兩個 FEC block，都只算一次
  fp::auto_t outage;
  for (int i = 0; i < 6; ++i) {
    EXPECT_EQ(outage.note(tail_report(100 + i, 110, 11, 90), true, false, k_t0 + 25ms * i), fp::change_e::none);
    EXPECT_EQ(outage.note(tail_report(100 + i, 110, 11, 60), true, false, k_t0 + 25ms * i), fp::change_e::none);
  }
  EXPECT_FALSE(outage.on());
}

TEST(FlatPace, StaysOffWhenItWouldNotHelp) {
  std::uint32_t f = 0;
  fp::auto_t a;
  for (tp t = k_t0; t < k_t0 + 60s; t += 500ms, f += 20) {
    EXPECT_EQ(a.note(tail_report(f, 110, 11, 95), false, false, t), fp::change_e::none);  // QUIC、多連線、外地
    EXPECT_EQ(a.note(tail_report(f + 1, 110, 11, 95), true, true, t), fp::change_e::none);  // 真的塞車
    EXPECT_EQ(a.note(tail_report(f + 2, 30, 3, 20), true, false, t), fp::change_e::none);  // 小畫面
    EXPECT_EQ(a.note(whole_report(f + 5, 110, 11, 1), true, false, t), fp::change_e::none);  // 整張沒到
    EXPECT_EQ(a.note(tail_report(f + 7, 110, 11, 115), true, false, t), fp::change_e::none);  // 補回來了
  }
  EXPECT_FALSE(a.on());
}

TEST(FlatPace, TurnsOffOnlyAfterAQuietHoldAndHoldsLongerIfItWasTooEarly) {
  fp::auto_t a;
  tp t = run_until_on(a, k_t0 + 1s, 2s, 60s);
  ASSERT_TRUE(a.on());
  EXPECT_EQ(a.hold(), 120s);

  // 每 50 秒掉一次就一直開著；停了之後，120 秒內最多一次才關
  tp now = t;
  for (int i = 1; i <= 20; ++i) {
    now = t + 50s * i;
    a.note(tail_report(5000 + i * 100, 110, 11, 95), true, false, now);
    EXPECT_EQ(a.tick(true, now + 49s), fp::change_e::none) << i;
  }
  EXPECT_EQ(a.tick(true, now + 69s), fp::change_e::none);
  EXPECT_EQ(a.tick(true, now + 71s), fp::change_e::off_clean);  // 倒數第二次（now − 50 s）也滿 120 秒了
  EXPECT_FALSE(a.on());

  // 關掉 30 秒後又開：這次撐兩倍
  t = run_until_on(a, now + 100s, 2s, 60s);
  ASSERT_TRUE(a.on());
  EXPECT_EQ(a.hold(), 240s);
  EXPECT_EQ(a.tick(true, t + 239s), fp::change_e::none);
  EXPECT_EQ(a.tick(true, t + 245s), fp::change_e::off_clean);

  // 隔很久才又開：回到 120 秒
  t = run_until_on(a, t + 1000s, 2s, 60s);
  ASSERT_TRUE(a.on());
  EXPECT_EQ(a.hold(), 120s);

  // 換路徑立刻關，而且不算關得太早
  EXPECT_EQ(a.tick(false, t + 1s), fp::change_e::off_path);
  run_until_on(a, t + 10s, 2s, 60s);
  EXPECT_EQ(a.hold(), 120s);
}

TEST(FlatPace, TailLossDoesNotAskForMoreFec) {
  fp::auto_t a;
  // 沒開：原樣傳回
  a.note(tail_report(1, 110, 11, 95), true, false, k_t0);
  a.note(whole_report(1, 110, 11, 1), true, false, k_t0);
  EXPECT_EQ(a.settle(121), 121);
  EXPECT_FALSE(a.window_burst());

  run_until_on(a, k_t0 + 1s, 1s, 30s);
  ASSERT_TRUE(a.on());
  a.settle(0);

  // 純尾段：client 先報缺 0、再把同一張估成整張
  const tp t = k_t0 + 60s;
  a.note(tail_report(9000, 110, 11, 95), true, false, t);
  a.note(whole_report(9000, 110, 11, 1), true, false, t);
  EXPECT_EQ(a.settle(121), 0);
  EXPECT_TRUE(a.window_burst());
  EXPECT_EQ(a.settle(0), 0);
  EXPECT_FALSE(a.window_burst());

  // 同一個視窗裡另外還有補得回來的缺包：那幾個照舊讓 FEC 升
  a.note(tail_report(9100, 110, 11, 95), true, false, t);
  a.note(whole_report(9100, 110, 11, 1), true, false, t);
  EXPECT_EQ(a.settle(121 + 6), 6);
  EXPECT_TRUE(a.window_burst());

  // 連著掉兩張（後一張整張沒到）：尾段只扣一張
  a.note(tail_report(9200, 110, 11, 95), true, false, t);
  a.note(whole_report(9201, 110, 11, 2), true, false, t);
  EXPECT_EQ(a.settle(242), 121);

  // 中間的洞 FEC 補得回來（後面有收到）：不扣，但碼率那邊仍算短暫離開
  std::vector<bool> got(121, true);
  std::fill(got.begin() + 40, got.begin() + 80, false);
  a.note(from_marks(9300, 110, got, 100), true, false, t);
  EXPECT_EQ(a.settle(40), 40);
  EXPECT_TRUE(a.window_burst());

  // 零散遺失：照舊
  got.assign(121, true);
  for (int i = 0; i < 119; i += 8) {
    got[i] = false;
  }
  a.note(from_marks(9400, 110, got, 100), true, false, t);
  EXPECT_EQ(a.settle(15), 15);
  EXPECT_FALSE(a.window_burst());
}

TEST(FlatPace, CountsFramesOnceForTheLog) {
  fp::auto_t a;
  run_until_on(a, k_t0 + 1s, 1s, 30s);
  ASSERT_TRUE(a.on());
  a.note(tail_report(9000, 110, 11, 95), true, false, k_t0 + 10s);
  a.note(whole_report(9000, 110, 11, 1), true, false, k_t0 + 10s);  // 同一張
  a.note(tail_report(9001, 110, 11, 95), true, false, k_t0 + 11s);
  a.note(whole_report(9003, 110, 11, 3), true, false, k_t0 + 11s);  // 那一張＋後面兩張
  a.note(whole_report(9500, 110, 11, 4), true, false, k_t0 + 12s);  // 沒有先分類過
  auto c = a.take_counts();
  EXPECT_EQ(c.tail, 2u);
  EXPECT_EQ(c.whole, 6u);
  c = a.take_counts();
  EXPECT_EQ(c.tail + c.gap + c.scattered + c.whole, 0u);
}

TEST(FlatPace, CeilingClimbsSlowlyAndEndsAtTheMaximum) {
  fp::auto_t a;
  EXPECT_EQ(a.ceiling_kbps(90000, k_t0), 0);
  run_until_on(a, k_t0 + 1s, 1s, 30s);
  EXPECT_EQ(a.note_cut(40000, k_t0), 36800);
  EXPECT_EQ(a.ceiling_kbps(90000, k_t0 + 7s), 36800);
  EXPECT_EQ(a.ceiling_kbps(90000, k_t0 + 8s), 38640);
  EXPECT_EQ(a.ceiling_kbps(90000, k_t0 + 17s), 38640 * 105 / 100);
  EXPECT_GT(a.ceiling_kbps(90000, k_t0 + 100s), 60000);
  EXPECT_EQ(a.ceiling_kbps(90000, k_t0 + 400s), 0);
  EXPECT_EQ(a.ceiling_kbps(90000, k_t0 + 401s), 0);

  // 關掉就沒有天花板
  a.note_cut(40000, k_t0 + 401s);
  EXPECT_EQ(a.tick(false, k_t0 + 402s), fp::change_e::off_path);
  EXPECT_EQ(a.ceiling_kbps(90000, k_t0 + 402s), 0);
}

namespace {
  struct sim_out_t {
    double lost_per_min = 0;
    double cuts_per_min = 0;
    double mbps = 0;
    double fec = 0;
  };

  /**
   * 閉迴路模擬：client 每秒離開 5 次、平均 4 ms，離開時路由器替它存大約 105 個封包、回來後每 ms 送 80 個；
   * 碼率與 FEC 照 stream.cpp 平面場次的規則（掉了降 15%、1.5 秒沒掉加 15%、FEC 每次 +10%）。
   * enabled＝有沒有接上 flat_pace。
   */
  sim_out_t simulate(bool enabled, unsigned seed) {
    constexpr int k_fps = 40;
    constexpr int k_max = 92000;
    constexpr double k_minutes = 10;
    std::mt19937 rng(seed);
    std::exponential_distribution<double> next_leave(5.0 / 1000);
    std::exponential_distribution<double> leave_len(1.0 / 4);
    std::lognormal_distribution<double> size(-0.0242, 0.22);
    std::normal_distribution<double> queue(105, 20);

    fp::auto_t pace;
    sim_out_t out;
    int applied = k_max;
    int target = k_max;
    int fec = 10;
    int streak = 0;
    int window_lost = 0;
    double last_loss_ms = -1e9;
    double leave_at = next_leave(rng);
    double leave_end = leave_at + leave_len(rng);
    const int frames = (int) (k_minutes * 60 * k_fps);
    for (int f = 0; f < frames; ++f) {
      const double t0 = f * 1000.0 / k_fps;
      const tp now = k_t0 + std::chrono::microseconds((long long) (t0 * 1000));
      const int data = std::max(4, (int) (applied * 1000.0 / 8 / k_fps / 1008 * size(rng)));
      const int total = data + (data * fec + 99) / 100;
      const auto spread = enabled && pace.on() ? fp::spread_us(total, k_fps) : 0;
      const double per_ms = (double) fp::packets_per_ms(total, spread, 96);
      while (leave_end <= t0) {
        leave_at = leave_end + next_leave(rng);
        leave_end = leave_at + leave_len(rng);
      }
      std::vector<bool> got((std::size_t) total, true);
      const int cap = (int) std::max(40.0, queue(rng));
      double backlog = 0;
      double last = 0;
      for (int i = 0; i < total; ++i) {
        const double at = t0 + i / per_ms;
        const bool away = at >= leave_at && at < leave_end;
        if (!away) {
          backlog = std::max(0.0, backlog - (at - last) * 80);
        }
        last = at;
        if (away) {
          got[(std::size_t) i] = ++backlog <= cap;
        }
      }
      const auto r = from_marks((std::uint32_t) f, data, got, (std::uint16_t) f);
      if (r.received() < r.total_data) {
        out.lost_per_min += 1 / k_minutes;
        window_lost += r.missing + (r.missing > 0 ? 0 : total);
        if (enabled) {
          pace.note(r, true, false, now);
          if (r.missing == 0) {
            pace.note(whole_report((std::uint32_t) f, data, total - data, 1), true, false, now);
          }
        }
      }
      out.mbps += applied / 1000.0 / frames;
      out.fec += (double) fec / frames;
      if (f % (k_fps / 2) != 0) {
        continue;
      }
      // 每 500 ms 一輪
      if (enabled) {
        pace.tick(true, now);
      }
      const int fec_lost = pace.settle(window_lost);
      if (fec_lost > 0) {
        fec = std::min(50, fec + 10);
        last_loss_ms = t0;
      } else if (t0 - last_loss_ms > 6000) {
        fec = std::max(10, fec - 5);
      }
      if (window_lost > 15) {
        const int base = std::min(applied, target);
        target = base * (pace.window_burst() ? fp::auto_t::k_cut_pct : 85) / 100;
        if (pace.window_burst()) {
          pace.note_cut(applied, now);
        }
        streak = 0;
      } else if (++streak >= 3) {
        target += std::max(k_max / 20, target * 15 / 100);
        streak = 0;
      }
      const int ceiling = pace.ceiling_kbps(k_max, now);
      target = std::min(target, ceiling > 0 ? ceiling : k_max);
      if (std::abs(target - applied) > applied / 10 || (target > applied && target >= k_max)) {
        out.cuts_per_min += target < applied ? 1 / k_minutes : 0;
        applied = target;
      }
      window_lost = 0;
    }
    return out;
  }
}  // namespace

TEST(FlatPace, ClosedLoopLosesFarFewerFramesAndStopsTheSawtooth) {
  for (const unsigned seed : {1u, 2u, 3u}) {
    const auto before = simulate(false, seed);
    const auto after = simulate(true, seed);
    // 沒有它：每分鐘掉 20 張上下、降碼 20 次上下、FEC 停在接近 50%（實測 30 張、21 次、50%）
    EXPECT_GT(before.lost_per_min, 15) << seed;
    EXPECT_GT(before.cuts_per_min, 15) << seed;
    EXPECT_GT(before.fec, 40) << seed;
    EXPECT_LT(after.lost_per_min * 3, before.lost_per_min) << seed;
    EXPECT_LT(after.cuts_per_min * 6, before.cuts_per_min) << seed;
    EXPECT_LT(after.fec, 25) << seed;
    EXPECT_GT(after.mbps, before.mbps * 0.6) << seed;
    RecordProperty("mbps", std::to_string(after.mbps));
  }
}
