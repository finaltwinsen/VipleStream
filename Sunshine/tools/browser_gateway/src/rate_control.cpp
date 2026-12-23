/**
 * @file rate_control.cpp
 */
#include "rate_control.h"

#include <algorithm>
#include <cmath>

namespace gw {
  windowed_min_t::windowed_min_t(uint64_t window_ms):
      window {window_ms} {
  }

  void windowed_min_t::add(uint64_t now, int64_t value) {
    if (!buckets.empty() && now - buckets.back().start < 1000) {
      buckets.back().value = std::min(buckets.back().value, value);
    } else {
      buckets.push_back({now, value});
    }
    while (!buckets.empty() && now - buckets.front().start > window) {
      buckets.pop_front();
    }
  }

  std::optional<int64_t> windowed_min_t::get(uint64_t now) {
    while (!buckets.empty() && now - buckets.front().start > window) {
      buckets.pop_front();
    }
    if (buckets.empty()) {
      return std::nullopt;
    }
    return std::min_element(buckets.begin(), buckets.end(), [](const auto &a, const auto &b) {
             return a.value < b.value;
           })
      ->value;
  }

  void windowed_min_t::reset() {
    buckets.clear();
  }

  void send_clock_t::on_sent(uint32_t send_ms, uint64_t now, size_t bytes) {
    total_bytes += bytes;
    if (!sent.empty() && sent.back().send_ms == send_ms) {
      sent.back().total = total_bytes;
      return;  // 同一毫秒送兩幀：當成一筆
    }
    sent.push_back({send_ms, now, total_bytes});
    // 20 秒以前的不會再有用：真的塞那麼久連線早就該斷了
    while (sent.size() > 1 && (now - sent.front().now > 20000 || sent.size() > 4096)) {
      sent.pop_front();
    }
  }

  send_clock_t::ack_t send_clock_t::acknowledge(uint32_t at, uint64_t now) {
    ack_t a;
    // 回報的幀通常很新，從後面找
    const auto it = std::find_if(sent.rbegin(), sent.rend(), [&](const auto &e) {
      return e.send_ms == at;
    });
    if (it == sent.rend()) {
      return a;
    }
    a.known = true;
    a.advanced = last_at != at;
    last_at = at;
    if (it == sent.rbegin()) {
      a.drained = true;
    } else if (const auto &next = *std::prev(it); next.now - it->now <= 60) {
      a.delay_ms = static_cast<int64_t>(now - it->now);
    }

    points.push_back({now, it->total, total_bytes});
    // 留一筆剛好跨過 1 秒的，視窗才不會忽長忽短
    while (points.size() > 2 && now - points[1].now >= 1000) {
      points.pop_front();
    }
    const auto &first = points.front();
    const auto span = now - first.now;
    if (span >= 700 && span <= 2500 && it->total >= first.received) {
      a.delivered_kbps = static_cast<int>((it->total - first.received) * 8 / span);
      a.offered_kbps = static_cast<int>((total_bytes - first.sent) * 8 / span);
    }
    return a;
  }

  void send_clock_t::reset() {
    sent.clear();
    points.clear();
    last_at.reset();
    total_bytes = 0;
  }

  int loss_meter_t::on_report(uint64_t now, uint16_t highest_seq, int32_t cumulative_lost) {
    if (!begin) {
      begin = {now, highest_seq, cumulative_lost};
      return 0;
    }
    const int packets = static_cast<int16_t>(highest_seq - begin->seq);
    if (packets >= 0 && packets < min_packets && now - begin->now < max_window_ms) {
      return 0;
    }
    const int lost = cumulative_lost - begin->lost;
    begin = {now, highest_seq, cumulative_lost};
    return packets > 0 && lost >= min_lost ? std::min(lost * 1000 / packets, 1000) : 0;
  }

  void loss_meter_t::reset() {
    begin.reset();
  }

  void burst_limit_t::set_rate(int stream_kbps) {
    base = std::clamp(stream_kbps * 4.0, min_kbps, max_kbps);
    rate = std::max(rate, base);
  }

  void burst_limit_t::on_queued(size_t waiting) {
    rate = std::max(base, static_cast<double>(waiting) * 8 / max_wait_ms);
  }

  bool burst_limit_t::take(uint64_t now_us, size_t bytes) {
    if (at && now_us > *at) {
      tokens = std::min(tokens + static_cast<double>(now_us - *at) * rate / 8000, burst);
    }
    if (!at || now_us > *at) {
      at = now_us;
    }
    if (tokens <= 0) {
      return false;
    }
    tokens -= static_cast<double>(bytes);  // 可以欠一包，不然比 burst 大的永遠送不出去
    return true;
  }

