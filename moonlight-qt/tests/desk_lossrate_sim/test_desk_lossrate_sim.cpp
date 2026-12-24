/**
 * @file test_desk_lossrate_sim.cpp
 * @brief 2D 自動碼率遇到「延遲沒升的隨機掉包」與短佇列塞車的離線模擬（純邏輯、固定亂數種子）。
 *
 * 模型與 stream.cpp 的 2D 分支一致：
 *   - 每封包 packet_bytes 位元組，抵達間隔由已套用碼率決定。
 *   - 路由器佇列是有限 tail-drop 佇列，服務速率＝容量；排隊延遲＝目前佇列位元組／容量。
 *   - 隨機掉包作用在抵達佇列之後（模擬無線段掉包）；Wi-Fi 一陣一陣的掉包用週期性的壞時段模擬。
 *   - RTT＝base_rtt + 排隊延遲，100 ms 平滑一次；每 100 ms 餵給 §ABR-ADAPT 的延遲趨勢估計器。
 *   - ABR 每 500 ms 一輪；expected packets 用 stream.cpp 的 abr_expected_packets 公式。
 *   - 每幀用基準 FEC 10% 模擬（parity＝ceil(資料封包數×10%)）：缺包數不超過 parity 算救得回來，
 *     「修不回來的影格」＝缺包數超過 parity 的影格；沒有模擬補包、IDR 與自適應 FEC 的升降。
 *
 * 執行：bash build.sh && bash run.sh
 */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "../../../Sunshine/src/abr_congestion.h"
#include "../../../Sunshine/src/vr/abr_delay_trend.h"

namespace ac = abr_cong;

namespace {
  constexpr double k_frame_ms = 1000.0 / 60.0;
  constexpr int k_round_ms = 500;

  struct Scenario {
    std::string name;
    int duration_ms = 120000;
    int configured_kbps = 40000;
    int packet_bytes = 1024;
    int base_rtt_ms = 30;
    int capacity_kbps = 40000;
    int capacity_after_kbps = 0;  // 0 = 不變
    int change_at_ms = -1;
    int queue_packets = 900;
    double random_loss_pct = 0.0;
    int wifi_period_ms = 0;
    int wifi_burst_ms = 0;
    double wifi_loss_pct = 0.0;
    bool has_rtt = true;
    bool auto_adjust = true;
    bool relay = false;
    int fec_pct = 10;  // 每幀 FEC parity 百分比（config 預設 10）：缺包數不超過 ceil(data*fec%) 就算救得回來
    int seed = 1224;
  };

  struct Result {
    double avg_kbps = 0.0;
    double lost_frame_pct = 0.0;
    double react_s = -1.0;
    double settle_s = -1.0;
    int frames_lost_after_change = 0;
    int cuts = 0;
    int trials = 0;
    int reverts = 0;
    int confirms = 0;
    int restores = 0;
  };

  struct DeskAbr {
    int configured_kbps = 40000;
    int packet_bytes = 1024;
    int applied = 40000;
    int target = 40000;
    int min_kbps = 1500;
    int zero_loss_streak = 0;
    bool auto_adjust = true;
    bool has_rtt = true;
    bool relay = false;

    uint32_t rtt_last = 0;
    uint32_t rtt_min_cur = 0;
    uint32_t rtt_min_prev = 0;
    ac::steady::time_point rtt_window_start {};
    bool rtt_window_rolled = false;
    bool rtt_sampled = false;
    ac::steady::time_point rtt_sample_at {};
    int rtt_congested_rounds = 0;
    ::vr::abr::delay_trend_t trend;
    ac::congestion_t cong;
    ac::desk_loss_trial_t desk_loss;

    int cuts = 0;
    int trials = 0;
    int reverts = 0;
    int confirms = 0;
    int restores = 0;

    void init(const Scenario &sc) {
      configured_kbps = sc.configured_kbps;
      packet_bytes = sc.packet_bytes;
      applied = configured_kbps;
      target = configured_kbps;
      min_kbps = std::min(configured_kbps, std::max(1500, configured_kbps * 8 / 100));
      auto_adjust = sc.auto_adjust;
      has_rtt = sc.has_rtt;
      relay = sc.relay;
    }

    uint32_t baseline() const {
      return rtt_window_rolled ? std::min(rtt_min_cur, rtt_min_prev) : rtt_min_cur;
    }

