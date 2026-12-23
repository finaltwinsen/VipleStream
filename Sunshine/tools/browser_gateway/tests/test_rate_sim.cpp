// 用簡單的線路模型跑正式的碼率規則：頻寬夠時不可以一直變糊，頻寬不夠時要收得下來（docs/specs/browser_streaming.md §6）
#include "check.h"
#include "rate_control.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <random>
#include <string>
#include <vector>

using namespace gw;

namespace {
  constexpr uint64_t one_way = 40;
  constexpr double packet_bytes = 1150;

  struct link_t {
    std::function<double(uint64_t)> capacity = [](uint64_t) {
      return 20000.0;
    };
    double loss = 0;  ///< 隨機丟包（UDP）
    uint64_t stall_every = 0;  ///< TCP 掉封包：平均多久停一次
    uint64_t stall_ms = 0;
    double content = 1;  ///< 畫面內容用掉目標碼率的幾成
    int limit = 5000;
  };

  struct result_t {
    double average {};  ///< 第 30 秒之後的平均目標碼率
    int lowest {1 << 30};
    int last {};
    int64_t worst_queue {};  ///< 最後一段時間真正的排隊（毫秒）
    double sent_part {};  ///< 送出去的幀佔全部的比例
    double queue_average {};  ///< 第 30 秒之後真正的排隊（毫秒）
    int64_t queue_p95 {};
  };

  struct frame_t {
    uint64_t sent;
    uint64_t arrives;
    uint16_t seq;
    bool delivered;
  };

  result_t run(const link_t &link, bool udp, uint64_t seconds, uint64_t queue_from = 30000) {
    std::mt19937 rng {7};
    std::uniform_real_distribution<double> u {0, 1};
    rate_controller_t rate;
    send_clock_t clock;
    loss_meter_t meter;
    ws_video_gate_t gate;
    rate.start(link.limit, true, 0);
    std::deque<frame_t> frames;
    std::deque<std::pair<uint64_t, std::function<void(uint64_t)>>> reports;
    double busy_until = 0;
    uint16_t seq = 0;
    int32_t lost = 0;
    uint64_t stall_end = 0;
    uint64_t next_stall = link.stall_every;
    uint64_t next_report = 250;
    int64_t queue = 0;
    uint64_t queue_at = 0;
    bool key = true;
    result_t r;
    double sum = 0;
    std::vector<int64_t> waits;
    int count = 0;
    int offered = 0;
    int passed = 0;
    int applied = rate.take_update(0).value_or(0);
    frame_t got {};
    int32_t lost_seen = 0;
    for (uint64_t t = 1; t < seconds * 1000; ++t) {
      if (link.stall_every && t >= next_stall) {
        stall_end = t + link.stall_ms;
        next_stall = stall_end + static_cast<uint64_t>(link.stall_every * (0.5 + u(rng)));
      }
      if (t % 16 == 0) {
        ++offered;
        int64_t backlog = rate.queue_delay_ms();
        if (udp) {
          if (gate.dropping()) {
            queue = std::max<int64_t>(queue - static_cast<int64_t>(t - queue_at), 0);
          }
          queue_at = t;
          backlog = queue;
        }
        const auto v = gate.on_frame(t, key, backlog);
        if (v.send) {
          ++passed;
          const double bytes = applied / 8.0 * 16 * link.content * (0.7 + 0.6 * u(rng)) * (key ? 4 : 1);
          key = false;
          const double start = std::max(busy_until, static_cast<double>(t));
          const auto packets = static_cast<int>(bytes / packet_bytes) + 1;
          bool ok = !(udp && start - static_cast<double>(t) > 500);
          int gone = 0;
          for (int i = 0; udp && i < packets; ++i) {
            gone += !ok || u(rng) < link.loss;
          }
          if (ok) {
            busy_until = start + bytes * 8 / link.capacity(t);
          }
          seq = static_cast<uint16_t>(seq + packets);
          lost += gone;
          clock.on_sent(static_cast<uint32_t>(t), t, static_cast<size_t>(bytes));
          frames.push_back({t, static_cast<uint64_t>(std::max(busy_until, start)) + one_way, seq, ok});
          if (t > 30000) {
            waits.push_back(static_cast<int64_t>(start) - static_cast<int64_t>(t));
          }
          if (t > queue_from) {
            r.worst_queue = std::max(r.worst_queue, static_cast<int64_t>(start) - static_cast<int64_t>(t));
          }
        }
        key = key || v.request_idr;
      }
      while (!frames.empty() && frames.front().arrives <= t && (udp || t >= stall_end)) {
        if (frames.front().delivered) {
          got = frames.front();
          lost_seen = lost;
        }
        frames.pop_front();
      }
      if (t >= next_report) {
        next_report = t + (udp ? (t % 7 ? 200u : 1000u) : 250);
        if (got.sent) {
          reports.push_back({t + one_way, [&, g = got, l = lost_seen](uint64_t now) {
                               const auto a = clock.acknowledge(static_cast<uint32_t>(g.sent), now);
                               feedback_t fb {.now = now, .delay_ms = a.delay_ms, .delivered_kbps = a.delivered_kbps, .offered_kbps = a.offered_kbps, .advanced = a.advanced};
                               if (udp) {
                                 fb.loss_permille = meter.on_report(now, g.seq, l);
                               }
                               if (udp && !a.advanced && !a.drained && fb.loss_permille <= rate_controller_t::loss_limit_permille) {
                                 return;  // 與 controller_t::on_rtc_report 相同
                               }
                               rate.on_feedback(fb);
                               queue = rate.queue_delay_ms();
                               queue_at = now;
                               applied = rate.take_update(now).value_or(applied);
                             }});
        }
      }
      while (!reports.empty() && reports.front().first <= t) {
        reports.front().second(t);
        reports.pop_front();
      }
      if (t > 30000) {
        sum += applied;
        ++count;
        r.lowest = std::min(r.lowest, applied);
      }
    }
    r.average = sum / std::max(count, 1);
    r.last = applied;
    if (!waits.empty()) {
      for (const auto w : waits) {
        r.queue_average += static_cast<double>(w) / static_cast<double>(waits.size());
      }
      std::sort(waits.begin(), waits.end());
      r.queue_p95 = waits[waits.size() * 95 / 100];
    }
    r.sent_part = static_cast<double>(passed) / offered;
    return r;
  }

