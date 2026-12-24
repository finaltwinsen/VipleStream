/**
 * @file test_burst_sim.cpp
 * @brief 大變動（每 5 秒 1 秒、單張 5～10 倍大）的離線模型：閘道端直接用正式的 rate_control（送出節拍、
 *        閘門、降階、碼率規則），線路逐封包模擬（容量、排隊、隨機掉包、NACK 重送緩衝）。
 *        每個情境輸出每一張的結果給 test_burst_page.mjs 接上正式的網頁模組（解碼佇列、畫面排程、丟張、降階）。
 *
 * 用法：test_burst_sim [輸出資料夾]
 */
#include "check.h"
#include "rate_control.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <queue>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace gw;

namespace {
  constexpr int kFps = 60;
  constexpr int kLimitKbps = 20000;
  constexpr int kWidth = 1280;
  constexpr int kHeight = 720;
  constexpr uint64_t kDurationUs = 65000000;
  constexpr uint64_t kSourceEndUs = 60000000;
  constexpr uint64_t kBurstStartUs = 20000000;
  constexpr uint64_t kBurstPeriodUs = 5000000;
  constexpr uint64_t kBurstLenUs = 1000000;
  constexpr uint64_t kPacerWaitUs = 1500;

  constexpr size_t kPayloadBytes = 1160;
  constexpr size_t kWireBytes = 1200;
  constexpr double kLinkBufferMs = 200;
  constexpr uint64_t kNackGapUs = 10000;  ///< 接收端發現缺包到送 NACK 的間隔
  constexpr uint64_t kNackRetryUs = 20000;
  constexpr int kMaxNackTries = 2;
  constexpr uint64_t kNackHistoryPackets = rtc_nack_history_packets;

  enum class ev_e {
    frame,
    pacer_tick,
    recv_packet,
    frame_deadline,
    nack,
    report_gen,
    report_arrive,
    pli,
    tick
  };

  struct event_t {
    uint64_t t {};
    ev_e kind {ev_e::frame};
    int a {};
    int b {};
    int c {};
    uint32_t abs_seq {};
    uint16_t seq {};
    int32_t lost {};
    bool operator>(const event_t &o) const {
      return t != o.t ? t > o.t : static_cast<int>(kind) > static_cast<int>(o.kind);
    }
  };

  struct packet_t {
    uint32_t abs {};
    int frame_idx {};
    uint16_t seq {};
    bool retry {};
    int attempt {};
  };

  struct frame_rec {
    int idx {};
    uint64_t source_us {};
    size_t bytes {};
    bool key {};
    int burst {-1};
    bool sent {};
    std::string gateway_reason {"-"};
    std::string status {"-"};
    uint64_t at_us {};
    int target_kbps {};
    int host_fps {};
    uint64_t ws_queued_us {};
    uint32_t send_stamp {};
    bool retrans {};
    bool evicted {};
    int packets {};
    int missing {};
    bool resolved {};
    bool success {};
    uint64_t resolve_us {};
    bool deadline_scheduled {};
  };

  // 真正的單張上限：依 Sunshine 的 VBV 設定換算成位元組。碼率或張數中途改變時，下一張就用新值，
  // 對應 NVENC reconfigure_bitrate 依新舊 average 比例縮 VBV、reconfigure_framerate 用新張數重算，
  // 以及 FFmpeg 改碼率／改張數時重設 rc_buffer_size。
  enum class encoder_e {
    nvenc,      ///< 原生 NVENC：vbvBufferSize = average / fps × (100 + 20) / 100（nvenc_vbv_increase 預設 20）
    ffmpeg,     ///< FFmpeg 硬體：rc_buffer_size = bitrate / fps（一張）
    ffmpeg_soft ///< FFmpeg 軟體／多 slice：rc_buffer_size = bitrate / max(1, (fps × 10) / 15)（60 fps 是 1.5 張）
  };

  inline constexpr double nvenc_vbv_pct = 20.0;  ///< Sunshine 的 nvenc_vbv_increase 預設值

  double frame_avg_bytes(int kbps, int fps) {
    if (kbps <= 0 || fps <= 0) {
      return 0.0;
    }
    return static_cast<double>(kbps) * 1000.0 / 8.0 / static_cast<double>(fps);
  }

  /// 一般 P 幀的單張上限（位元組）。關鍵幀另外由 key_frame_cap_bytes 算。
  double frame_cap_bytes(encoder_e enc, int kbps, int fps) {
    if (kbps <= 0 || fps <= 0) {
      return std::numeric_limits<double>::max();
    }
    const double avg = frame_avg_bytes(kbps, fps);
    if (enc == encoder_e::nvenc) {
      return avg * (100.0 + nvenc_vbv_pct) / 100.0;
    }
    if (enc == encoder_e::ffmpeg) {
      // video.cpp：rc_buffer_size = bitrate / max(1, config.framerate)
      return static_cast<double>(kbps) * 1000.0 / 8.0 / static_cast<double>(fps);
    }
    // video.cpp：!hardware && (slices > 1 || HEVC) 時 divisor = max(1, (fps × 10) / 15)
    const int divisor = std::max(1, (fps * 10) / 15);
    return static_cast<double>(kbps) * 1000.0 / 8.0 / static_cast<double>(divisor);
  }

  /// 關鍵幀的上限（位元組）。NVENC 的 lowDelayKeyFrameScale=1 把 I 幀位元比設成跟 P 幀一樣，
  /// 仍在同一個 VBV 內；FFmpeg 的 VBV 也把 IDR 限制在同一個 rc_buffer_size 內，所以數值同一般幀的上限，
  /// 但關鍵幀的期望大小（4 倍平均）跟大變動的一般幀分開算。
  double key_frame_cap_bytes(encoder_e enc, int kbps, int fps) {
    return frame_cap_bytes(enc, kbps, fps);
  }

  size_t frame_bytes_for(encoder_e enc, int kbps, int fps, bool key, double desired_factor) {
    const double avg = frame_avg_bytes(kbps, fps);
    const double desired = avg * desired_factor;
    const double cap = key ? key_frame_cap_bytes(enc, kbps, fps) : frame_cap_bytes(enc, kbps, fps);
    return static_cast<size_t>(std::llround(std::max(200.0, std::min(desired, cap))));
  }

  struct scenario_t {
    int line_mbps {};
    int rtt_ms {};
    int loss_permille {};
    encoder_e encoder {encoder_e::nvenc};
    bool weak {};
    bool with_audio {true};
    bool with_control {true};
  };

  class sim_t {
  public:
    explicit sim_t(scenario_t s):
        sc {s} {
      one_way_us = static_cast<uint64_t>(sc.rtt_ms) * 1000 / 2;
      ser_us = static_cast<double>(kWireBytes) * 8.0 / static_cast<double>(sc.line_mbps);
    }