    void sample_rtt(uint32_t rtt, ac::steady::time_point now) {
      rtt_sample_at = now;
      if (!has_rtt) {
        rtt_sampled = false;
        return;
      }
      rtt_last = rtt;
      rtt_sampled = true;
      trend.on_rtt(rtt == 0 ? 0.5 : (double) rtt, now);
      if (rtt_window_start.time_since_epoch().count() == 0) {
        rtt_window_start = now;
        rtt_min_cur = rtt;
        return;
      }
      if (now - rtt_window_start >= std::chrono::seconds(30)) {
        rtt_min_prev = rtt_min_cur;
        rtt_min_cur = rtt;
        rtt_window_start = now;
        rtt_window_rolled = true;
      } else if (rtt < rtt_min_cur) {
        rtt_min_cur = rtt;
      }
    }

    int expected_packets(int applied_kbps, long long elapsed_ms) const {
      if (applied_kbps <= 0 || elapsed_ms <= 0) return 0;
      const int pkt = std::max(packet_bytes, 500);
      const double n = (double) applied_kbps * 125.0 / (double) pkt * (double) elapsed_ms / 1000.0;
      return n >= 2.0e9 ? std::numeric_limits<int>::max() : (int) n;
    }

    void round(int lost, int sent, long long elapsed_ms, ac::steady::time_point now, bool rule_new) {
      (void) sent;
      if (!auto_adjust || relay) {
        return;
      }
      const int maxBr = configured_kbps;
      const int floor_kbps = min_kbps;
      const bool rttFresh = has_rtt && rtt_sampled && now >= rtt_sample_at && now - rtt_sample_at <= std::chrono::seconds(3);
      const uint32_t base_ms = baseline();
      const uint32_t denom = base_ms > 0 ? base_ms : 1;
      const uint32_t excess = rtt_last > base_ms ? rtt_last - base_ms : 0;

      bool rttCongested = false;
      bool rttSevereNow = false;
      if (rttFresh) {
        rttCongested = (rtt_last >= denom * 2) && (excess >= 50);
        const bool severeNow = (rtt_last >= denom * 4) && (excess >= 200);
        rttSevereNow = severeNow;
        if (severeNow) {
          ++rtt_congested_rounds;
        } else {
          rtt_congested_rounds = 0;
        }
      }
      bool deskTrendOver = false;
      bool deskTrendUnder = false;
      if (rttFresh) {
        deskTrendOver = trend.state() == ::vr::abr::trend_state_e::overuse ||
                        trend.overuse_recently(now, std::chrono::milliseconds(1500));
        if (trend.state() == ::vr::abr::trend_state_e::underuse) {
          deskTrendUnder = true;
        }
        rttCongested = rttCongested || deskTrendOver || deskTrendUnder;
      }

      ::abr_cong::cong_in_t in;
      in.sampled = rttFresh;
      if (in.sampled) {
        in.rtt_ms = rtt_last;
        in.base_ms = base_ms;
        in.jitter_ms = trend.jitter_ms();
        in.hold = rttCongested;
        in.trend_over = trend.state() == ::vr::abr::trend_state_e::overuse;
        in.severe = rttSevereNow && rtt_congested_rounds >= 2;
      }
      const auto co = cong.update(in, now);
      const auto congAction = co.action;

      const int expected = expected_packets(applied, elapsed_ms);
      bool deskLightLoss = lost > 0 && rttFresh && !deskTrendOver &&
                                 ac::desk_random_loss_light(lost, expected);
      const bool deskRandomLossClass = rttFresh && !deskTrendOver;
      const bool deskRandomContext = deskRandomLossClass && congAction == ::abr_cong::action_e::none;
      const bool heavy = ac::desk_random_loss_heavy(lost, elapsed_ms, expected);

      int new_target = target;
      ac::desk_loss_trial_t::out_t dl_out;
      if (rule_new && !relay) {
        ac::desk_loss_trial_t::in_t dl_in;
        dl_in.context = deskRandomContext;
        dl_in.heavy = heavy;
        dl_in.lost = lost;
        dl_in.expected = expected;
        dl_in.applied_kbps = applied;
        dl_in.target_kbps = target;
        dl_in.floor_kbps = floor_kbps;
        dl_in.cap_kbps = maxBr;
        dl_in.path_gen = 1;
        dl_out = desk_loss.step(dl_in, now);
        if (dl_out.started) trials++;
        if (dl_out.reverted) reverts++;
        if (dl_out.confirmed) confirms++;
        if (dl_out.action == ac::desk_loss_trial_t::action_e::ignore) {
          deskLightLoss = true;
        }
      }

      const int base = std::min(target, applied);
      const int holdTarget = base;

      if (rule_new && dl_out.action == ac::desk_loss_trial_t::action_e::restore) {
        // 試驗判定是線路自己的隨機掉包：還原降前的碼率（就算是 <1% 的輕微窗也要套用）
        new_target = dl_out.target_kbps;
        zero_loss_streak = 0;
      } else if (lost > 0 && !deskLightLoss) {
        if (deskRandomLossClass) {
          if (!rule_new) {
            new_target = !heavy ? holdTarget : base * 85 / 100;
          } else if (dl_out.action == ac::desk_loss_trial_t::action_e::cut) {
            new_target = base * 85 / 100;
          } else {
            // pass／confirm：照原規則
            new_target = !heavy ? holdTarget : base * 85 / 100;
          }
        } else {
          if (lost * 1000 > 30 * std::max<long long>(elapsed_ms, 1)) {
            new_target = base * 50 / 100;
          } else if (lost * 1000 > 10 * std::max<long long>(elapsed_ms, 1)) {
            new_target = base * 70 / 100;
          } else if (lost * 1000 > 3 * std::max<long long>(elapsed_ms, 1)) {
            new_target = base * 85 / 100;
          } else {
            new_target = holdTarget;
          }
        }
        if (congAction != ::abr_cong::action_e::none) {
          const int congTarget = base * ::abr_cong::action_pct(congAction) / 100;
          const auto merged = ::abr_cong::merge_loss_cut(new_target, congTarget, applied, floor_kbps);
          new_target = merged.target;
          if (merged.commit) {
            cong.commit_cut(congAction, applied, now, std::max(floor_kbps, new_target));
          }
        }
        zero_loss_streak = 0;
      } else if (congAction != ::abr_cong::action_e::none) {
        new_target = base * ::abr_cong::action_pct(congAction) / 100;
        cong.commit_cut(congAction, applied, now, std::max(floor_kbps, new_target));
        zero_loss_streak = 0;
      } else if (rttCongested) {
        zero_loss_streak = 0;
        new_target = holdTarget;
      } else if (rule_new && desk_loss.observing()) {
        // 觀察期間不做一般回升（零掉包累積也不算），與 stream.cpp 相同
        zero_loss_streak = 0;
      } else {
        ++zero_loss_streak;
        const bool deskClean = rttFresh && rtt_last <= base_ms + 20;
        const int rampCap = deskClean ? cong.ramp_cap_kbps(now) : 0;
        const bool fastRamp = deskClean && (rampCap <= 0 || new_target < rampCap);
        const int rampRounds = fastRamp ? 3 : 5;
        if (zero_loss_streak >= rampRounds) {
          int step = fastRamp ? std::max(maxBr * 5 / 100, new_target * 15 / 100) : maxBr * 5 / 100;
          if (fastRamp && rampCap > 0 && new_target + step >= rampCap) {
            step = rampCap - new_target;
          }
          new_target += step;
          zero_loss_streak = 0;
        }
      }

      new_target = std::max(floor_kbps, std::min(new_target, maxBr));
      const bool applyWanted = std::abs(new_target - applied) > applied / 10 ||
                               (new_target > applied && new_target >= maxBr);
      target = new_target;
      if (applyWanted) {
        if (target < applied) {
          ++cuts;
        } else if (target > applied) {
          ++restores;
        }
        applied = target;
      }
    }
  };