  result_t show(const char *name, result_t r) {
    std::printf("  %-44s avg %5.0f low %5d end %5d queue avg %3.0f p95 %4lld max %4lld ms, frames %.1f%%\n", name, r.average, r.lowest, r.last, r.queue_average, static_cast<long long>(r.queue_p95), static_cast<long long>(r.worst_queue), r.sent_part * 100);
    return r;
  }
}  // namespace

int main() {
  // 頻寬 20 Mbps、上限 5 Mbps：零星丟包與停頓不該變糊
  CHECK(show("udp clean", run({}, true, 300)).average > 4900);
  CHECK(show("udp 1% loss", run({.loss = 0.01}, true, 900)).average > 4700);
  CHECK(show("udp 0.5% loss, still picture", run({.loss = 0.005, .content = 0.1}, true, 900)).average > 4700);
  CHECK(show("udp 1% loss, still picture", run({.loss = 0.01, .content = 0.1}, true, 900)).average > 4300);
  CHECK(show("udp 8% loss", run({.loss = 0.08}, true, 300)).average < 1000);
  CHECK(show("tcp clean", run({}, false, 300)).average > 4900);
  CHECK(show("tcp stall 400 ms every 15 s", run({.stall_every = 15000, .stall_ms = 400}, false, 900)).average > 4500);
  CHECK(show("tcp stall 300 ms every 10 s", run({.stall_every = 10000, .stall_ms = 300}, false, 900)).average > 4500);
  CHECK(show("tcp stall 800 ms every 20 s", run({.stall_every = 20000, .stall_ms = 800}, false, 900)).average > 4000);

  // 頻寬不夠：平均用到大部分，排隊不能一直很長
  for (const bool udp : {true, false}) {
    link_t narrow;
    narrow.capacity = [](uint64_t) {
      return 4200.0;
    };
    const auto n = show(udp ? "udp 4.2 Mbps" : "tcp 4.2 Mbps", run(narrow, udp, 300));
    CHECK(n.average > 3000 && n.average < 4300 && n.sent_part > 0.97);

    link_t drop;
    drop.capacity = [](uint64_t t) {
      return t < 40000 ? 6000.0 : 1500.0;
    };
    const auto d = show(udp ? "udp 6 -> 1.5 Mbps, after 3 s" : "tcp 6 -> 1.5 Mbps, after 3 s", run(drop, udp, 100, 43000));
    CHECK(d.last < 1700 && d.last > 900 && d.worst_queue < 600);
  }
  // 上限遠高於線路（車上實測的樣子）：不可以反覆把線路塞滿再退
  for (const bool udp : {true, false}) {
    link_t car;
    car.limit = 13000;
    car.capacity = [](uint64_t) {
      return 8500.0;
    };
    const auto c = show(udp ? "udp 8.5 Mbps, limit 13" : "tcp 8.5 Mbps, limit 13", run(car, udp, 600));
    CHECK(c.average > 6500 && c.queue_average < 25 && c.queue_p95 < 100);
    car.capacity = [](uint64_t t) {
      return 8500.0 + 2500.0 * std::sin(static_cast<double>(t) / 7000);
    };
    const auto w = show(udp ? "udp 6-11 Mbps wave, limit 13" : "tcp 6-11 Mbps wave, limit 13", run(car, udp, 600));
    CHECK(w.average > 5000 && w.queue_average < 35 && w.queue_p95 < 150);
  }
  return report("rate_sim");
}