    void run(const std::string &trace_path) {
      rate.start(kLimitKbps, true, 0, kLimitKbps);
      rule.start(0, kWidth, kHeight, kFps, 1.0);
      target_kbps = rate.take_update(0).value_or(kLimitKbps);
      pacer_limit.set_rate(target_kbps);
      host_fps = wanted_fps = kFps;
      gate.open();
      schedule_next_frame(0);
      push(200000, ev_e::report_gen);
      push(250000, ev_e::tick);
      while (!q.empty()) {
        event_t e = q.top();
        q.pop();
        if (e.t > kDurationUs) {
          break;
        }
        cur_us = e.t;
        switch (e.kind) {
          case ev_e::frame:
            if (e.t == next_frame_us) {
              on_frame_event();
            }
            break;
          case ev_e::pacer_tick:
            on_pacer_tick(e.t);
            break;
          case ev_e::recv_packet:
            on_recv_packet(e.a, e.b != 0, e.abs_seq);
            break;
          case ev_e::frame_deadline:
            on_deadline(e.a);
            break;
          case ev_e::nack:
            on_nack(e.a, e.c, e.abs_seq, e.seq);
            break;
          case ev_e::report_gen:
            on_report_gen();
            break;
          case ev_e::report_arrive:
            on_report_arrive(e.seq, e.lost);
            break;
          case ev_e::pli:
            ask_key(cur_us / 1000);
            break;
          case ev_e::tick:
            on_tick();
            break;
        }
      }
      write_trace(trace_path);
    }

    size_t frame_count() const {
      return frames.size();
    }

  private:
    scenario_t sc;
    std::mt19937 rng {20261224};
    std::mt19937 content_rng {77123};
    std::uniform_real_distribution<double> uni {0, 1};
    std::priority_queue<event_t, std::vector<event_t>, std::greater<event_t>> q;

    rate_controller_t rate;
    burst_limit_t pacer_limit;
    send_clock_t clock;
    loss_meter_t loss_meter;
    ws_video_gate_t gate;
    frame_rule_t rule;

    uint64_t cur_us {};

    // 閘道
    int target_kbps {};
    int host_fps {kFps};
    int wanted_fps {kFps};
    bool host_idr_next {};
    bool key_wanted {};
    bool key_asked_any {};
    uint64_t key_asked_ms {};
    uint64_t key_since_ms {};
    uint64_t next_frame_idx {};
    uint64_t next_frame_us {};
    uint64_t last_frame_us {};
    std::deque<std::pair<uint16_t, uint32_t>> rtc_frames;
    uint32_t seq_abs {};
    int64_t rtc_queue_ms {};
    uint64_t rtc_queue_at_ms {};

    // pacer
    std::deque<packet_t> pacer_q;
    size_t pacer_waiting {};
    uint64_t pacer_busy_until_us {};
    bool pacer_tick_pending {};

    // 線路
    uint64_t link_free_us {};
    uint64_t one_way_us {};
    double ser_us {};
    uint64_t highest_seq_abs {};
    uint32_t received_unique {};
    uint64_t last_report_gen_us {};

    // 接收端
    std::vector<frame_rec> frames;
    std::deque<int> sent_frames;
    size_t next_resolve {};
    bool rx_need_key {true};
    bool rx_last_ok {false};
    uint64_t rx_gate_time_us {};

    // counters
    uint64_t packets_tx {};
    uint64_t packets_lost_wire {};
    uint64_t packets_tail_drop {};
    uint64_t packets_retrans_tx {};
    uint64_t packets_retrans_lost {};
    uint64_t nack_sent {};
    uint64_t nack_evicted {};
    uint64_t nack_recovered {};
    uint64_t key_requests {};
    uint64_t host_keys {};
    uint64_t frame_rule_changes {};
    uint64_t rate_downs {};
    std::vector<std::pair<uint64_t, int32_t>> stats_log;

    void push(uint64_t t, ev_e k, int a = 0, int b = 0, int c = 0, uint32_t abs_seq = 0, uint16_t seq = 0, int32_t lost = 0) {
      event_t e;
      e.t = t;
      e.kind = k;
      e.a = a;
      e.b = b;
      e.c = c;
      e.abs_seq = abs_seq;
      e.seq = seq;
      e.lost = lost;
      q.push(e);
    }

    void apply_rate(uint64_t now_ms) {
      if (const auto kbps = rate.take_update(now_ms)) {
        target_kbps = *kbps;
        pacer_limit.set_rate(target_kbps);
      }
    }

    void ask_key(uint64_t now_ms) {
      key_wanted = true;
      if (!key_since_ms) {
        key_since_ms = now_ms;
      }
      if (key_asked_any && now_ms - key_asked_ms < 500) {
        return;
      }
      key_asked_any = true;
      key_asked_ms = now_ms;
      ++key_requests;
      host_idr_next = true;
    }

    // ---- pacer / link ----
    void send_link(const packet_t &p, uint64_t t_us) {
      if (!p.retry) {
        ++packets_tx;
      } else {
        ++packets_retrans_tx;
      }
      const uint64_t start = std::max(t_us, link_free_us);
      const double queue_ms = static_cast<double>(start - t_us) / 1000.0;
      if (queue_ms > kLinkBufferMs) {
        ++packets_tail_drop;
        const uint64_t would_end = start + static_cast<uint64_t>(ser_us + 0.5);
        if (!p.retry) {
          schedule_nack(p, would_end + static_cast<uint64_t>(sc.rtt_ms) * 1000 + kNackGapUs, 1);
        } else if (p.attempt < kMaxNackTries) {
          schedule_nack(p, would_end + static_cast<uint64_t>(sc.rtt_ms) * 1000 + kNackRetryUs, p.attempt + 1);
        }
        return;
      }
      link_free_us = start + static_cast<uint64_t>(ser_us + 0.5);
      const bool lost_here = uni(rng) < static_cast<double>(sc.loss_permille) / 1000.0;
      if (lost_here) {
        if (!p.retry) {
          ++packets_lost_wire;
          schedule_nack(p, link_free_us + static_cast<uint64_t>(sc.rtt_ms) * 1000 + kNackGapUs, 1);
        } else {
          ++packets_retrans_lost;
          if (p.attempt < kMaxNackTries) {
            schedule_nack(p, link_free_us + static_cast<uint64_t>(sc.rtt_ms) * 1000 + kNackRetryUs, p.attempt + 1);
          }
        }
        return;
      }
      const uint64_t arrive = link_free_us + one_way_us;
      push(arrive, ev_e::recv_packet, p.frame_idx, p.retry ? 1 : 0, 0, p.abs, p.seq);
    }