  struct Net {
    std::deque<double> pkts;  // 未送出的封包大小（bytes），只記大小
    double queue_bytes = 0.0;
    double last_t = 0.0;

    void drain(double t, double cap_kbps) {
      if (t <= last_t) return;
      const double dt_s = (t - last_t) / 1000.0;
      const double served = std::min(queue_bytes, cap_kbps * 125.0 * dt_s);
      queue_bytes -= served;
      if (queue_bytes < 1e-9) queue_bytes = 0.0;
      last_t = t;
    }
    double delay_ms(double cap_kbps) const {
      if (cap_kbps <= 0) return 0.0;
      const double bytes_per_s = cap_kbps * 125.0;
      return queue_bytes / bytes_per_s * 1000.0;
    }
  };

  Result run(const Scenario &sc, bool rule_new, bool verbose = false) {
    Result res;
    std::mt19937_64 rng((uint64_t) sc.seed);
    std::uniform_real_distribution<double> uni(0.0, 1.0);

    DeskAbr abr;
    abr.init(sc);
    Net net;
    // 初始的模擬時間原點：用 ac::steady::time_point{} + 1h，避免很小的時間起點
    const auto tp0 = ac::steady::time_point {} + std::chrono::hours(1);
    auto at = [&](double t_ms) { return tp0 + std::chrono::microseconds((int64_t) std::llround(t_ms * 1000.0)); };

    int current_capacity = sc.capacity_kbps;
    const int queue_cap_bytes = sc.queue_packets * sc.packet_bytes;
    double next_packet_t = 0.0;
    double next_sample_t = 100.0;
    double next_round_t = k_round_ms;
    double next_change_t = sc.change_at_ms >= 0 ? (double) sc.change_at_ms : 1e18;
    int window_lost = 0;
    int window_sent = 0;
    const int total_frames = (int) std::floor(sc.duration_ms / k_frame_ms);
    bool changed = false;
    double applied_integral = 0.0;  // kbps * ms
    double rtt_smooth = sc.base_rtt_ms;
    double first_cut_after_change = -1.0;
    double settled_after_change = -1.0;
    bool saw_cut_after_change = false;
    std::vector<int> frame_packets((size_t) total_frames + 2, 0);
    std::vector<int> frame_lost_pkts((size_t) total_frames + 2, 0);

    double t = 0.0;
    while (t < sc.duration_ms) {
      // 下一個事件
      double nt = std::min({next_packet_t, next_sample_t, next_round_t, next_change_t});
      if (nt > sc.duration_ms) nt = sc.duration_ms;
      if (nt < t) nt = t;

      // 先以舊容量把佇列排到事件時刻
      net.drain(nt, current_capacity);
      // 累積碼率面積（用上一段套用的碼率）
      applied_integral += (double) abr.applied * (nt - t);

      // 處理容量改變（可能和 packet 同刻；先改容量再送包）
      if (nt >= next_change_t - 1e-9 && sc.change_at_ms >= 0 && sc.capacity_after_kbps > 0) {
        current_capacity = sc.capacity_after_kbps;
        changed = true;
        next_change_t = 1e18;
      }
      t = nt;

      // 封包事件：可能有 1 個（下一個封包剛好現在到）
      if (t >= next_packet_t - 1e-9) {
        const double arrival = t;
        const int f = std::clamp((int) std::floor(arrival / k_frame_ms), 0, total_frames + 1);
        bool lost = false;
        // 佇列滿了就丟（tail drop）；隨機掉包作用在通過佇列之後
        if (sc.queue_packets > 0 && net.queue_bytes + sc.packet_bytes > queue_cap_bytes + 1e-6) {
          lost = true;
        } else {
          net.queue_bytes += sc.packet_bytes;
        }
        double loss_prob = 0.0;
        if (sc.random_loss_pct > 0.0) loss_prob += sc.random_loss_pct / 100.0;
        if (sc.wifi_period_ms > 0 && sc.wifi_burst_ms > 0) {
          const int phase = (int) std::fmod(arrival, (double) sc.wifi_period_ms);
          if (phase < sc.wifi_burst_ms) {
            loss_prob = std::max(loss_prob, sc.wifi_loss_pct / 100.0);
          }
        }
        if (!lost && loss_prob > 0.0 && uni(rng) < loss_prob) {
          lost = true;
        }
        ++window_sent;
        ++frame_packets[(size_t) f];
        if (lost) {
          ++window_lost;
          ++frame_lost_pkts[(size_t) f];
        }
        if (sc.packet_bytes > 0 && abr.applied > 0) {
          const double interval_ms = 8.0 * (double) sc.packet_bytes / (double) abr.applied;
          next_packet_t = arrival + interval_ms;
        } else {
          next_packet_t = arrival + 1.0;
        }
      }

      // 100 ms：RTT 取樣（模擬 ENet 平滑）
      if (t >= next_sample_t - 1e-9) {
        const double raw = (double) sc.base_rtt_ms + net.delay_ms(current_capacity);
        rtt_smooth += 0.25 * (raw - rtt_smooth);
        uint32_t rtt_ms = (uint32_t) std::lround(rtt_smooth);
        abr.sample_rtt(rtt_ms, at(t));
        next_sample_t += 100.0;
      }

      // 500 ms：ABR 一輪
      if (t >= next_round_t - 1e-9) {
        const int before_applied = abr.applied;
        abr.round(window_lost, window_sent, k_round_ms, at(t), rule_new);
        if (changed && sc.change_at_ms >= 0) {
          if (abr.applied < before_applied && !saw_cut_after_change) {
            saw_cut_after_change = true;
            first_cut_after_change = t - (double) sc.change_at_ms;
          }
          if (settled_after_change < 0.0 && sc.capacity_after_kbps > 0 &&
              abr.applied <= sc.capacity_after_kbps * 11 / 10) {
            settled_after_change = t - (double) sc.change_at_ms;
          }
        }
        if (verbose) {
          std::printf("  t=%6.1f cap=%d applied=%d target=%d rtt=%u base=%u lost=%d/%d trend=%.1f state=%s\n",
                      t, current_capacity, abr.applied, abr.target, abr.rtt_last, abr.baseline(), window_lost,
                      window_sent, abr.trend.trend_ms(), ::vr::abr::trend_state_name(abr.trend.state()));
        }
        window_lost = 0;
        window_sent = 0;
        next_round_t += k_round_ms;
      }
      if (t >= sc.duration_ms - 1e-9) break;
    }
    int unfixable_frames = 0;
    int unfixable_after_change = 0;
    for (int f = 0; f < total_frames; ++f) {
      const int data = frame_packets[(size_t) f];
      const int parity = (data * sc.fec_pct + 99) / 100;
      const bool unfixable = frame_lost_pkts[(size_t) f] > parity;
      if (unfixable) {
        ++unfixable_frames;
        if (sc.change_at_ms >= 0 && (f * k_frame_ms) >= (double) sc.change_at_ms) {
          ++unfixable_after_change;
        }
      }
    }
    res.avg_kbps = applied_integral / (double) sc.duration_ms;
    res.lost_frame_pct = total_frames > 0 ? 100.0 * (double) unfixable_frames / (double) total_frames : 0.0;
    res.react_s = first_cut_after_change >= 0.0 ? first_cut_after_change / 1000.0 : -1.0;
    res.settle_s = settled_after_change >= 0.0 ? settled_after_change / 1000.0 : -1.0;
    res.frames_lost_after_change = unfixable_after_change;
    res.cuts = abr.cuts;
    res.trials = abr.trials;
    res.reverts = abr.reverts;
    res.confirms = abr.confirms;
    res.restores = abr.restores;
    return res;
  }