  void rtc_health_t::start(uint64_t now, uint64_t sent_frames) {
    report_at = progress_at = decoded_at = now;
    lossy_at = 0;
    frames_at_decode = sent_frames;
    stalled = 0;
    seq.reset();
  }

  void rtc_health_t::on_report(uint64_t now, uint16_t highest_seq, bool heavy_loss) {
    report_at = now;
    if (seq && static_cast<int16_t>(highest_seq - *seq) > 0) {
      progress_at = now;
    }
    if (heavy_loss) {
      lossy_at = now;
    }
    seq = highest_seq;
  }

  void rtc_health_t::on_feedback(uint64_t now, int decoded, uint64_t sent_frames, bool hidden) {
    // 畫面沒有更新時本來就沒東西可解
    if (decoded > 0 || hidden || sent_frames - frames_at_decode < 5) {
      if (decoded > 0 || hidden) {
        frames_at_decode = sent_frames;
      }
      decoded_at = now;
      stalled = 0;
    } else {
      ++stalled;
    }
  }

  rtc_health_t::verdict_e rtc_health_t::check(uint64_t now) const {
    if (stalled >= min_stalled && now - decoded_at > decode_timeout_ms) {
      const bool arriving = now - progress_at <= progress_ms && now - lossy_at > decode_timeout_ms;
      return arriving ? verdict_e::undecodable : verdict_e::lost;
    }
    return now - report_at > silence_ms ? verdict_e::lost : verdict_e::ok;
  }

  int stream_kbps_for(int video_kbps) {
    const double v = video_kbps;
    const double with_headers = v <= 4500 ? v / 0.9 : v + 500;
    const double with_audio = with_headers <= 768 ? with_headers / 0.8 : with_headers + 192;
    return static_cast<int>(std::ceil(with_audio / 0.8)) + 2;  // server 那邊每一步都無條件捨去
  }

  void rate_controller_t::start(int limit_kbps, bool adaptive_rate, uint64_t now, int from_kbps) {
    limit = std::max(limit_kbps, 1);
    host_limit = 0;
    lowest = std::min<double>(floor_kbps, limit);
    adaptive = adaptive_rate;
    // 這次的線路不一定跟上次一樣，留一點餘地
    const double first = from_kbps > 0 ? std::min(from_kbps * 0.85, limit) : limit * 0.6;
    current = adaptive ? std::max(first, lowest) : limit;
    applied = 0;
    requested = 0;
    queue_delay = 0;
    over_since.reset();
    shrinking = false;
    trend_at = now;
    trend_queue = 0;
    last_down = 0;
    ever_down = false;
    good_since = now;
    raise_wait = recover_wait_ms;
    raises = 0;
    ceiling = 0;
    ceiling_ms = ceiling_memory_ms;
    recent.clear();
    base.reset();
  }

  void rate_controller_t::on_transport_change(uint64_t now) {
    base.reset();
    recent.clear();
    queue_delay = 0;
    good_since = now;
    over_since.reset();
    shrinking = false;
    trend_at = now;
    trend_queue = 0;
  }

  void rate_controller_t::set_limit(int limit_kbps) {
    limit = std::max(limit_kbps, 1);
    if (host_limit > 0) {
      limit = std::min(limit, host_limit);
    }
    lowest = std::min<double>(floor_kbps, limit);
    current = adaptive ? std::clamp(current, lowest, limit) : limit;
  }

  void rate_controller_t::on_host_rate(int applied_kbps, int max_kbps) {
    if (max_kbps > 0) {
      host_limit = max_kbps;
    }
    if (max_kbps > 0 && max_kbps < limit) {
      // host 自己設的上限比使用者選的低。不跟著收的話，塞車時會先花好幾次降碼在編碼器根本沒用到的範圍
      limit = max_kbps;
      lowest = std::min(lowest, limit);
      current = std::min(current, limit);
    }
    if (applied_kbps > 0) {
      applied = applied_kbps;
    }
  }