    void schedule_nack(const packet_t &p, uint64_t nack_arrive_sender_us, int attempt) {
      push(nack_arrive_sender_us, ev_e::nack, p.frame_idx, 0, attempt, p.abs, p.seq);
    }

    void pacer_outgoing(int frame_idx, uint64_t t_us) {
      auto &f = frames[frame_idx];
      const int n = static_cast<int>((f.bytes + kPayloadBytes - 1) / kPayloadBytes);
      f.packets = n;
      f.missing = n;
      std::vector<packet_t> pass;
      for (int i = 0; i < n; ++i) {
        packet_t p {seq_abs, frame_idx, static_cast<uint16_t>(seq_abs), false, 0};
        ++seq_abs;
        if (pacer_q.empty() && t_us >= pacer_busy_until_us && !pacer_tick_pending && pacer_limit.take(t_us, kWireBytes)) {
          pass.push_back(p);
        } else {
          pacer_waiting += kWireBytes;
          pacer_q.push_back(p);
        }
      }
      if (!pacer_q.empty()) {
        pacer_limit.on_queued(pacer_waiting);
      }
      for (auto &p : pass) {
        send_link(p, t_us);
      }
      if (!pacer_q.empty() && !pacer_tick_pending) {
        const uint64_t tick_at = std::max(t_us + kPacerWaitUs, pacer_busy_until_us);
        pacer_busy_until_us = tick_at;
        pacer_tick_pending = true;
        push(tick_at, ev_e::pacer_tick);
      }
      last_frame_us = t_us;
    }

    void on_pacer_tick(uint64_t t_us) {
      pacer_tick_pending = false;
      std::vector<packet_t> batch;
      while (!pacer_q.empty() && pacer_limit.take(t_us, kWireBytes)) {
        batch.push_back(pacer_q.front());
        pacer_q.pop_front();
        pacer_waiting -= kWireBytes;
      }
      for (const auto &p : batch) {
        send_link(p, t_us);
      }
      const uint64_t busy_until = t_us + kPacerWaitUs;
      pacer_busy_until_us = busy_until;
      if (!pacer_q.empty()) {
        pacer_tick_pending = true;
        push(busy_until, ev_e::pacer_tick);
      }
    }

    // ---- 接收端 ----
    void schedule_deadline(int frame_idx, uint64_t t_us) {
      const uint64_t wait = 100000 + static_cast<uint64_t>(sc.rtt_ms) * 1000 * 3 / 2;
      push(t_us + wait, ev_e::frame_deadline, frame_idx);
      frames[frame_idx].deadline_scheduled = true;
    }

    void resolve_frame(int frame_idx, bool success, uint64_t at) {
      auto &f = frames[frame_idx];
      if (f.resolved) {
        return;
      }
      f.resolved = true;
      f.success = success;
      f.resolve_us = at;
      advance_resolve();
    }

    void advance_resolve() {
      while (next_resolve < sent_frames.size()) {
        const int fi = sent_frames[next_resolve];
        auto &f = frames[fi];
        if (!f.resolved) {
          break;
        }
        const uint64_t at = std::max(f.resolve_us, rx_gate_time_us);
        if (!f.success) {
          f.status = f.evicted ? "incomplete_evicted" : "incomplete_lost";
          f.at_us = at;
          rx_need_key = true;
          rx_last_ok = false;
          push(at + one_way_us, ev_e::pli, fi);
        } else {
          const std::string ok_status = f.retrans ? "retrans_ok" : "ok";
          if (rx_need_key) {
            if (f.key) {
              rx_need_key = false;
              rx_last_ok = true;
              f.status = ok_status;
              f.at_us = at;
            } else {
              f.status = "wait_key";
              f.at_us = at;
            }
          } else if (rx_last_ok) {
            f.status = ok_status;
            f.at_us = at;
          } else if (f.key) {
            rx_last_ok = true;
            f.status = ok_status;
            f.at_us = at;
          } else {
            rx_need_key = true;
            f.status = "wait_key";
            f.at_us = at;
          }
        }
        rx_gate_time_us = at;
        ++next_resolve;
      }
    }

    void on_recv_packet(int frame_idx, bool retry, uint32_t abs_seq) {
      auto &f = frames[frame_idx];
      highest_seq_abs = std::max<uint64_t>(highest_seq_abs, abs_seq);
      ++received_unique;
      if (f.missing > 0) {
        if (retry) {
          f.retrans = true;
        }
        --f.missing;
        if (f.missing == 0 && !f.resolved) {
          resolve_frame(frame_idx, true, cur_us);
        }
      }
    }

    void on_deadline(int frame_idx) {
      if (frames[frame_idx].resolved) {
        return;
      }
      resolve_frame(frame_idx, false, cur_us);
    }

    void on_nack(int frame_idx, int attempt, uint32_t abs_seq, uint16_t seq) {
      ++nack_sent;
      const uint64_t last_abs = seq_abs - 1;
      if (last_abs >= abs_seq && last_abs - abs_seq >= kNackHistoryPackets) {
        ++nack_evicted;
        frames[frame_idx].evicted = true;
        return;
      }
      packet_t p {abs_seq, frame_idx, seq, true, attempt};
      send_link(p, cur_us);
    }

    // ---- 回報 / 碼率 ----
    void on_report_gen() {
      const uint64_t now = cur_us;
      const uint16_t hs = static_cast<uint16_t>(highest_seq_abs);
      const int32_t lost = static_cast<int32_t>(highest_seq_abs + 1) - static_cast<int32_t>(received_unique);
      push(now + one_way_us, ev_e::report_arrive, 0, 0, 0, 0, hs, lost);
      uint64_t next = 200;
      if (uni(rng) < 0.15) {
        next = 1000;
      }
      last_report_gen_us = now;
      push(now + next * 1000, ev_e::report_gen);
    }

    void adjust_rate(const feedback_t &fb) {
      const int before = rate.current_kbps();
      rate.on_feedback(fb);
      if (rate.current_kbps() < before) {
        ++rate_downs;
      }
      apply_rate(fb.now);
    }