  std::vector<Scenario> scenarios() {
    std::vector<Scenario> v;
    auto add_loss = [&](const char *name, double pct) {
      Scenario s;
      s.name = name;
      s.random_loss_pct = pct;
      s.duration_ms = 120000;
      v.push_back(s);
    };
    add_loss("random-0.7%", 0.7);
    add_loss("random-1%", 1.0);
    add_loss("random-2%", 2.0);
    add_loss("random-3%", 3.0);
    add_loss("random-5%", 5.0);

    {
      Scenario s;
      s.name = "periodic-burst-8s";
      s.wifi_period_ms = 8000;
      s.wifi_burst_ms = 2000;
      s.wifi_loss_pct = 4.0;
      s.duration_ms = 300000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "capacity-60-shortq";
      s.capacity_kbps = 40000;
      s.capacity_after_kbps = 24000;
      s.change_at_ms = 30000;
      s.queue_packets = 4;
      s.duration_ms = 90000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "capacity-30-shortq";
      s.capacity_kbps = 40000;
      s.capacity_after_kbps = 12000;
      s.change_at_ms = 30000;
      s.queue_packets = 4;
      s.duration_ms = 90000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "capacity-half-longq";
      s.capacity_kbps = 40000;
      s.capacity_after_kbps = 20000;
      s.change_at_ms = 30000;
      s.queue_packets = 900;  // 約 0.9 MiB：40 Mbps 時最長約 184 ms、20 Mbps 時約 368 ms
      s.duration_ms = 90000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "capacity-half-shortq";
      s.capacity_kbps = 40000;
      s.capacity_after_kbps = 20000;
      s.change_at_ms = 30000;
      s.queue_packets = 4;  // 幾乎沒有排隊延遲，塞住只有掉包
      s.duration_ms = 90000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "wifi-burst";
      s.wifi_period_ms = 10000;
      s.wifi_burst_ms = 300;
      s.wifi_loss_pct = 60.0;
      s.duration_ms = 120000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "random-1%+half-longq";
      s.random_loss_pct = 1.0;
      s.capacity_kbps = 40000;
      s.capacity_after_kbps = 20000;
      s.change_at_ms = 30000;
      s.queue_packets = 900;
      s.duration_ms = 90000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "random-1%+half-shortq";
      s.random_loss_pct = 1.0;
      s.capacity_kbps = 40000;
      s.capacity_after_kbps = 20000;
      s.change_at_ms = 30000;
      s.queue_packets = 4;
      s.duration_ms = 90000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "random-0.7%+half-shortq";
      s.random_loss_pct = 0.7;
      s.capacity_kbps = 40000;
      s.capacity_after_kbps = 20000;
      s.change_at_ms = 30000;
      s.queue_packets = 4;
      s.duration_ms = 90000;
      v.push_back(s);
    }
    {
      Scenario s;
      s.name = "capacity-quarter-shortq";
      s.capacity_kbps = 40000;
      s.capacity_after_kbps = 10000;
      s.change_at_ms = 30000;
      s.queue_packets = 4;
      s.duration_ms = 90000;
      v.push_back(s);
    }
    return v;
  }

