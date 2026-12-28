// 用簡單的線路模型跑正式的碼率規則：頻寬夠時不可以一直變糊，頻寬不夠時要收得下來（docs/specs/browser_streaming.md §6）
#include "check.h"
#include "rate_control.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <functional>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace gw;

namespace {
  constexpr double packet_bytes = 1150;

  struct link_t {
    std::function<double(uint64_t)> capacity = [](uint64_t) {
      return 20000.0;
    };
    double loss = 0;  ///< 隨機丟包（UDP）
    /// 某些時候才有的丟包（換基地台、訊號邊緣），跟送多少無關；加在 loss 上
    std::function<double(uint64_t)> loss_at {};
    double buffer_ms = 500;  ///< 路上的緩衝有多深：排隊超過這麼久的整張丟掉（UDP）
    uint64_t batch_ms = 0;  ///< 行動網路分批放行：每這麼久才到一次
    uint64_t stall_every = 0;  ///< TCP 掉封包：平均多久停一次
    uint64_t stall_ms = 0;
    double content = 1;  ///< 畫面內容用掉目標碼率的幾成
    int limit = 5000;
    int from = 0;  ///< 瀏覽器記得的上次線路能力
    /// 路徑的固定延遲（加在 one_way 上）：換基地台、換路由時會變，跟塞不塞無關
    std::function<double(uint64_t)> extra = [](uint64_t) {
      return 0.0;
    };
    /// 抖動：每 30 毫秒換一個值，都是正的（無線電排程與重送只會讓封包更晚到）
    std::function<double(std::mt19937 &)> jitter {};
    /// 換基地台：這段時間什麼都送不出去，之後接著送
    std::function<double(double)> resume = [](double t) {
      return t;
    };
    uint64_t direct_at = 0;  ///< 什麼時候從入口（TCP）改走直連（UDP）
    int direct_limit = 0;
    int direct_from = 0;  ///< 直連上次撐得住多少（direct_memory_t::kbps）
    uint64_t one_way = 40;
    uint64_t frame_ms = 16;
    bool lower_frames = false;  ///< 碼率撐不起時每兩張送一張（frame_rule_t）
    int width = 1920;
    int height = 1080;
    int full = 60;  ///< 選的張數
    double scale = 1;  ///< H.264 是 1.5
    /// 畫面內容最多用得到多少 kbps（桌面在動但很單純時，編碼器遠用不到目標碼率）
    std::function<double(uint64_t)> demand = [](uint64_t) {
      return 1e9;
    };
    /// 畫面在動嗎；不動時主機每 200 毫秒送一張
    std::function<bool(uint64_t)> moving = [](uint64_t) {
      return true;
    };
  };

  struct result_t {
    double average {};  ///< 第 30 秒之後的平均目標碼率
    int lowest {1 << 30};
    int last {};
    int64_t worst_queue {};  ///< 最後一段時間真正的排隊（毫秒）
    double sent_part {};  ///< 送出去的幀佔全部的比例
    double queue_average {};  ///< 第 30 秒之後真正的排隊（毫秒）
    int64_t queue_p95 {};
    double lost_part {};  ///< 掉的封包佔全部的比例
    std::vector<int> rates;  ///< 每 100 毫秒的目標碼率
    std::vector<int64_t> queues;  ///< 每 100 毫秒內真正的排隊最大值
    std::vector<int> fps;  ///< 每 100 毫秒的張數
    std::vector<uint64_t> switches;  ///< 張數什麼時候變的

    int lowest_in(uint64_t from, uint64_t to) const {
      return *std::min_element(rates.begin() + static_cast<long>(from / 100), rates.begin() + static_cast<long>(std::min<size_t>(to / 100, rates.size())));
    }

    int64_t queue_in(uint64_t from, uint64_t to) const {
      return *std::max_element(queues.begin() + static_cast<long>(from / 100), queues.begin() + static_cast<long>(std::min<size_t>(to / 100, queues.size())));
    }

    /// 從 from 起要幾秒才到 kbps（先掉下去再回來的，算最後一次低於它之後）；沒回來回 9999
    double seconds_to(uint64_t from, int kbps) const {
      size_t last = from / 100;
      for (size_t i = last; i < rates.size(); ++i) {
        if (rates[i] < kbps) {
          last = i + 1;
        }
      }
      return last >= rates.size() ? 9999 : static_cast<double>(last * 100 - from) / 1000;
    }