    void on_report_arrive(uint16_t highest_seq, int32_t cumulative_lost) {
      const uint64_t now_ms = cur_us / 1000;
      feedback_t fb;
      fb.now = now_ms;
      fb.loss_permille = loss_meter.on_report(now_ms, highest_seq, cumulative_lost);
      const bool heavy_loss = fb.loss_permille > rate_controller_t::loss_limit_permille;
      const auto it = std::find_if(rtc_frames.rbegin(), rtc_frames.rend(), [&](const auto &f) {
        return static_cast<int16_t>(highest_seq - f.first) >= 0;
      });
      if (it == rtc_frames.rend()) {
        return;
      }
      const auto ack = clock.acknowledge(it->second, now_ms);
      if (ack.advanced || ack.drained) {
        fb.delay_ms = ack.delay_ms;
        fb.delivered_kbps = ack.delivered_kbps;
        fb.offered_kbps = ack.offered_kbps;
        fb.advanced = ack.advanced;
        fb.flowing = ack.flowing;
        fb.drained = ack.drained;
        adjust_rate(fb);
        rtc_queue_ms = rate.queue_delay_ms();
        rtc_queue_at_ms = now_ms;
      } else if (heavy_loss) {
        adjust_rate(fb);
      }
    }

    // ---- 來源 ----
    int burst_of(uint64_t t_us) const {
      if (t_us < kBurstStartUs || t_us >= kSourceEndUs) {
        return -1;
      }
      const uint64_t rel = (t_us - kBurstStartUs) % kBurstPeriodUs;
      if (rel >= kBurstLenUs) {
        return -1;
      }
      return static_cast<int>((t_us - kBurstStartUs) / kBurstPeriodUs);
    }

    double factor_for(uint64_t t_us) {
      const double u = uni(content_rng);
      if (burst_of(t_us) >= 0) {
        return 5.0 + 5.0 * u;
      }
      return 0.8 + 0.4 * u;
    }

    void schedule_next_frame(uint64_t at_us) {
      next_frame_us = at_us;
      if (at_us < kSourceEndUs) {
        push(at_us, ev_e::frame);
      }
    }

    void on_frame_event() {
      const uint64_t t_us = cur_us;
      const bool key = host_idr_next || next_frame_idx == 0;
      if (host_idr_next) {
        host_idr_next = false;
        ++host_keys;
      }
      // 關鍵幀的期望大小照原本的 4 倍平均，大變動照內容倍率；兩者都再受編碼器真正的單張上限約束。
      const size_t bytes = frame_bytes_for(sc.encoder, target_kbps, host_fps, key, key ? 4.0 : factor_for(t_us));
      frame_rec f;
      f.idx = static_cast<int>(frames.size());
      f.source_us = t_us;
      f.bytes = bytes;
      f.key = key;
      f.burst = burst_of(t_us);
      f.target_kbps = target_kbps;
      f.host_fps = host_fps;
      frames.push_back(f);
      ++next_frame_idx;

      const uint64_t now_ms = t_us / 1000;
      if (key) {
        key_wanted = false;
        key_since_ms = 0;
      }
      if (gate.dropping()) {
        rtc_queue_ms = std::max<int64_t>(rtc_queue_ms - static_cast<int64_t>(now_ms - rtc_queue_at_ms), 0);
      }
      rtc_queue_at_ms = now_ms;
      const auto verdict = gate.on_frame(now_ms, key, rtc_queue_ms);
      if (verdict.request_idr) {
        ask_key(now_ms);
      }
      const int fi = f.idx;
      if (!verdict.send) {
        frames[fi].sent = false;
        frames[fi].gateway_reason = "gate";
        frames[fi].status = "gateway_drop";
      } else {
        frames[fi].sent = true;
        pacer_outgoing(fi, t_us);
        const auto stamp = static_cast<uint32_t>(now_ms);
        clock.on_sent(stamp, now_ms, frames[fi].bytes);
        rtc_frames.emplace_back(static_cast<uint16_t>(seq_abs - 1), stamp);
        if (rtc_frames.size() > 1024) {
          rtc_frames.pop_front();
        }
        sent_frames.push_back(fi);
        schedule_deadline(fi, t_us);
      }
      const uint64_t interval = 1000000 / static_cast<uint64_t>(std::max(host_fps, 1));
      schedule_next_frame(t_us + interval);
    }

    void on_tick() {
      const uint64_t now_ms = cur_us / 1000;
      if (key_wanted) {
        ask_key(now_ms);
      }
      {
        const int32_t lost = static_cast<int32_t>(highest_seq_abs + 1) - static_cast<int32_t>(received_unique);
        stats_log.emplace_back(cur_us, lost);
      }
      const int want = rule.update(now_ms, rate.current_kbps(), rate.limit_kbps(), rate.climbing());
      if (want != wanted_fps && want > 0) {
        if (want != host_fps) {
          ++frame_rule_changes;
        }
        wanted_fps = want;
        host_fps = want;
        const uint64_t interval = 1000000 / static_cast<uint64_t>(host_fps);
        next_frame_us = std::max(last_frame_us + interval, cur_us);
        if (next_frame_us < kSourceEndUs) {
          push(next_frame_us, ev_e::frame);
        }
      }
      push(cur_us + 250000, ev_e::tick);
    }

    void write_trace(const std::string &path) const {
      std::ofstream out(path);
      out << "# idx\tsource_us\tbytes\tkey\tburst\tsent\tgate_reason\tstatus\tat_us\tretrans\tkey_requests\thost_keys\tframe_rule_changes\trate_downs\ttarget_kbps\thost_fps\n";
      for (const auto &[t, lost] : stats_log) {
        out << "# stat\t" << t << '\t' << lost << '\n';
      }
      uint64_t unresolved = 0;
      for (const auto &f : frames) {
        if (f.sent && !f.resolved) {
          ++unresolved;
        }
        out << f.idx << '\t' << f.source_us << '\t' << f.bytes << '\t' << (f.key ? 1 : 0) << '\t' << f.burst << '\t'
            << (f.sent ? 1 : 0) << '\t' << f.gateway_reason << '\t' << f.status << '\t' << f.at_us << '\t'
            << (f.retrans ? 1 : 0) << '\t' << key_requests << '\t' << host_keys << '\t' << frame_rule_changes << '\t'
            << rate_downs << '\t' << f.target_kbps << '\t' << f.host_fps << '\n';
      }
      out << "# unresolved " << unresolved << '\n';
    }
  };

  // ── WSS／WebSocket（TCP）路徑：頁面的裝置解碼佇列與降階規則在這裡被觸發 ──
  // 同一條 TCP：控制 > 聲音 > 影像的應用程式佇列、共用系統送出視窗、TCP 掉包重傳的隊頭阻塞，
  // 以及瀏覽器主執行緒每張影像多花的處理時間（弱裝置）。時間單位都是微秒。
  enum class wev_e { frame, tick, fb_gen, fb_arrive, seg_ack, msg_deliver, audio_gen, control_gen, page_idr };
  enum class wmsg_e { video, audio, control };
  enum class window_e { prod, x2, x3, x4, adaptive };