  bool legacy_unchanged(const Scenario &sc, std::string_view check_name) {
    const auto old_r = run(sc, false);
    const auto new_r = run(sc, true);
    const bool same = old_r.avg_kbps == new_r.avg_kbps && old_r.lost_frame_pct == new_r.lost_frame_pct &&
                      old_r.react_s == new_r.react_s && old_r.frames_lost_after_change == new_r.frames_lost_after_change &&
                      old_r.cuts == new_r.cuts && new_r.trials == 0;
    std::printf("%-34s %s (avg=%.2f Mbps, cuts=%d, trials=%d)\n", check_name.data(), same ? "PASS" : "FAIL",
                new_r.avg_kbps / 1000.0, new_r.cuts, new_r.trials);
    return same;
  }

  bool expect_condition(const char *name, bool ok) {
    std::printf("%-34s %s\n", name, ok ? "PASS" : "FAIL");
    return ok;
  }

  bool old_confirms_congestion(int pre_lost, int pre_expected, int post_lost, int post_expected) {
    const double pre_rate = pre_expected > 0 ? (double) pre_lost / (double) pre_expected : 0.0;
    const double post_rate = post_expected > 0 ? (double) post_lost / (double) post_expected : 0.0;
    if (post_rate * 100.0 >= 15.0) return true;
    if (!(pre_rate > 0.0 && pre_expected > 0 && post_expected > 0)) return false;
    const double pooled = (double) (pre_lost + post_lost) / (double) (pre_expected + post_expected);
    const double se = std::sqrt(std::max(1e-12, pooled * (1.0 - pooled) *
                                                   (1.0 / (double) pre_expected + 1.0 / (double) post_expected)));
    if (!(se > 0.0)) return false;
    const double z = (pre_rate - post_rate) / se;
    return post_rate <= pre_rate * 0.45 && z >= 2.5;
  }