  void rate_controller_t::on_feedback(const feedback_t &fb) {
    if (fb.delay_ms) {
      base.add(fb.now, *fb.delay_ms);
      queue_delay = *fb.delay_ms - base.get(fb.now).value_or(*fb.delay_ms);
    } else {
      queue_delay = 0;
    }
    const bool over = queue_delay > queue_limit_ms;
    if (fb.delay_ms && fb.advanced) {
      recent.push_back({fb.now, queue_delay});
    }
    while (!recent.empty() && fb.now - recent.front().now > standing_window_ms) {
      recent.pop_front();
    }
    if (fb.now - trend_at >= 200) {  // 掉封包時接收報告十幾毫秒就來一份，太近的兩份比不出趨勢
      shrinking = queue_delay + 20 < trend_queue;
      trend_at = fb.now;
      trend_queue = queue_delay;
    }
    bool congested = false;
    if (!over) {
      over_since.reset();
    } else if (fb.advanced && !shrinking) {
      if (!over_since) {
        over_since = fb.now;
      }
      congested = fb.now - *over_since >= confirm_ms;
    }
    if (!adaptive) {
      return;
    }
    const auto lasting = standing(fb.now);
    if (congested || fb.loss_permille > loss_limit_permille) {
      good_since = fb.now;
      if (!ever_down || fb.now - last_down >= 1000) {
        double factor = 0.8;
        // 送出的比送到的多很多，送到的量才等於線路的頻寬；差不多時它只是畫面內容的量
        if (queue_delay > severe_queue_ms && fb.delivered_kbps && fb.offered_kbps > *fb.delivered_kbps * 1.2) {
          // 頻寬一下子掉很多：一次 ×0.8 要好幾秒才追得上，這段時間畫面都是卡的。留兩成讓排隊的資料消化掉。
          factor = std::clamp(*fb.delivered_kbps * 0.8 / current, 0.4, 0.8);
        }
        back_off(fb.now, factor);
      }
      return;
    }
    if (lasting > standing_limit_ms && !shrinking && fb.advanced) {
      good_since = fb.now;
      if (!ever_down || fb.now - last_down >= standing_window_ms) {
        back_off(fb.now, 0.88);
      }
      return;
    }
    if (over || lasting > standing_hold_ms || (applied > 0 && applied < current * 0.94)) {
      return;  // 還不確定，或 host 還沒跟上（它會合併太密的調升）：先不動
    }
    if (fb.now - good_since >= raise_wait) {
      // 一直很順就越調越快（5、8、11、14%），不然從谷底爬回來要好幾分鐘；快到上次塞住的地方時改成小步試探
      double step = std::min(0.05 + 0.03 * raises, 0.14);
      if (ceiling > 0 && fb.now - last_down < ceiling_ms && current * (1 + step) > ceiling * 0.92) {
        step = 0.05;
        // 上次就是在這裡塞住的：停久一點再試，不要每十秒塞一次
        if (current * (1 + step) > ceiling * 0.98 && fb.now - last_down < ceiling_ms / 2) {
          return;
        }
      } else {
        ++raises;
      }
      current = std::min(current * (1 + step), limit);
      good_since = fb.now;
      raise_wait = raise_every_ms;
    }
  }

  int64_t rate_controller_t::standing(uint64_t now) const {
    // 樣本不夠就當作沒有：TCP 掉一個封包會停一下，那不是線路不夠
    if (recent.size() < 2 || now - recent.front().now < standing_window_ms * 3 / 5) {
      return 0;
    }
    return std::min_element(recent.begin(), recent.end(), [](const auto &a, const auto &b) {
             return a.queue < b.queue;
           })
      ->queue;
  }

  void rate_controller_t::back_off(uint64_t now, double factor) {
    // 又在差不多的地方塞住：線路就是這麼寬，記久一點
    const bool same_place = ceiling > 0 && current > ceiling * 0.85 && current < ceiling * 1.15;
    if (ever_down && now - last_down > 3000) {
      ceiling_ms = same_place ? std::min(ceiling_ms * 2, ceiling_memory_max_ms) : ceiling_memory_ms;
    }
    ceiling = current;
    current = std::max(current * factor, lowest);
    raise_wait = recover_wait_ms;
    raises = 0;
    last_down = now;
    ever_down = true;
    recent.clear();
  }

  std::optional<int> rate_controller_t::take_update(uint64_t now) {
    // 0.049 而不是 0.05：＋5% 的那一步在浮點數上可能差一點點，不能因此永遠不套用
    if (applied > 0 && std::abs(current - applied) / applied < 0.049) {
      return std::nullopt;
    }
    if (requested == current && now - requested_at < retry_ms) {
      return std::nullopt;
    }
    requested = applied = current;
    requested_at = now;
    return current_kbps();
  }

  void ws_video_gate_t::require_key() {
    waiting_key = true;
    last_idr.reset();
  }

  void ws_video_gate_t::open() {
    waiting_key = false;
    congested = false;
  }

  ws_video_gate_t::verdict_t ws_video_gate_t::on_frame(uint64_t now, bool key, int64_t backlog_ms) {
    if (backlog_ms > limit_ms) {
      congested = true;
      waiting_key = true;
    } else if (backlog_ms <= resume_ms) {
      congested = false;
    }
    if (congested) {
      return {};
    }
    if (waiting_key && !key) {
      verdict_t v;
      if (!last_idr || now - *last_idr >= idr_interval_ms) {
        last_idr = now;
        v.request_idr = true;
      }
      return v;
    }
    waiting_key = false;
    return {true, false};
  }
}  // namespace gw