  struct wevent_t {
    uint64_t t {};
    uint64_t seq {};
    wev_e kind {wev_e::frame};
    wmsg_e msg_kind {wmsg_e::video};
    int a {};
    uint64_t b {};
    uint32_t stamp {};
    bool has_stamp {};
    bool operator>(const wevent_t &o) const {
      return t != o.t ? t > o.t : seq > o.seq;
    }
  };

  class wss_sim_t {
  public:
    explicit wss_sim_t(scenario_t s, window_e wp = window_e::prod):
        sc {s}, policy {wp} {
      one_way_us = static_cast<uint64_t>(sc.rtt_ms) * 1000 / 2;
      window_bytes = ws_video_window_bytes(0, 0);
    }

    void set_external_idr(const std::vector<uint64_t> &times_us) {
      external_idr_us = times_us;
    }

    void run(const std::string &trace_path) {
      rate.start(kLimitKbps, true, 0, kLimitKbps);
      rule.start(0, kWidth, kHeight, kFps, 1.0);
      target_kbps = rate.take_update(0).value_or(kLimitKbps);
      host_fps = wanted_fps = kFps;
      gate.open();
      for (const auto t : external_idr_us) {
        push(t, wev_e::page_idr);
      }
      schedule_next_frame(0);
      push(250000, wev_e::fb_gen);
      push(250000, wev_e::tick);
      if (sc.with_audio) {
        push(0, wev_e::audio_gen);
      }
      if (sc.with_control) {
        push(0, wev_e::control_gen);
      }
      while (!wq.empty()) {
        wevent_t e = wq.top();
        wq.pop();
        if (e.t > kDurationUs) {
          break;
        }
        cur_us = e.t;
        switch (e.kind) {
          case wev_e::frame:
            if (e.t == next_frame_us) {
              on_frame_event();
            }
            break;
          case wev_e::tick:
            on_tick();
            break;
          case wev_e::fb_gen:
            on_fb_gen();
            break;
          case wev_e::fb_arrive:
            on_fb_arrive(e.has_stamp, e.stamp);
            break;
          case wev_e::seg_ack:
            on_seg_ack(e.b);
            break;
          case wev_e::msg_deliver:
            on_msg_deliver(e.msg_kind, e.a, e.b, e.stamp);
            break;
          case wev_e::audio_gen:
            on_audio_gen();
            break;
          case wev_e::control_gen:
            on_control_gen();
            break;
          case wev_e::page_idr:
            ask_key(cur_us / 1000);
            break;
        }
      }
      write_trace(trace_path);
    }

    size_t frame_count() const {
      return frames.size();
    }

  private:
    static constexpr size_t kChunkPayload = 1400;  ///< 一個 TCP 段放得下的影像位元組
    static constexpr size_t kTcpHeaderBytes = 40;  ///< IPv4＋TCP 標頭，算進線路容量
    static constexpr size_t kAudioPayload = 496;   ///< 相容版 ADPCM 一個 10 ms 封包
    static constexpr size_t kControlPayload = 64;  ///< 控制／輸入回應（pong、rumble 等）

    scenario_t sc;
    window_e policy {window_e::prod};
    std::mt19937 content_rng {77123};
    std::mt19937 rng {20261224};
    std::uniform_real_distribution<double> uni {0, 1};
    std::priority_queue<wevent_t, std::vector<wevent_t>, std::greater<wevent_t>> wq;
    uint64_t event_seq {};

    rate_controller_t rate;
    send_clock_t clock;
    ws_video_gate_t gate;
    frame_rule_t rule;

    uint64_t cur_us {};
    int target_kbps {};
    int min_target_kbps {kLimitKbps};
    int host_fps {kFps};
    int wanted_fps {kFps};
    bool host_idr_next {};
    bool key_wanted {};
    bool key_asked_any {};
    uint64_t key_asked_ms {};
    uint64_t next_frame_idx {};
    uint64_t next_frame_us {};
    uint64_t last_frame_us {};

    uint64_t one_way_us {};
    int last_rtt {};
    int min_rtt {};
    size_t window_bytes {};

    struct out_msg_t {
      wmsg_e kind {wmsg_e::video};
      int id {};
      int frame_idx {-1};
      uint64_t bytes {};
      uint64_t queued_us {};
      uint64_t gen_us {};
      uint32_t stamp {};
    };
    struct active_t {
      bool valid {};
      out_msg_t msg;
      uint64_t remaining {};
    };

    // ws_link_t 的應用程式佇列與目前正在寫的那一筆（一次只有一筆 async_write）
    std::deque<int> video_q;
    std::deque<out_msg_t> control_q;
    std::deque<out_msg_t> audio_q;
    active_t active;
    uint64_t next_msg_id {};
    uint64_t total_accepted {};
    uint64_t total_acked {};
    uint64_t stream_prefix_arrival_us {};
    double link_free_us {};
    uint64_t main_free_us {};

    uint64_t key_requests {};
    uint64_t host_keys {};
    uint64_t rate_downs {};
    uint64_t frame_rule_changes {};
    uint64_t tcp_lost_segments {};
    uint64_t audio_sent {};
    uint64_t audio_delivered {};
    uint64_t audio_worst_us {};
    uint64_t control_sent {};
    uint64_t control_delivered {};
    uint64_t input_worst_us {};
    uint64_t has_arrived {};
    uint32_t last_arrived_stamp {};
    std::vector<uint64_t> external_idr_us;
    std::vector<frame_rec> frames;

    void push(uint64_t t, wev_e k, int a = 0, uint64_t b = 0, uint32_t stamp = 0, bool has_stamp = false, wmsg_e mk = wmsg_e::video) {
      wevent_t e;
      e.t = t;
      e.seq = ++event_seq;
      e.kind = k;
      e.msg_kind = mk;
      e.a = a;
      e.b = b;
      e.stamp = stamp;
      e.has_stamp = has_stamp;
      wq.push(e);
    }

    /// 送出視窗策略：prod＝正式規則（目前 2 倍 BDP）；其他是待比較的候選。
    size_t window_for(int kbps, int rtt_ms) const {
      if (policy == window_e::prod) {
        return ws_video_window_bytes(kbps, rtt_ms);
      }
      if (kbps <= 0 || rtt_ms <= 0) {
        return ws_video_window_unknown;
      }
      double mult = 2.0;
      if (policy == window_e::x2) {
        mult = 2.0;
      } else if (policy == window_e::x3) {
        mult = 3.0;
      } else if (policy == window_e::x4) {
        mult = 4.0;
      } else {
        // 依目前排隊時間調整：排隊短（<=20 ms）放大到 4 倍 BDP 吃大變動，排隊長（>=100 ms）收回 1 倍 BDP 讓聲音與控制先走。
        const int64_t q = rate.queue_delay_ms();
        if (q <= 20) {
          mult = 4.0;
        } else if (q >= 100) {
          mult = 1.0;
        } else {
          mult = 4.0 - 3.0 * static_cast<double>(q - 20) / 80.0;
        }
      }
      const double bdp = static_cast<double>(kbps) * static_cast<double>(rtt_ms) / 8.0;
      return static_cast<size_t>(std::clamp<double>(bdp * mult, static_cast<double>(ws_video_window_floor), static_cast<double>(ws_video_window_max)));
    }