  // 純隨機掉包各 2000 次試驗：舊 0.45 倍規則與新規則（加絕對下降）的塞車誤判率對照
  bool run_false_confirmation_rates() {
    bool ok = true;
    const double rates[] = {0.5, 1.0, 2.0, 3.0};
    for (double pct : rates) {
      int old_conf = 0, new_conf = 0, trials = 0;
      std::mt19937_64 rng(0x5eed1224ull + (std::uint64_t) (pct * 1000.0));
      while (trials < 2000) {
        auto now = ac::steady::time_point {} + std::chrono::hours(1);
        int applied = 40000, target = 40000, floor = 1500, maxBr = 40000;
        ac::desk_loss_trial_t t;
        bool started = false, decided = false;
        int pre_lost = 0, pre_exp = 0, post_lost = 0, post_exp = 0;
        auto start_at = now;
        for (int r = 0; r < 60 && !decided; ++r, now += std::chrono::milliseconds(500)) {
          const int expected = (int) ((double) applied * 125.0 / 1024.0 * 0.5);
          std::binomial_distribution<int> bin(expected, pct / 100.0);
          const int lost = bin(rng);
          const bool heavy = ac::desk_random_loss_heavy(lost, 500, expected);
          ac::desk_loss_trial_t::in_t in;
          in.context = true;
          in.heavy = heavy;
          in.lost = lost;
          in.expected = expected;
          in.applied_kbps = applied;
          in.target_kbps = target;
          in.floor_kbps = floor;
          in.cap_kbps = maxBr;
          in.path_gen = 1;
          const auto out = t.step(in, now);
          if (out.started) {
            started = true;
            start_at = now;
            pre_lost = lost;
            pre_exp = expected;
          } else if (started && now - start_at >= std::chrono::milliseconds(500)) {
            post_lost += lost;
            post_exp += expected;
          }
          if (started && (out.confirmed || out.reverted)) {
            decided = true;
            ++trials;
            if (out.confirmed) ++new_conf;
            if (old_confirms_congestion(pre_lost, pre_exp, post_lost, post_exp)) ++old_conf;
          }
          int new_target = target;
          const int base = std::min(target, applied);
          if (out.action == ac::desk_loss_trial_t::action_e::restore) {
            new_target = std::max(floor, std::min(out.target_kbps, maxBr));
          } else if (out.action == ac::desk_loss_trial_t::action_e::cut) {
            new_target = base * 85 / 100;
          } else if (out.action == ac::desk_loss_trial_t::action_e::ignore) {
            new_target = base;
          } else if (lost > 0 && !ac::desk_random_loss_light(lost, expected)) {
            new_target = heavy ? base * 85 / 100 : base;
          }
          new_target = std::max(floor, std::min(new_target, maxBr));
          if (std::abs(new_target - applied) > applied / 10 || (new_target > applied && new_target >= maxBr)) {
            applied = new_target;
          }
          target = new_target;
        }
      }
      const double old_pct = 100.0 * (double) old_conf / 2000.0;
      const double new_pct = 100.0 * (double) new_conf / 2000.0;
      std::printf("false confirm p=%.1f%%: old=%.2f%% (%d/2000) new=%.2f%% (%d/2000)\n", pct, old_pct, old_conf, new_pct,
                  new_conf);
      ok &= new_pct <= old_pct + 1.5;
    }
    return ok;
  }