    /// 第一次到 kbps
    double first_reach(uint64_t from, int kbps) const {
      for (size_t i = from / 100; i < rates.size(); ++i) {
        if (rates[i] >= kbps) {
          return static_cast<double>(i * 100 - from) / 1000;
        }
      }
      return 9999;
    }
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
    frame_rule_t rule;
    int fps = link.full;
    rule.start(0, link.width, link.height, fps, link.scale);
    rate.start(link.limit, true, 0, link.from);
    std::deque<frame_t> frames;
    std::deque<std::pair<uint64_t, std::function<void(uint64_t)>>> reports;
    double busy_until = 0;
    uint16_t seq = 0;
    int32_t lost = 0;
    int64_t all = 0;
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
    double wobble = 0;
    double latest = 0;
    const auto one_way = link.one_way;
    int64_t worst_now = 0;
    for (uint64_t t = 1; t < seconds * 1000; ++t) {
      if (link.direct_at && t == link.direct_at) {
        udp = true;
        rate.on_transport_change(t);
        rate.set_limit(link.direct_limit);
        if (link.direct_from > 0) {
          rate.recall(link.direct_from);
        }
        clock.reset();
        meter.reset();
        gate.open();
        frames.clear();
        reports.clear();
        busy_until = 0;
        got = {};
        queue = 0;
        queue_at = t;
      }
      if (link.jitter && t % 30 == 0) {
        wobble = link.jitter(rng);
      }
      if (link.stall_every && t >= next_stall) {
        stall_end = t + link.stall_ms;
        next_stall = stall_end + static_cast<uint64_t>(link.stall_every * (0.5 + u(rng)));
      }
      if (const int now_fps = link.lower_frames && t % 250 == 0 ? rule.update(t, rate.current_kbps(), rate.limit_kbps(), rate.climbing()) : fps; now_fps != fps) {
        fps = now_fps;
        r.switches.push_back(t);
      }
      const uint64_t frame_ms = link.frame_ms * 60 / static_cast<uint64_t>(fps);
      if (t % (link.moving(t) ? frame_ms : 200) == 0) {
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
          const double bytes = std::min<double>(applied, link.demand(t)) / 8.0 * static_cast<double>(frame_ms) * link.content * (0.7 + 0.6 * u(rng)) * (key ? 4 : 1);
          key = false;
          const double start = link.resume(std::max(busy_until, static_cast<double>(t)));
          const auto packets = static_cast<int>(bytes / packet_bytes) + 1;
          bool ok = !(udp && start - static_cast<double>(t) > link.buffer_ms);
          const double loss = link.loss + (link.loss_at ? link.loss_at(t) : 0);
          int gone = 0;
          for (int i = 0; udp && i < packets; ++i) {
            gone += !ok || u(rng) < loss;
          }
          if (ok) {
            busy_until = start + bytes * 8 / link.capacity(t);
          }
          seq = static_cast<uint16_t>(seq + packets);
          lost += gone;
          all += packets;
          clock.on_sent(static_cast<uint32_t>(t), t, static_cast<size_t>(bytes));
          latest = std::max(latest, std::max(busy_until, start) + one_way + link.extra(t) + wobble);
          if (link.batch_ms) {
            latest = std::ceil(latest / static_cast<double>(link.batch_ms)) * static_cast<double>(link.batch_ms);
          }
          frames.push_back({t, static_cast<uint64_t>(latest), seq, ok});
          worst_now = std::max(worst_now, static_cast<int64_t>(start) - static_cast<int64_t>(t));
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
        // 區網上回報與送出的時間差只有一兩毫秒，間隔固定的話每次都落在同一個位置
        next_report = t + (udp ? (t % 7 ? 200u : 1000u) : 250) + (one_way < 10 ? static_cast<uint64_t>(u(rng) * 17) : 0);
        if (got.sent) {
          reports.push_back({t + one_way, [&, g = got, l = lost_seen](uint64_t now) {
                               const auto a = clock.acknowledge(static_cast<uint32_t>(g.sent), now);
                               feedback_t fb {.now = now, .delay_ms = a.delay_ms, .delivered_kbps = a.delivered_kbps, .offered_kbps = a.offered_kbps, .advanced = a.advanced, .flowing = a.flowing, .drained = a.drained};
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
      if (t % 100 == 0) {
        r.rates.push_back(applied);
        r.queues.push_back(worst_now);
        r.fps.push_back(fps);
        worst_now = 0;
      }
      if (t > 30000) {
        sum += applied;
        ++count;
        r.lowest = std::min(r.lowest, applied);
      }
    }
    r.average = sum / std::max(count, 1);
    r.lost_part = static_cast<double>(lost) / static_cast<double>(std::max<int64_t>(all, 1));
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

  /// 2026-12-25 實際紀錄的樣子：行動網路直連，頻寬 10～28 Mbps 之間飄、偶爾幾秒只剩 5，抖動 20 毫秒上下；
  /// 前 45 秒是桌面（用不到 3 Mbps），之後才開始玩，第 150～170 秒又停在選單。編碼器會多送一成
  link_t phone_link(unsigned seed) {
    std::mt19937 g {seed};
    std::vector<double> wide;
    double x = 0;
    int dip = 0;
    for (int i = 0; i < 400; ++i) {  // 每秒一個值
      x = 0.93 * x + std::normal_distribution<double> {0, 0.13}(g);
      if (dip == 0 && std::uniform_real_distribution<double> {0, 1}(g) < 0.02) {
        dip = 3;
      }
      wide.push_back(dip > 0 ? (--dip, 5000.0) : std::clamp(18000 * std::exp(x), 9000.0, 30000.0));
    }
    link_t l;
    l.limit = 32947;
    l.one_way = 22;
    l.frame_ms = 33;
    l.content = 1.1;
    l.buffer_ms = 1500;
    l.capacity = [wide](uint64_t t) {
      return wide[std::min<size_t>(t / 1000, wide.size() - 1)];
    };
    l.jitter = [](std::mt19937 &r) {
      return std::exponential_distribution<double> {1 / 20.0}(r);
    };
    l.demand = [](uint64_t t) {
      return t < 45000 || (t >= 150000 && t < 170000) ? 3000.0 : 1e9;
    };
    return l;
  }

  struct phone_t {
    double rate {};  ///< 開始玩之後的平均碼率
    double queue {};
    double p95 {};
    double over {};  ///< 排隊超過 100 毫秒的時間（%）
    double start {};  ///< 從不太動變成大量變動的那幾秒，最久的排隊
  };

  phone_t phone_runs() {
    constexpr int runs = 12;
    phone_t sum;
    for (unsigned seed = 1; seed <= runs; ++seed) {
      const auto r = run(phone_link(seed), true, 330);
      const auto n = static_cast<double>(r.queues.size() - 500) * runs;
      for (size_t i = 500; i < r.queues.size(); ++i) {
        sum.over += (r.queues[i] > 100 ? 100 : 0) / n;
        sum.rate += r.rates[i] / n;
      }
      sum.queue += r.queue_average / runs;
      sum.p95 += static_cast<double>(r.queue_p95) / runs;
      sum.start += static_cast<double>(std::max(r.queue_in(45000, 52000), r.queue_in(170000, 177000))) / runs;
    }
    return sum;
  }
  /// 2026-12-28 車機紀錄的樣子：平常夠寬，但每二三十秒就有一兩秒只剩一半。碼率停在高處的話，每次都多等三四百毫秒
  link_t dip_link(unsigned seed, int limit) {
    std::mt19937 g {seed};
    std::uniform_real_distribution<double> u {0, 1};
    std::vector<double> wide(3300, 16000.0);  // 每 100 毫秒一個值
    for (size_t i = 900; i < wide.size(); i += 200 + static_cast<size_t>(200 * u(g))) {
      const double low = 6500 + 3000 * u(g);
      for (size_t n = 8 + static_cast<size_t>(12 * u(g)), k = i; k < std::min(i + n, wide.size()); ++k) {
        wide[k] = low;
      }
    }
    link_t l;
    l.limit = limit;
    l.from = 13000;
    l.one_way = 18;
    l.buffer_ms = 1500;
    l.capacity = [wide](uint64_t t) {
      return wide[std::min<size_t>(t / 100, wide.size() - 1)];
    };
    l.jitter = [](std::mt19937 &r) {
      return std::exponential_distribution<double> {1 / 8.0}(r);
    };
    return l;
  }

  struct dips_t {
    double rate {};  ///< 開始反覆變窄之後的平均碼率
    double hitches {};  ///< 每分鐘有幾次排隊超過 200 毫秒
    double p95 {};
  };

  dips_t dip_runs(bool udp, int limit) {
    constexpr int runs = 12;
    dips_t sum;
    for (unsigned seed = 1; seed <= runs; ++seed) {
      const auto r = run(dip_link(seed, limit), udp, 330);
      const auto n = static_cast<double>(r.queues.size() - 900) * runs;
      bool in = false;
      for (size_t i = 900; i < r.queues.size(); ++i) {
        sum.rate += r.rates[i] / n;
        if (r.queues[i] > 200 && !in) {
          sum.hitches += 600 / n;
        }
        in = r.queues[i] > (in ? 100 : 200);
      }
      sum.p95 += static_cast<double>(r.queue_p95) / runs;
    }
    return sum;
  }
}  // namespace

int main(int argc, char **) {
  {
    const auto p = phone_runs();
    std::printf("  phone, 10-28 Mbps: avg %.0f queue avg %.0f p95 %.0f ms, over 100 ms %.1f%% of the time, %.0f ms when the picture starts to move\n", p.rate, p.queue, p.p95, p.over, p.start);
    // 改之前：p95 192 ms、7.6%、一動起來 1429 ms
    CHECK(p.p95 < 140 && p.over < 6.5);
    CHECK(p.start < 900);
    CHECK(p.rate > 7500);
  }
  for (const bool udp : {false, true}) {
    for (const int limit : {13179, 32947}) {
      const auto d = dip_runs(udp, limit);
      std::printf("  %s, 16 Mbps with short dips, limit %d: avg %.0f, %.2f hitches a minute, queue p95 %.0f ms\n", udp ? "udp" : "tcp", limit, d.rate, d.hitches, d.p95);
      // 改之前：1.65、1.73、1.79、2.00 次
      CHECK(d.hitches < (udp ? 1.75 : 0.95) && d.rate > 7300);
    }
  }
  if (argc < 2) {
    link_t l;
    l.limit = 32947;
    l.one_way = 22;
    l.frame_ms = 33;
    l.buffer_ms = 1500;
    l.capacity = [](uint64_t) {
      return 30000.0;
    };
    // 線路很好：從桌面進遊戲不可以糊太久；玩過之後回桌面再玩，一開始就是清楚的
    l.demand = [](uint64_t t) {
      return t < 120000 ? 3000.0 : 1e9;
    };
    const auto first = run(l, true, 180);
    l.demand = [](uint64_t t) {
      return t > 60000 && t < 120000 ? 3000.0 : 1e9;
    };
    const auto again = run(l, true, 180);
    std::printf("  30 Mbps, a game after the desktop: 20 / 25 Mbps after %.1f / %.1f s, queue %lld ms; the second time after %.1f / %.1f s\n", first.first_reach(120000, 20000), first.first_reach(120000, 25000), static_cast<long long>(first.queue_in(120000, 160000)), again.first_reach(120000, 20000), again.first_reach(120000, 25000));
    CHECK(first.first_reach(120000, 20000) < 15 && first.first_reach(120000, 25000) < 20);
    CHECK(first.queue_in(120000, 160000) < 200);
    CHECK(again.first_reach(120000, 20000) < 3 && again.first_reach(120000, 25000) < 6);
    if (argc > 1) {  // 調參數時只看這一項
      return 0;
    }
  }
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
  // 路徑的固定延遲變長、頻寬沒變：不可以當成塞車一路降到底
  for (const bool udp : {true, false}) {
    for (const int step : {40, 50, 100, 200, 300}) {
      link_t moved;
      moved.extra = [step](uint64_t t) {
        return t < 60000 ? 0.0 : step;
      };
      const auto m = run(moved, udp, 240);
      const double back = m.seconds_to(60000, 4650);
      std::printf("  %s path +%d ms: lowest %d, back after %.1f s\n", udp ? "udp" : "tcp", step, m.lowest_in(60000, 240000), back);
      CHECK(m.lowest_in(60000, 240000) > 2100 && back < 8);
    }
    // 換基地台：斷 600 毫秒、之後多 60 毫秒，每 40 秒一次（來回換，所以有變長也有變短）
    link_t cell;
    cell.extra = [](uint64_t t) {
      return t / 40000 % 2 ? 60.0 : 0.0;
    };
    cell.resume = [](double t) {
      const double phase = std::fmod(t, 40000);
      return t > 40000 && phase < 600 ? t - phase + 600 : t;
    };
    // UDP 斷的那 600 毫秒真的掉了一批封包，降一次是對的；重點是有恢復、不會越降越低
    const auto c = show(udp ? "udp cell change every 40 s" : "tcp cell change every 40 s", run(cell, udp, 600));
    CHECK(c.average > (udp ? 3500 : 4600));
    // 變長的同時頻寬也變窄：是真的塞住，要照樣降下來，而且不可以跳回原來的碼率
    link_t worse;
    worse.extra = [](uint64_t t) {
      return t < 60000 ? 0.0 : 80.0;
    };
    worse.capacity = [](uint64_t t) {
      return t < 60000 ? 20000.0 : 3000.0;
    };
    const auto w = show(udp ? "udp +80 ms and 3 Mbps" : "tcp +80 ms and 3 Mbps", run(worse, udp, 180, 68000));
    CHECK(w.lowest_in(60000, 180000) > 1300 && w.last < 3100 && w.queue_in(66000, 180000) < 250);
  }
  // 抖動：基準是最好的那一筆，抖動大時每一筆看起來都比它晚，不可以當成塞車
  for (const bool udp : {true, false}) {
    for (const double ms : {10.0, 20.0, 30.0}) {
      link_t noisy;
      noisy.jitter = [ms](std::mt19937 &g) {
        return std::max(std::normal_distribution<double> {3 * ms, ms}(g), 0.0);
      };
      char name[64];
      std::snprintf(name, sizeof(name), "%s jitter, normal %.0f ms", udp ? "udp" : "tcp", ms);
      CHECK(show(name, run(noisy, udp, 600)).average > 4600);
      noisy.jitter = [ms](std::mt19937 &g) {
        return std::exponential_distribution<double> {1 / (2 * ms)}(g);
      };
      std::snprintf(name, sizeof(name), "%s jitter, exponential %.0f ms", udp ? "udp" : "tcp", 2 * ms);
      CHECK(show(name, run(noisy, udp, 600)).average > (ms < 30 ? 4400 : 3500));
    }
    // 抖動大又真的不夠寬：還是要收得下來
    link_t both;
    both.jitter = [](std::mt19937 &g) {
      return std::exponential_distribution<double> {1 / 30.0}(g);
    };
    both.capacity = [](uint64_t) {
      return 3000.0;
    };
    const auto b = show(udp ? "udp 3 Mbps with jitter" : "tcp 3 Mbps with jitter", run(both, udp, 600));
    CHECK(b.average > 2200 && b.average < 3050 && b.queue_average < 40 && b.queue_p95 < 150);
  }
  // 頻寬慢慢變窄：固定延遲沒變，不可以把排隊當成新的基準
  for (const bool udp : {true, false}) {
    link_t fading;
    fading.capacity = [](uint64_t t) {
      return t < 40000 ? 6000.0 : std::max(6000.0 - static_cast<double>(t - 40000) * 0.05, 1500.0);
    };
    const auto f = show(udp ? "udp 6 -> 1.5 Mbps over 90 s" : "tcp 6 -> 1.5 Mbps over 90 s", run(fading, udp, 240));
    CHECK(f.queue_average < 40 && f.queue_p95 < 160 && f.last < 1600 && f.last > 1000);
  }
  // 一下子塞死：幾秒內降下來
  for (const bool udp : {true, false}) {
    link_t jam;
    jam.capacity = [](uint64_t t) {
      return t < 60000 ? 20000.0 : 1200.0;
    };
    const auto j = show(udp ? "udp 20 -> 1.2 Mbps" : "tcp 20 -> 1.2 Mbps", run(jam, udp, 120, 66000));
    std::printf("    below 1.2 Mbps after %.1f s\n", [&] {
      for (size_t i = 600; i < j.rates.size(); ++i) {
        if (j.rates[i] < 1200) {
          return static_cast<double>(i - 600) / 10;
        }
      }
      return 9999.0;
    }());
    CHECK(j.queue_in(66000, 120000) < 300);
  }
  // 在下限反覆塞住之後線路完全恢復：不可以記成「這條線路只有這麼寬」
  for (const bool udp : {true, false}) {
    link_t floor;
    floor.capacity = [](uint64_t t) {
      return t > 40000 && t < 120000 ? (t / 5000 % 2 ? 500.0 : 1200.0) : 20000.0;
    };
    const auto f = run(floor, udp, 600);
    const double back = f.first_reach(120000, 3000);
    std::printf("  %s stuck at the floor for 80 s: 3 Mbps again after %.1f s, 4.5 Mbps after %.1f s\n", udp ? "udp" : "tcp", back, f.first_reach(120000, 4500));
    CHECK(back < 75);
  }
  // 入口塞過幾次之後才接通直連：入口的寬度不是直連的
  for (const uint64_t at : {60000u, 240000u}) {
    link_t change;
    change.limit = 6000;
    change.direct_at = at;
    change.direct_limit = 12000;
    change.capacity = [at](uint64_t t) {
      return t < at ? 4000.0 : 40000.0;
    };
    const auto c = run(change, false, at / 1000 + 300);
    const double up = c.first_reach(at, 8000);
    std::printf("  direct after %u s at the entry: 8 Mbps after %.1f s\n", static_cast<unsigned>(at / 1000), up);
    CHECK(up < 40);
  }
  // 記得上次的線路能力：線路沒變就很快回到那裡；換了比較差的網路，開場不可以比不知道時塞得更久
  for (const bool udp : {true, false}) {
    link_t known;
    known.limit = 12000;
    known.from = 12000;
    const auto k = run(known, udp, 60);
    link_t other = known;
    other.capacity = [](uint64_t) {
      return 2000.0;
    };
    const auto o = run(other, udp, 60);
    other.from = 0;
    const auto n = run(other, udp, 60);
    std::printf("  %s remembered 12 Mbps: 10 Mbps after %.1f s; on a 2 Mbps line the queue is %lld ms at most, %lld ms without memory\n", udp ? "udp" : "tcp", k.first_reach(0, 10000), static_cast<long long>(o.queue_in(0, 60000)), static_cast<long long>(n.queue_in(0, 60000)));
    CHECK(k.first_reach(0, 10000) < 6 && o.queue_in(0, 60000) <= n.queue_in(0, 60000) + 20);
  }
  // §REVIEW-1224 P10-6：接上直連時記得上次的能力。區網的來回比一格還短，也要走得動；換了比較差的網路不可以塞得更久
  for (const uint64_t one_way : {1u, 4u, 20u, 40u}) {
    link_t known;
    known.limit = known.from = 12442;
    known.direct_at = 3000;
    known.direct_limit = known.direct_from = 31104;
    known.one_way = one_way;
    known.capacity = [](uint64_t) {
      return 300000.0;
    };
    const auto k = run(known, false, 90);
    known.direct_from = 0;
    const auto n = run(known, false, 90);
    known.direct_from = known.direct_limit;
    known.capacity = [](uint64_t) {
      return 14000.0;
    };
    const auto narrow = run(known, false, 90);
    known.direct_from = 0;
    const auto unknown = run(known, false, 90);
    std::printf("  one way %2u ms, direct remembered: 25 Mbps after %.1f s, %.1f s without memory; on a 14 Mbps line the queue is %lld ms once and %lld ms later, without memory %lld and %lld ms\n", static_cast<unsigned>(one_way), k.first_reach(3000, 25000), n.first_reach(3000, 25000), static_cast<long long>(narrow.queue_in(3000, 15000)), static_cast<long long>(narrow.queue_in(15000, 90000)), static_cast<long long>(unknown.queue_in(3000, 15000)), static_cast<long long>(unknown.queue_in(15000, 90000)));
    CHECK(k.first_reach(3000, 25000) < 10);
    // 記錯了最多就是一步的份量塞一次（每步 30%，一兩秒才看得出來），記憶跟著作廢，之後不會再犯
    CHECK(narrow.queue_in(3000, 15000) < 600);
    CHECK(narrow.queue_in(15000, 90000) <= unknown.queue_in(15000, 90000) + 60);
  }
  // §REVIEW-1224 P10-2：畫面 5 分鐘不動之後一有動作：碼率不可以是憑空爬上去的
  for (const bool udp : {true, false}) {
    for (const uint64_t one_way : {1u, 40u}) {
      link_t still;
      still.limit = 20000;
      still.one_way = one_way;
      still.capacity = [](uint64_t) {
        return 14000.0;
      };
      still.moving = [](uint64_t t) {
        return t < 3000 || t >= 300000;
      };
      const auto s = run(still, udp, 330);
      std::printf("  %s, one way %2u ms, still for 5 minutes: %d -> %d kbps, queue %lld ms when it moves again\n", udp ? "udp" : "tcp", static_cast<unsigned>(one_way), s.rates[40], s.rates[2990], static_cast<long long>(s.queue_in(300000, 305000)));
      CHECK(s.rates[2990] <= s.rates[40] && s.queue_in(300000, 305000) < 100);
    }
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
  // 車上的行動網路（2026-12-23 實車紀錄的樣子）：封包分批到、進出弱訊號時頻寬掉到 2～3 Mbps 而且緩衝很淺（塞住就掉），
  // 換基地台那一兩秒掉六成，出來之後又有 30 Mbps 以上
  for (const uint64_t batch : {50u, 100u, 180u}) {
    link_t road;
    road.limit = road.from = 32947;
    road.batch_ms = batch;
    road.buffer_ms = 120;
    road.capacity = [](uint64_t t) {
      return t >= 60000 && t < 180000 ? 2500.0 + 500.0 * std::sin(static_cast<double>(t) / 9000) : 40000.0;
    };
    road.loss_at = [](uint64_t t) {
      return (t >= 58500 && t < 60000) || (t >= 180000 && t < 181000) ? 0.6 : (t >= 60000 && t < 180000 && t / 500 % 30 == 0) ? 0.3 : 0.0;
    };
    const auto c = run(road, true, 420);
    double low = 0;
    for (size_t i = 700; i < 1800; ++i) {
      low += c.rates[i] / 1100.0;
    }
    std::printf("  car, batches of %3u ms: before %d, in the weak spot avg %.0f low %d queue %lld ms; 10 / 20 / 30 Mbps again after %.1f / %.1f / %.1f s\n", static_cast<unsigned>(batch), c.rates[580], low, c.lowest_in(70000, 180000), static_cast<long long>(c.queue_in(70000, 180000)), c.first_reach(181000, 10000), c.first_reach(181000, 20000), c.first_reach(181000, 30000));
    // 以前弱訊號時反覆塞在同一個地方，會記成「這條線路只有這麼寬」，好了之後最久停在那裡四分鐘
    CHECK(low > 1700 && low < 2600 && c.queue_in(70000, 180000) < 150);
    CHECK(c.first_reach(181000, 10000) < 75 && c.first_reach(181000, 30000) < 100);
    // 偶爾掉一批、頻寬沒變：照降，但很快回來。以前每次都要從頭慢慢爬，掉得密一點就一路降到底
    link_t hop = road;
    hop.capacity = [](uint64_t) {
      return 40000.0;
    };
    hop.loss_at = [](uint64_t t) {
      return t % 45000 > 43500 ? 0.6 : 0.0;
    };
    CHECK(show("  600 per mille for 1.5 s every 45 s", run(hop, true, 600)).average > 28000);
    hop.loss_at = [](uint64_t t) {
      return t % 15000 > 14500 ? 0.4 : 0.0;
    };
    CHECK(show("  400 per mille for 0.5 s every 15 s", run(hop, true, 600)).average > 26000);
    hop.loss_at = {};
    CHECK(show("  no loss", run(hop, true, 300)).average > 29000);
    // 緩衝淺到看不出排隊，送多了就直接掉：掉包跟碼率有關，不可以一直走回去再掉一次
    for (const double buffer : {20.0, 40.0}) {
      link_t shallow = road;
      shallow.limit = shallow.from = 13000;
      shallow.loss_at = {};
      shallow.buffer_ms = buffer;
      shallow.capacity = [](uint64_t) {
        return 6000.0;
      };
      const auto s = show(buffer < 30 ? "  6 Mbps, drops above 20 ms of queue" : "  6 Mbps, drops above 40 ms of queue", run(shallow, true, 600));
      std::printf("    %.1f%% of the packets lost\n", s.lost_part * 100);
      CHECK(s.average > 2400 && s.average < 6200 && s.lost_part < 0.02);
    }
  }
  // 一直就這麼寬的線路、上限高很多（直連常是這樣）：不可以每十幾秒就試一次，每次都多排一兩秒的隊
  for (const bool udp : {true, false}) {
    for (const double wide : {3000.0, 5000.0, 8000.0, 12000.0}) {
      link_t narrow {.limit = 50000, .one_way = 30};
      narrow.capacity = [wide](uint64_t) {
        return wide;
      };
      const auto n = run(narrow, udp, 1200);
      std::printf("  %s steady %.0f Mbps, limit 50: avg %.0f queue avg %.1f p95 %lld ms\n", udp ? "udp" : "tcp", wide / 1000, n.average, n.queue_average, static_cast<long long>(n.queue_p95));
      CHECK(n.average > wide * 0.9 && n.queue_p95 < 35);
    }
  }
  // 碼率撐不起張數時每兩張送一張：弱訊號那段每一張分到的位元要變兩倍，碼率規則照樣收得住；來回換要很少
  for (const bool udp : {true, false}) {
    link_t road;
    road.limit = road.from = 32947;
    road.batch_ms = 100;
    road.capacity = [](uint64_t t) {
      return t >= 60000 && t < 180000 ? 2500.0 + 500.0 * std::sin(static_cast<double>(t) / 9000) : 40000.0;
    };
    const auto kbit = [](const result_t &r) {  // 弱訊號時一張分到多少
      double sum = 0;
      for (size_t i = 700; i < 1800; ++i) {
        sum += static_cast<double>(r.rates[i]) / r.fps[i] / 1100;
      }
      return sum;
    };
    const auto before = run(road, udp, 420);
    road.lower_frames = true;
    const auto after = run(road, udp, 420);
    std::printf("  %s weak spot: %.0f -> %.0f kbit a picture, queue %lld -> %lld ms;", udp ? "udp" : "tcp", kbit(before), kbit(after), static_cast<long long>(before.queue_in(70000, 180000)), static_cast<long long>(after.queue_in(70000, 180000)));
    for (const auto t : after.switches) {
      std::printf(" %d fps after %.1f s", after.fps[t / 100 + 1], static_cast<double>(t - (t < 180000 ? 60000 : 180000)) / 1000);
    }
    std::printf("\n");
    CHECK(kbit(after) > 1.8 * kbit(before) && after.queue_in(70000, 180000) < before.queue_in(70000, 180000) + 60);
    CHECK(after.switches.size() == 2 && after.switches[0] < 75000 && after.switches[1] > 180000 && after.switches[1] < 240000);
    // 換基地台、停頓、開場從一半的碼率走上去：都不是撐不起
    link_t hop = road;
    hop.capacity = [](uint64_t) {
      return 40000.0;
    };
    hop.loss_at = [](uint64_t t) {
      return t % 45000 > 43500 ? 0.6 : 0.0;
    };
    hop.stall_every = 20000;
    hop.stall_ms = 800;
    CHECK(run(hop, udp, 600).switches.empty());
    for (const int limit : {4000, 5000, 8000, 30000}) {
      CHECK(run({.limit = limit, .lower_frames = true}, udp, 300).switches.empty());
    }
    // 高更新率、大畫面：碼率從入口的起點走到撐得起要二三十秒，線路很好時不可以先被減半。上限照頁面的 autoLimit／directLimit
    for (const auto &[w, h] : {std::pair {1920, 1080}, std::pair {2560, 1440}, std::pair {3440, 1440}}) {
      for (const int full : {60, 90, 120}) {
        for (const double scale : {1.0, 1.5}) {
          link_t good {.limit = static_cast<int>(std::clamp(w * h * 0.006, 6000.0, 20000.0)), .one_way = 20, .lower_frames = true, .width = w, .height = h, .full = full, .scale = scale};
          good.capacity = [](uint64_t) {
            return 200000.0;
          };
          if (udp) {
            good.direct_at = 2500;
            good.direct_limit = 50000;
          }
          CHECK(run(good, false, 120).switches.empty());
        }
      }
    }
    // 頻寬就在門檻附近晃：不可以一直來回換
    for (const double middle : {3500.0, 4500.0, 5500.0, 6500.0}) {
      link_t edge;
      edge.limit = 20000;
      edge.lower_frames = true;
      edge.capacity = [middle](uint64_t t) {
        return middle * (1 + 0.35 * std::sin(static_cast<double>(t) / 12000));
      };
      const auto e = run(edge, udp, 900);
      const auto half = std::count(e.fps.begin(), e.fps.end(), 30);
      std::printf("  %s %.1f Mbps +-35%%: %zu changes in 15 min, %.0f%% of the time at 30 fps, avg %.0f queue p95 %lld ms\n", udp ? "udp" : "tcp", middle / 1000, e.switches.size(), 100.0 * static_cast<double>(half) / static_cast<double>(e.fps.size()), e.average, static_cast<long long>(e.queue_p95));
      CHECK(e.switches.size() < 16);
    }
  }
  return report("rate_sim");
}