    uint64_t weak_handle_us(int frame_idx) const {
      // 弱裝置：主執行緒每張影像多花 8～12 ms；同一個張號每次重跑一致。
      uint64_t x = static_cast<uint64_t>(frame_idx) + 0x9e3779b97f4a7c15ull;
      x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
      x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
      x ^= x >> 31;
      return 8000 + x % 4001;
    }

    void schedule_next_frame(uint64_t at_us) {
      next_frame_us = at_us;
      if (at_us < kSourceEndUs) {
        push(at_us, wev_e::frame);
      }
    }

    int burst_of(uint64_t t_us) const {
      if (t_us < kBurstStartUs || t_us >= kSourceEndUs) {
        return -1;
      }
      const uint64_t rel = (t_us - kBurstStartUs) % kBurstPeriodUs;
      if (rel >= kBurstLenUs) {
        return -1;
      }
      return static_cast<int>((t_us - kBurstStartUs) / kBurstPeriodUs);
    }

    double factor_for(uint64_t t_us) {
      const double u = uni(content_rng);
      if (burst_of(t_us) >= 0) {
        return 5.0 + 5.0 * u;
      }
      return 0.8 + 0.4 * u;
    }

    void ask_key(uint64_t now_ms) {
      key_wanted = true;
      if (key_asked_any && now_ms - key_asked_ms < 500) {
        return;
      }
      key_asked_any = true;
      key_asked_ms = now_ms;
      ++key_requests;
      host_idr_next = true;
    }

    void set_window(uint64_t now_us) {
      const size_t next = window_for(rate.current_kbps(), min_rtt);
      if (next == window_bytes) {
        return;
      }
      window_bytes = next;
      pump(now_us);
    }

    void apply_rate(uint64_t now_ms) {
      if (const auto kbps = rate.take_update(now_ms)) {
        target_kbps = *kbps;
        min_target_kbps = std::min(min_target_kbps, target_kbps);
        set_window(cur_us);
      }
    }

    void adjust_rate(const feedback_t &fb) {
      const int before = rate.current_kbps();
      rate.on_feedback(fb);
      if (rate.current_kbps() < before) {
        ++rate_downs;
      }
      apply_rate(fb.now);
    }

    int64_t video_backlog_ms(uint64_t now_us) const {
      if (active.valid && active.msg.kind == wmsg_e::video) {
        return static_cast<int64_t>((now_us - frames[active.msg.frame_idx].ws_queued_us) / 1000);
      }
      return video_q.empty() ? 0 : static_cast<int64_t>((now_us - frames[video_q.front()].ws_queued_us) / 1000);
    }

    bool start_next_item() {
      if (!control_q.empty()) {
        active = {true, control_q.front(), control_q.front().bytes};
        control_q.pop_front();
        return true;
      }
      if (!audio_q.empty()) {
        active = {true, audio_q.front(), audio_q.front().bytes};
        audio_q.pop_front();
        return true;
      }
      while (!video_q.empty()) {
        const int fi = video_q.front();
        video_q.pop_front();
        if (frames[fi].status == "ws_cleared") {
          continue;
        }
        out_msg_t m;
        m.kind = wmsg_e::video;
        m.id = fi;
        m.frame_idx = fi;
        m.bytes = frames[fi].bytes;
        m.queued_us = frames[fi].ws_queued_us;
        m.gen_us = frames[fi].ws_queued_us;
        m.stamp = frames[fi].send_stamp;
        active = {true, m, m.bytes};
        return true;
      }
      return false;
    }

    void pump(uint64_t now_us) {
      for (;;) {
        const uint64_t in_flight = total_accepted - total_acked;
        if (in_flight >= window_bytes) {
          return;
        }
        if (!active.valid && !start_next_item()) {
          return;
        }
        const uint64_t free_bytes = static_cast<uint64_t>(window_bytes) - in_flight;
        const uint64_t chunk = std::min<uint64_t>({kChunkPayload, active.remaining, free_bytes});
        if (chunk == 0) {
          return;
        }
        total_accepted += chunk;
        active.remaining -= chunk;
        const double wire_bytes = static_cast<double>(chunk + kTcpHeaderBytes);
        const double dur_us = wire_bytes * 8.0 / static_cast<double>(sc.line_mbps);
        const double start_us = std::max(static_cast<double>(now_us), link_free_us);
        link_free_us = start_us + dur_us;
        const bool lost = sc.loss_permille > 0 && uni(rng) < static_cast<double>(sc.loss_permille) / 1000.0;
        double arrival = link_free_us + static_cast<double>(one_way_us);
        if (lost) {
          // TCP 快重傳：等到後面封包的 dup ACK 回到 sender（多一個 RTT）才補送，補送本身也占一個段。
          ++tcp_lost_segments;
          arrival += static_cast<double>(sc.rtt_ms) * 1000.0 + dur_us;
        }
        // TCP 只把連續到齊的位元組交給應用層：前面的缺口讓後面先到的都一起等，ACK 也跟著停。
        const uint64_t in_order = std::max(stream_prefix_arrival_us, static_cast<uint64_t>(std::llround(arrival)));
        stream_prefix_arrival_us = in_order;
        push(in_order + one_way_us, wev_e::seg_ack, 0, total_accepted);
        if (active.remaining == 0) {
          const out_msg_t m = active.msg;
          push(in_order, wev_e::msg_deliver, m.frame_idx >= 0 ? m.frame_idx : m.id, m.gen_us, m.stamp, false, m.kind);
          active.valid = false;
        }
      }
    }

    void ws_send(int frame_idx, bool key, uint64_t now_us) {
      if (key) {
        for (const int fi : video_q) {
          frames[fi].status = "ws_cleared";
          frames[fi].gateway_reason = "cleared-by-key";
          frames[fi].at_us = now_us;
        }
        video_q.clear();
      }
      frames[frame_idx].ws_queued_us = now_us;
      frames[frame_idx].status = "ws_queued";
      video_q.push_back(frame_idx);
      pump(now_us);
    }

    void on_seg_ack(uint64_t acked) {
      if (acked > total_acked) {
        total_acked = acked;
      }
      pump(cur_us);
    }