  // D1-3：試驗觀察期間收到零掉包也不能累積回升
  bool trial_observing_holds_ramp() {
    Scenario sc;
    DeskAbr abr;
    abr.init(sc);
    auto now = ac::steady::time_point {} + std::chrono::hours(1);
    abr.sample_rtt(30, now);
    abr.round(45, 4500, 500, now, true);
    bool ok = abr.desk_loss.observing() && abr.applied == 34000 && abr.target == 34000;
    for (int i = 1; i <= 5; ++i) {
      now += std::chrono::milliseconds(500);
      abr.sample_rtt(30, now);
      abr.round(0, 4500, 500, now, true);
      ok = ok && abr.desk_loss.observing() && abr.applied == 34000 && abr.zero_loss_streak == 0;
    }
    return ok;
  }
  bool run_legacy_and_context_tests() {
    bool ok = true;
    {
      Scenario s;
      s.name = "old-client-no-rtt";
      s.random_loss_pct = 1.0;
      s.has_rtt = false;
      ok &= legacy_unchanged(s, "old client (no RTT) unchanged");
      // 沒有 RTT 樣本 -> desk_loss_context 一定 false
      ac::desk_loss_context_t c;
      c.auto_adjust = true;
      c.rtt_fresh = false;
      c.no_server_drops = true;
      ok &= expect_condition("context: no RTT never eligible", !ac::desk_loss_context(c));
    }
    {
      Scenario s;
      s.name = "browser-auto-off";
      s.random_loss_pct = 1.0;
      s.auto_adjust = false;
      const auto new_r = run(s, true);
      ok &= legacy_unchanged(s, "browser (auto off) unchanged");
      ok &= expect_condition("browser: bitrate stays at requested", new_r.cuts == 0 && std::abs(new_r.avg_kbps - 40000.0) < 1.0);
      ac::desk_loss_context_t c;
      c.auto_adjust = false;
      c.rtt_fresh = true;
      c.no_server_drops = true;
      ok &= expect_condition("context: auto_adjust=false rejected", !ac::desk_loss_context(c));
    }
    {
      Scenario s;
      s.name = "relay-tcp";
      s.random_loss_pct = 1.0;
      s.relay = true;
      const auto new_r = run(s, true);
      ok &= legacy_unchanged(s, "relay (TCP/no loss) unchanged");
      ok &= expect_condition("relay: bitrate stays at requested", new_r.cuts == 0 && std::abs(new_r.avg_kbps - 40000.0) < 1.0);
      ac::desk_loss_context_t c;
      c.auto_adjust = true;
      c.relay = true;
      c.rtt_fresh = true;
      c.no_server_drops = true;
      ok &= expect_condition("context: relay rejected", !ac::desk_loss_context(c));
    }
    {
      ac::desk_loss_context_t c;
      c.is_vr = true;
      c.auto_adjust = true;
      c.rtt_fresh = true;
      c.no_server_drops = true;
      ok &= expect_condition("context: VR rejected", !ac::desk_loss_context(c));
      c.is_vr = false;
      ok &= expect_condition("context: 2D clean accepted", ac::desk_loss_context(c));
      c.trend_over = true;
      ok &= expect_condition("context: trend over rejected", !ac::desk_loss_context(c));
      c.trend_over = false;
      c.delay_cut = true;
      ok &= expect_condition("context: delay cut rejected", !ac::desk_loss_context(c));
    }
    // 模擬的主要結論（固定種子的門檻）
    {
      Scenario s;
      s.name = "random-1%";
      s.random_loss_pct = 1.0;
      const auto old_r = run(s, false);
      const auto new_r = run(s, true);
      ok &= expect_condition("random 1%: old collapses", old_r.avg_kbps < 20000.0);
      ok &= expect_condition("random 1%: new keeps bitrate", new_r.avg_kbps > 38000.0 && new_r.reverts >= 1 && new_r.confirms == 0);
      ok &= expect_condition("random 1%: new average >= 39.7 Mbps", new_r.avg_kbps >= 39700.0);
      s.name = "capacity-half-shortq";
      s.random_loss_pct = 0.0;
      s.capacity_after_kbps = 20000;
      s.change_at_ms = 30000;
      s.queue_packets = 4;
      s.duration_ms = 90000;
      const auto old_s = run(s, false);
      const auto new_s = run(s, true);
      ok &= expect_condition("short queue: new reaction not worse", new_s.react_s >= 0.0 && new_s.react_s <= old_s.react_s + 1e-9);
      ok &= expect_condition("short queue: new frame loss not worse", new_s.frames_lost_after_change <= old_s.frames_lost_after_change);
      ok &= expect_condition("short queue: confirmed as congestion", new_s.confirms >= 1 && new_s.avg_kbps >= old_s.avg_kbps - 1e-6);
    }
    // 真的塞車（瓶頸降到 60%、30%）：第一次降碼與降到位時間都不能變慢
    {
      const struct { const char *name; int after; } caps[] = {{"60%", 24000}, {"30%", 12000}};
      for (const auto &c : caps) {
        Scenario s;
        s.name = c.name;
        s.capacity_kbps = 40000;
        s.capacity_after_kbps = c.after;
        s.change_at_ms = 30000;
        s.queue_packets = 4;
        s.duration_ms = 90000;
        const auto old_s = run(s, false);
        const auto new_s = run(s, true);
        const bool slower = new_s.react_s < 0.0 || new_s.settle_s < 0.0 ||
                            new_s.react_s > old_s.react_s + 1e-9 || new_s.settle_s > old_s.settle_s + 1e-9;
        ok &= expect_condition(c.after == 24000 ? "capacity 60%: cut/settle not slower" : "capacity 30%: cut/settle not slower",
                               !slower);
        if (!slower) {
          std::printf("  %s: old react=%.2fs settle=%.2fs, new react=%.2fs settle=%.2fs\n", c.name, old_s.react_s,
                      old_s.settle_s, new_s.react_s, new_s.settle_s);
        }
      }
    }
    // D1-3：觀察期間零掉包不累積回升
    ok &= expect_condition("D1-3 trial observing holds ramp", trial_observing_holds_ramp());
    // D1-5：週期 burst（每 8 秒 2 秒 4%）5 分鐘內試驗不超過 2 次
    {
      Scenario s;
      s.name = "periodic-burst-8s";
      s.wifi_period_ms = 8000;
      s.wifi_burst_ms = 2000;
      s.wifi_loss_pct = 4.0;
      s.duration_ms = 300000;
      const auto new_r = run(s, true);
      ok &= expect_condition("D1-5 periodic burst trials <= 2", new_r.trials <= 2);
      std::printf("  periodic burst: trials=%d reverts=%d confirms=%d avg=%.2f Mbps\n", new_r.trials, new_r.reverts,
                  new_r.confirms, new_r.avg_kbps / 1000.0);
    }
    // D1-2：純隨機 0.5／1／2／3% 各 2000 場的塞車誤判率前後對照
    ok &= run_false_confirmation_rates();
    return ok;
  }
}  // namespace