    void on_msg_deliver(wmsg_e kind, int a, uint64_t gen_us, uint32_t stamp) {
      const uint64_t arrival = cur_us;
      const uint64_t start = std::max(arrival, main_free_us);
      uint64_t done = start;
      if (sc.weak && kind == wmsg_e::video) {
        done = start + weak_handle_us(a);
      }
      if (done > main_free_us) {
        main_free_us = done;
      }
      if (kind == wmsg_e::video) {
        auto &f = frames[a];
        f.status = "arrive_ok";
        f.at_us = done;
        has_arrived = true;
        last_arrived_stamp = stamp;
      } else {
        const uint64_t lat = done >= gen_us ? done - gen_us : 0;
        if (kind == wmsg_e::audio) {
          ++audio_delivered;
          audio_worst_us = std::max(audio_worst_us, lat);
        } else {
          ++control_delivered;
          input_worst_us = std::max(input_worst_us, lat);
        }
      }
    }

    void on_audio_gen() {
      push(cur_us + 10000, wev_e::audio_gen);
      if (!sc.with_audio || cur_us >= kSourceEndUs) {
        return;
      }
      out_msg_t m;
      m.kind = wmsg_e::audio;
      m.id = ++next_msg_id;
      m.bytes = kAudioPayload;
      m.queued_us = cur_us;
      m.gen_us = cur_us;
      audio_q.push_back(m);
      ++audio_sent;
      pump(cur_us);
    }

    void on_control_gen() {
      push(cur_us + 20000, wev_e::control_gen);
      if (!sc.with_control || cur_us >= kSourceEndUs) {
        return;
      }
      out_msg_t m;
      m.kind = wmsg_e::control;
      m.id = ++next_msg_id;
      m.bytes = kControlPayload;
      m.queued_us = cur_us;
      m.gen_us = cur_us;
      control_q.push_back(m);
      ++control_sent;
      pump(cur_us);
    }

    void on_frame_event() {
      const uint64_t t_us = cur_us;
      const bool key = host_idr_next || next_frame_idx == 0;
      if (host_idr_next) {
        host_idr_next = false;
        ++host_keys;
      }
      const size_t bytes = frame_bytes_for(sc.encoder, target_kbps, host_fps, key, key ? 4.0 : factor_for(t_us));
      frame_rec f;
      f.idx = static_cast<int>(frames.size());
      f.source_us = t_us;
      f.bytes = bytes;
      f.key = key;
      f.burst = burst_of(t_us);
      f.target_kbps = target_kbps;
      f.host_fps = host_fps;
      frames.push_back(f);
      ++next_frame_idx;

      const uint64_t now_ms = t_us / 1000;
      if (key) {
        key_wanted = false;
      }
      const int64_t backlog = std::max(video_backlog_ms(t_us), rate.queue_delay_ms());
      const auto verdict = gate.on_frame(now_ms, key, backlog);
      if (verdict.request_idr) {
        ask_key(now_ms);
      }
      const int fi = f.idx;
      if (!verdict.send) {
        frames[fi].sent = false;
        frames[fi].gateway_reason = "gate";
        frames[fi].status = "gateway_drop";
      } else {
        frames[fi].sent = true;
        const auto stamp = static_cast<uint32_t>(now_ms);
        frames[fi].send_stamp = stamp;
        clock.on_sent(stamp, now_ms, frames[fi].bytes);
        ws_send(fi, key, t_us);
      }
      last_frame_us = t_us;
      const uint64_t interval = 1000000 / static_cast<uint64_t>(std::max(host_fps, 1));
      schedule_next_frame(t_us + interval);
    }

    void on_tick() {
      const uint64_t now_ms = cur_us / 1000;
      if (key_wanted) {
        ask_key(now_ms);
      }
      const int want = rule.update(now_ms, rate.current_kbps(), rate.limit_kbps(), rate.climbing());
      if (want != wanted_fps && want > 0) {
        if (want != host_fps) {
          ++frame_rule_changes;
        }
        wanted_fps = want;
        host_fps = want;
        const uint64_t interval = 1000000 / static_cast<uint64_t>(host_fps);
        next_frame_us = std::max(last_frame_us + interval, cur_us);
        if (next_frame_us < kSourceEndUs) {
          push(next_frame_us, wev_e::frame);
        }
      }
      push(cur_us + 250000, wev_e::tick);
    }

    void on_fb_gen() {
      push(cur_us + 250000, wev_e::fb_gen);
      push(cur_us + one_way_us, wev_e::fb_arrive, 0, 0, last_arrived_stamp, has_arrived != 0);
    }

    void on_fb_arrive(bool has_stamp, uint32_t stamp) {
      const uint64_t now_ms = cur_us / 1000;
      last_rtt = sc.rtt_ms;
      if (last_rtt > 0 && (min_rtt == 0 || last_rtt < min_rtt)) {
        min_rtt = last_rtt;
      }
      set_window(cur_us);
      feedback_t fb;
      fb.now = now_ms;
      if (has_stamp) {
        const auto ack = clock.acknowledge(stamp, now_ms);
        fb.delay_ms = ack.delay_ms;
        fb.delivered_kbps = ack.delivered_kbps;
        fb.offered_kbps = ack.offered_kbps;
        fb.advanced = ack.advanced;
        fb.flowing = ack.flowing;
        fb.drained = ack.drained;
      }
      adjust_rate(fb);
    }

    void write_trace(const std::string &path) const {
      std::ofstream out(path);
      out << "# audio_worst_us " << audio_worst_us << '\n';
      out << "# input_worst_us " << input_worst_us << '\n';
      out << "# audio_delivered " << audio_delivered << '\n';
      out << "# control_delivered " << control_delivered << '\n';
      out << "# tcp_lost_segments " << tcp_lost_segments << '\n';
      out << "# final_target_kbps " << target_kbps << '\n';
      out << "# min_target_kbps " << min_target_kbps << '\n';
      out << "# idx\tsource_us\tbytes\tkey\tburst\tsent\tgate_reason\tstatus\tat_us\tretrans\tkey_requests\thost_keys\tframe_rule_changes\trate_downs\ttarget_kbps\thost_fps\n";
      uint64_t unresolved = 0;
      for (const auto &f : frames) {
        if (f.sent && f.status == "ws_queued") {
          ++unresolved;
        }
        out << f.idx << '\t' << f.source_us << '\t' << f.bytes << '\t' << (f.key ? 1 : 0) << '\t' << f.burst << '\t'
            << (f.sent ? 1 : 0) << '\t' << f.gateway_reason << '\t' << f.status << '\t' << f.at_us << '\t'
            << "0\t" << key_requests << '\t' << host_keys << '\t' << frame_rule_changes << '\t' << rate_downs << '\t'
            << f.target_kbps << '\t' << f.host_fps << '\n';
      }
      out << "# unresolved " << unresolved << '\n';
    }
  };
  void print_scenario(const scenario_t &sc, const std::filesystem::path &dir) {
    sim_t s {sc};
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char name[128];
    std::snprintf(name, sizeof(name), "burst_%d_%d_%d", sc.line_mbps, sc.rtt_ms, sc.loss_permille);
    const auto file = std::string {name} + ".tsv";
    s.run((dir / file).string());
    CHECK(s.frame_count() > 3000);
    CHECK(std::filesystem::file_size(dir / file) > 10000);
  }

  std::string wss_file_name(const scenario_t &sc, window_e wp) {
    char name[128];
    std::snprintf(name, sizeof(name), "wsburst_%d_%d_%d", sc.line_mbps, sc.rtt_ms, sc.loss_permille);
    std::string s {name};
    if (sc.encoder == encoder_e::ffmpeg) {
      s += "_ff";
    } else if (sc.encoder == encoder_e::ffmpeg_soft) {
      s += "_ffs";
    }
    if (sc.weak) {
      s += "_weak";
    }
    if (!sc.with_audio) {
      s += "_noaudio";
    }
    if (!sc.with_control) {
      s += "_nocontrol";
    }
    switch (wp) {
      case window_e::prod: break;
      case window_e::x2: s += "_x2"; break;
      case window_e::x3: s += "_x3"; break;
      case window_e::x4: s += "_x4"; break;
      case window_e::adaptive: s += "_adp"; break;
    }
    s += ".tsv";
    return s;
  }

  bool parse_window(const std::string &s, window_e &out) {
    if (s == "prod") out = window_e::prod;
    else if (s == "x2") out = window_e::x2;
    else if (s == "x3") out = window_e::x3;
    else if (s == "x4") out = window_e::x4;
    else if (s == "adaptive") out = window_e::adaptive;
    else return false;
    return true;
  }

  void print_wss_scenario(const scenario_t &sc, const std::filesystem::path &dir, window_e wp = window_e::prod) {
    wss_sim_t s {sc, wp};
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto file = wss_file_name(sc, wp);
    s.run((dir / file).string());
    CHECK(s.frame_count() > 3000);
    CHECK(std::filesystem::file_size(dir / file) > 10000);
  }
}  // namespace

int main(int argc, char **argv) {
  {
    // 編碼器真正的單張上限（位元組）：20000 kbps、60 fps 的平均一張是 41666.67 位元組；中途改碼率或張數跟著換。
    CHECK(frame_bytes_for(encoder_e::nvenc, 20000, 60, false, 10.0) == 50000);
    CHECK(frame_bytes_for(encoder_e::nvenc, 20000, 60, true, 4.0) == 50000);  // 關鍵幀期望 4 倍也被 VBV 壓住
    CHECK(frame_bytes_for(encoder_e::nvenc, 10000, 60, false, 10.0) == 25000);
    CHECK(frame_bytes_for(encoder_e::nvenc, 20000, 30, false, 10.0) == 100000);
    CHECK(frame_bytes_for(encoder_e::ffmpeg, 20000, 60, false, 10.0) == 41667);
    CHECK(frame_bytes_for(encoder_e::ffmpeg, 20000, 60, true, 4.0) == 41667);
    CHECK(frame_bytes_for(encoder_e::ffmpeg, 10000, 60, false, 10.0) == 20833);
    CHECK(frame_bytes_for(encoder_e::ffmpeg_soft, 20000, 60, false, 10.0) == 62500);
    CHECK(frame_bytes_for(encoder_e::ffmpeg_soft, 20000, 30, false, 10.0) == 125000);
  }
  const std::filesystem::path dir = argc > 1 ? argv[1] : ".";
  if (argc >= 6 && std::string_view {argv[2]} == "--wss") {
    // 單一 WSS 情境：給頁面送回來的 idr 要求時間（毫秒，一行一筆），重新產生追蹤檔
    // 選填：encoder（nvenc|ffmpeg|ffmpeg_soft）、weak（0|1）、window（prod|x2|x3|x4|adaptive）、audio/control（0|1）
    scenario_t sc {std::stoi(argv[3]), std::stoi(argv[4]), std::stoi(argv[5])};
    std::vector<uint64_t> times;
    if (argc >= 7 && std::string_view {argv[6]} != "-") {
      std::ifstream in(argv[6]);
      double ms = 0;
      while (in >> ms) {
        if (ms > 0 && ms * 1000.0 < static_cast<double>(kDurationUs)) {
          times.push_back(static_cast<uint64_t>(std::llround(ms * 1000.0)));
        }
      }
    }
    if (argc >= 8) {
      const std::string_view enc {argv[7]};
      if (enc == "ffmpeg") sc.encoder = encoder_e::ffmpeg;
      else if (enc == "ffmpeg_soft") sc.encoder = encoder_e::ffmpeg_soft;
    }
    if (argc >= 9) sc.weak = std::stoi(argv[8]) != 0;
    window_e wp = window_e::prod;
    if (argc >= 10 && !parse_window(argv[9], wp)) return 2;
    if (argc >= 11) sc.with_audio = std::stoi(argv[10]) != 0;
    if (argc >= 12) sc.with_control = std::stoi(argv[11]) != 0;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto file = wss_file_name(sc, wp);
    wss_sim_t s {sc, wp};
    s.set_external_idr(times);
    s.run((dir / file).string());
    return 0;
  }
  for (const int line : {30, 60, 100, 300}) {
    for (const int rtt : {5, 30, 80}) {
      for (const int loss : {0, 5}) {
        print_scenario({line, rtt, loss}, dir);
      }
    }
  }
  const int wss_lines[] = {10, 20, 30, 60, 100};
  const int wss_rtts[] = {5, 30, 80};
  for (const int line : wss_lines) {
    for (const int rtt : wss_rtts) {
      // 主矩陣：NVENC、正常裝置、無掉包（題目第 1 項），以及聲音與控制、0.5% TCP 掉包、弱裝置（第 2 項）
      scenario_t base {line, rtt, 0};
      print_wss_scenario(base, dir);
      scenario_t loss {line, rtt, 5};
      print_wss_scenario(loss, dir);
      scenario_t weak {line, rtt, 0};
      weak.weak = true;
      print_wss_scenario(weak, dir);
      scenario_t ff {line, rtt, 0};
      ff.encoder = encoder_e::ffmpeg;
      print_wss_scenario(ff, dir);
      scenario_t ffs {line, rtt, 0};
      ffs.encoder = encoder_e::ffmpeg_soft;
      print_wss_scenario(ffs, dir);
    }
  }
  return report("burst_sim");
}