int main(int argc, char **argv) {
  bool verbose = argc > 1 && std::string_view(argv[1]) == "--verbose";
  std::string filter = argc > 2 ? argv[2] : std::string {};
  std::string which = argc > 3 ? argv[3] : std::string {};
  if (!verbose || filter.empty()) {
    std::printf("%-28s %-4s %9s %10s %9s %9s %6s %6s %7s %8s\n", "scenario", "rule", "avg_mbps", "lost_frm%",
                "react_s", "after_chg", "cuts", "trials", "reverts", "confirms");
  }
  for (const auto &sc : scenarios()) {
    if (!filter.empty() && sc.name.find(filter) == std::string::npos) continue;
    for (bool rule_new : {false, true}) {
      if (!which.empty() && which != (rule_new ? "new" : "old")) continue;
      const auto r = run(sc, rule_new, verbose);
      if (!verbose || filter.empty()) {
        std::printf("%-28s %-4s %9.2f %9.2f%% %9.2f %9d %6d %6d %7d %8d\n", sc.name.c_str(), rule_new ? "new" : "old",
                    r.avg_kbps / 1000.0, r.lost_frame_pct, r.react_s, r.frames_lost_after_change, r.cuts,
                    r.trials, r.reverts, r.confirms);
      }
    }
  }
  if (verbose && !filter.empty()) {
    return 0;
  }
  std::puts("");
  const bool ok = run_legacy_and_context_tests();
  std::puts(ok ? "ALL CHECKS PASS" : "SOME CHECKS FAILED");
  return ok ? 0 : 1;
}
