/**
 * @file rate_control.cpp
 */
#include "rate_control.h"

#include <algorithm>
#include <cmath>

namespace gw {
  void delay_base_t::add(uint64_t now, int64_t value) {
    if (!open.empty() && now - open_at >= 1000 && open.size() >= bucket_samples) {
      buckets.push_back({open_at, open.front(), open[open.size() / 3]});
      open.clear();
    }
    if (open.empty()) {
      open_at = now;
    }
    open.insert(std::upper_bound(open.begin(), open.end(), value), value);
  }

  std::optional<int64_t> delay_base_t::get(uint64_t now, int64_t tolerance) {
    while (!buckets.empty() && now - buckets.front().start > window_ms) {
      buckets.pop_front();
    }
    if (!open.empty() && now - open_at > window_ms) {
      open.clear();
    }
    std::optional<int64_t> best;
    const auto take = [&](int64_t v) {
      best = std::min(best.value_or(v), v);
    };
    const bool enough = buckets.size() >= learned;
    const auto value = [&](int64_t lowest, int64_t typical) {
      return enough ? std::min(typical, lowest + tolerance) : lowest;
    };
    for (const auto &b : buckets) {
      take(value(b.lowest, b.typical));
    }
    // 還沒收滿的這一格樣本太少，抖動大時不能代表什麼
    if (!open.empty() && (!enough || tolerance == 0 || open.size() >= bucket_samples - 1)) {
      take(value(open.front(), open[open.size() / 3]));
    }
    return best;
  }

  void delay_base_t::reset() {
    buckets.clear();
    open.clear();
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
    const auto older = std::next(it);
    a.flowing = a.advanced && older != sent.rend() && it->now - older->now <= flow_gap_ms;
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
    // §REVIEW-1223 R2 M3：這次的線路不一定跟上次一樣，留一點餘地。記得的比平常的起點高時也不直接從那裡開始：可能已經換了一個網路，
    // 一開場就塞爆。從平常的起點出發，確認沒有排隊就幾秒內走過去（probe_to）。
    const double usual = limit * 0.6;
    current = adaptive ? std::max(from_kbps > 0 ? std::min(from_kbps * 0.85, usual) : usual, lowest) : limit;
    recall(from_kbps);
    evidence_at = now;
    applied = 0;
    requested = 0;
    retry_wait = retry_ms;
    queue_delay = 0;
    over_since.reset();
    shrinking = false;
    trend_at = now;
    trend_queue = 0;
    last_down = 0;
    last_raise = 0;
    ever_down = false;
    good_since = now;
    raise_wait = recover_wait_ms;
    raises = 0;
    ceiling = 0;
    ceiling_ms = ceiling_memory_ms;
    recent.clear();
    base.reset();
    levels.clear();
    wobble = 0;
    lossy_at = 0;
    burst = {};
    probed_at = 0;
    proven_at = now;
    before.reset();
    moved_at.reset();
    used = used_next = carried = 0;
    used_at = carried_at = now;
    spare_since.reset();
    ramp = false;
    jams.clear();
    dips.clear();
    stay_until = stay_for = 0;
  }

  void rate_controller_t::recall(int from_kbps) {
    remembered = std::max(from_kbps, 0);
    proven = remembered;
    learned = false;
    const double known = std::min(from_kbps * 0.85, limit);
    probe_to = adaptive && known > current ? known : 0;
  }

  int rate_controller_t::worth_keeping() const {
    // 固定碼率沒有學到東西。不用這一場的上限去夾：換成比較低的解析度看一會兒，線路並沒有變差
    return adaptive ? static_cast<int>((learned ? std::max(current, remembered) : remembered) + 0.5) : 0;
  }

  void rate_controller_t::on_transport_change(uint64_t now) {
    base.reset();
    recent.clear();
    levels.clear();
    wobble = 0;
    lossy_at = 0;
    burst = {};
    before.reset();
    moved_at.reset();
    // 走舊的那條路學到的都不算；最近用了多少是畫面的事，照留
    probe_to = 0;
    carried = 0;
    carried_at = now;
    spare_since.reset();
    ramp = false;
    jams.clear();
    dips.clear();
    stay_until = stay_for = 0;
    // §REVIEW-1223 R2 M4：上次塞住的位置是另一條路的寬度，跟著帶過來的話，在新的路上會白白停在那裡好幾分鐘
    ceiling = 0;
    ceiling_ms = ceiling_memory_ms;
    ever_down = false;
    remembered = 0;
    proven = 0;
    proven_at = now;
    learned = false;
    raise_wait = recover_wait_ms;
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
      retry_wait = retry_ms;
    } else if (applied_kbps < 0) {
      // 沒有成功：不能當成已經套用，不然要等到下一次變動才會再送。一直不成功時越隔越久
      applied = 0;
      retry_wait = std::min(retry_wait * 2, retry_max_ms);
    }
  }

  void rate_controller_t::note_sample(const feedback_t &fb) {
    if (levels.size() >= 2) {
      // 中間那一筆離前後兩筆的連線多遠：等速變長或變短（在排隊、在消化）不算抖動，樣本的間隔不一樣也沒關係。
      // 封頂是因為一次的跳變也不是抖動
      const auto &a = levels[levels.size() - 2];
      const auto &b = levels.back();
      const double part = static_cast<double>(b.now - a.now) / static_cast<double>(std::max<uint64_t>(fb.now - a.now, 1));
      const double off = static_cast<double>(b.delay - a.delay) - static_cast<double>(*fb.delay_ms - a.delay) * part;
      wobble += (std::min(std::abs(off), 100.0) - wobble) / 24;
    }
    levels.push_back({fb.now, *fb.delay_ms});
    while (fb.now - levels.front().now > 2 * moved_slow_ms) {
      levels.pop_front();
    }
    worst_delay = std::max(worst_delay, *fb.delay_ms);
  }

  double rate_controller_t::noise() const {
    return std::max(wobble - calm_wobble_ms, 0.0);
  }

  int64_t rate_controller_t::slack() const {
    return static_cast<int64_t>(std::min(1.5 * noise(), 90.0));
  }

  std::optional<int64_t> rate_controller_t::new_level(uint64_t now) const {
    if (levels.empty() || (lossy_at && now - lossy_at < 2000)) {
      return std::nullopt;
    }
    // §REVIEW-1223 R2 M1：樣本停住的那一段看不出延遲平不平：只看最後一次停住之後的
    size_t usable = levels.size() - 1;
    while (usable > 0 && levels[usable].now - levels[usable - 1].now <= moved_gap_ms) {
      --usable;
    }
    const auto floor = levels.back().delay - queue_delay;
    const auto settled = [&](uint64_t span, int64_t above, int64_t tolerance) -> std::optional<int64_t> {
      span += static_cast<uint64_t>(noise() * 120);
      size_t first = levels.size() - 1;
      while (first > usable && (levels.size() - first < moved_samples || now - levels[first].now < span)) {
        --first;
      }
      if (levels.size() - first < moved_samples || now - levels[first].now < span) {
        return std::nullopt;
      }
      // 降碼要落在這一段裡面，而且已經過了一陣子：排隊的話，前面在變長或後面在變短，不可能兩邊都平
      if (span < moved_slow_ms && !(ever_down && last_down >= levels[first].now && now - last_down >= moved_effect_ms)) {
        return std::nullopt;
      }
      int64_t low = levels[first].delay;
      int64_t high = low;
      double sum = 0;
      for (size_t i = first; i < levels.size(); ++i) {
        low = std::min(low, levels[i].delay);
        high = std::max(high, levels[i].delay);
        sum += static_cast<double>(levels[i].delay);
      }
      const auto level = static_cast<int64_t>(sum / static_cast<double>(levels.size() - first));
      if (level - floor <= above || high - low > tolerance + static_cast<int64_t>(3 * noise())) {
        return std::nullopt;
      }
      return level;
    };
    if (const auto level = settled(moved_ms, standing_limit_ms + slack(), moved_tolerance_ms)) {
      return level;
    }
    return settled(moved_slow_ms, standing_hold_ms + slack(), moved_slow_tolerance_ms);
  }

  bool rate_controller_t::accept_new_path(uint64_t now) {
    const auto level = new_level(now);
    if (!level) {
      return false;
    }
    // 只是一路平平地變長：降碼是誤會，還原。中間還衝得更高的話，新的路是真的比較窄，留在降過的碼率慢慢爬
    const bool only_longer = before && worst_delay <= *level + std::max<int64_t>(40, static_cast<int64_t>(4 * wobble));
    if (only_longer && (!moved_at || now - *moved_at > moved_again_ms)) {
      current = std::max(current, std::min(before->current, limit));
      ceiling = before->ceiling;
      ceiling_ms = before->ceiling_ms;
      last_down = before->last_down;
      ever_down = before->ever_down;
      remembered = before->remembered;
      learned = before->learned;
    }
    moved_at = now;
    before.reset();
    base.reset();
    while (levels.size() > 1 && now - levels.front().now > moved_ms / 2) {
      levels.pop_front();
    }
    for (const auto &l : levels) {
      base.add(l.now, l.delay);
    }
    recent.clear();
    queue_delay = 0;
    over_since.reset();
    shrinking = false;
    trend_at = now;
    trend_queue = 0;
    good_since = now;
    raise_wait = raise_every_ms;
    return true;
  }

  void rate_controller_t::note_used(const feedback_t &fb) {
    if (fb.offered_kbps <= 0) {
      if (fb.now - used_at >= 2 * used_ms) {
        used = used_next = 0;  // 很久沒有數字：當作不知道，不要一直用舊的
      }
      return;
    }
    // 兩段輪流：看得到的一定是最近 used_ms 到兩倍之間最多的那個，動起來馬上算進來
    used_next = std::max<double>(used_next, fb.offered_kbps);
    if (fb.now - used_at >= used_ms) {
      used = used_next;
      used_next = fb.offered_kbps;
      used_at = fb.now;
    }
    used = std::max<double>(used, fb.offered_kbps);
  }

  double rate_controller_t::used_cap(uint64_t now) const {
    if (used <= 0) {
      return limit;
    }
    // 真的順順送到過、之後也沒塞過的量不用退：家裡的網路從桌面回到遊戲時一開始就是清楚的
    const double safe = !ever_down || now - last_down > carried_calm_ms ? carried : 0;
    return std::max({used * used_room, free_kbps, safe});
  }

  bool rate_controller_t::climbing() const {
    return adaptive && ((!ever_down && current < limit * 0.95) || (used > 0 && current < limit * 0.95 && current >= std::max(used * used_room, free_kbps) * 0.999));
  }

  void rate_controller_t::note_jam(const feedback_t &fb) {
    if (fb.delivered_kbps) {
      jams.push_back({fb.now, std::min<double>(*fb.delivered_kbps, current)});
    }
  }

  void rate_controller_t::note_dip(const feedback_t &fb) {
    while (!dips.empty() && fb.now - dips.front().now > dip_ms) {
      dips.pop_front();
    }
    if (!fb.delivered_kbps || current < *fb.delivered_kbps * dip_over || (ever_down && fb.now - last_down < dip_settle_ms)) {
      return;  // 同一次塞住的第二刀不算
    }
    dips.push_back({fb.now, static_cast<double>(*fb.delivered_kbps)});
    const bool again = stay_for > 0 && fb.now < stay_until + dip_ms;
    if (dips.size() < 2 && !again) {
      stay_for = 0;
      return;
    }
    stay_for = again ? std::min(stay_for * 2, stay_max_ms) : stay_ms;
    stay_until = fb.now + stay_for;
  }

  double rate_controller_t::stay_cap(uint64_t now) const {
    if (now >= stay_until || dips.empty()) {
      return limit;
    }
    double sum = 0;
    for (const auto &d : dips) {
      sum += d.kbps;
    }
    const double typical = sum / static_cast<double>(dips.size());
    return typical < proven * stay_least ? limit : std::max(typical * jam_near, current);
  }

  double rate_controller_t::jam_cap() const {
    if (jams.size() < 2) {
      return limit;  // 只塞過一次可能是一時的，照原本的步伐
    }
    double sum = 0;
    for (const auto &j : jams) {
      sum += j.kbps;
    }
    const double typical = sum / static_cast<double>(jams.size());
    // 比這條路順順送過的一半還低：弱訊號那一段塞的，出來之後要很快回去
    return typical < proven / 2 ? limit : typical * jam_near;
  }

  void rate_controller_t::on_feedback(const feedback_t &fb) {
    note_used(fb);
    while (!jams.empty() && fb.now - jams.front().now > jam_ms) {
      jams.pop_front();
    }
    const bool lossy = fb.loss_permille > loss_limit_permille;
    if (lossy) {
      if (!lossy_at || fb.now - lossy_at > loss_gap_ms) {
        burst = {fb.now, current, fb.now - probed_at >= loss_blame_ms};
      }
      lossy_at = fb.now;
    }
    if (fb.delay_ms) {
      base.add(fb.now, *fb.delay_ms);
      queue_delay = std::max<int64_t>(*fb.delay_ms - base.get(fb.now, static_cast<int64_t>(3 * noise())).value_or(*fb.delay_ms), 0);
    } else {
      queue_delay = 0;
    }
    const bool over = queue_delay > queue_limit_ms + slack();
    if (over && fb.delivered_kbps && !dips.empty() && fb.now - dips.back().now < dip_settle_ms) {
      // 剛塞住時「最近一秒送到的」還混著塞之前的量；一直塞著的時候送到的才是線路當時的寬度
      dips.back().kbps = std::min<double>(dips.back().kbps, *fb.delivered_kbps);
    }
    if (fb.advanced && (fb.delay_ms || (fb.drained && fb.flowing))) {
      // 畫面在動、送出去的又都收到了＝沒有排隊。區網的來回不到一格，回報到的時候下一幀多半還沒送，幾乎都是這一種；
      // 不當樣本的話，最好的線路反而永遠湊不到「確認沒有排隊」
      recent.push_back({fb.now, queue_delay});
    }
    if (fb.delay_ms && fb.advanced) {
      note_sample(fb);
    }
    if (fb.advanced && (fb.delay_ms || fb.flowing)) {
      evidence_at = fb.now;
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
    } else if (!fb.advanced) {
      // 整條停住（換基地台、等重傳）：之後一次補齊的那一筆很久，但不是塞住。重新算起
      if (over_since) {
        over_since = fb.now;
      }
    } else if (!shrinking) {
      if (!over_since) {
        over_since = fb.now;
      }
      congested = fb.now - *over_since >= confirm_ms;
    }
    if (!adaptive) {
      return;
    }
    // 只在有新樣本時判斷：時間一直走、樣本沒有進來的時候，手上的樣本說明不了現在
    if (fb.delay_ms && fb.advanced && accept_new_path(fb.now)) {
      return;
    }
    const auto lasting = standing(fb.now) - slack();
    if (congested || lossy) {
      good_since = fb.now;
      if (!ever_down || fb.now - last_down >= 1000) {
        double factor = 0.8;
        // 送出的比送到的多很多，送到的量才等於線路的頻寬；差不多時它只是畫面內容的量
        if (queue_delay > severe_queue_ms && fb.delivered_kbps && fb.offered_kbps > *fb.delivered_kbps * 1.2) {
          // 頻寬一下子掉很多：一次 ×0.8 要好幾秒才追得上，這段時間畫面都是卡的。留兩成讓排隊的資料消化掉。
          factor = std::clamp(*fb.delivered_kbps * 0.8 / current, 0.4, 0.8);
        }
        const bool only_loss = lossy && !congested && lasting <= standing_limit_ms && burst.innocent;
        if (congested) {
          note_jam(fb);
          note_dip(fb);
        }
        back_off(fb.now, factor);
        if (lossy) {
          before.reset();  // 掉封包是真的，這一步不能當成誤會還原
          if (lasting <= standing_limit_ms && fb.now - last_raise >= raise_blame_ms && fb.now - probed_at >= loss_blame_ms) {
            ceiling = 0;  // 沒有排隊、最近也沒有往上調：換基地台掉了一批，不是線路只有這麼寬
          }
          if (only_loss && fb.now - burst.at <= loss_burst_ms) {
            burst.innocent = true;
            probe_to = std::min(burst.from, limit);  // 掉完就看著排隊走回去，不必從谷底慢慢爬
          }
        }
      }
      return;
    }
    if (lasting > standing_limit_ms && !shrinking && fb.advanced) {
      good_since = fb.now;
      if (!ever_down || fb.now - last_down >= standing_window_ms) {
        note_jam(fb);
        back_off(fb.now, 0.88);
      }
      return;
    }
    if (over || lasting > standing_hold_ms || (applied > 0 && applied < current * 0.94)) {
      return;  // 還不確定，或 host 還沒跟上（它會合併太密的調升）：先不動
    }
    if (!standing_known(fb.now) && queue_delay - slack() > standing_limit_ms) {
      return;  // 回報太疏，湊不到一秒兩筆：看不出是不是一直排著，但也不能當成沒有排隊往上調
    }
    if (standing_known(fb.now)) {
      before.reset();
    }
    if (fb.delivered_kbps && queue_delay <= standing_hold_ms && lasting <= standing_hold_ms) {
      if (const double got = std::min<double>(*fb.delivered_kbps, current); got >= carried || fb.now - carried_at > proven_ms) {
        carried = got;
        carried_at = fb.now;
      }
    }
    const double cap = std::min(used_cap(fb.now), stay_cap(fb.now));
    if (current <= cap) {
      spare_since.reset();
    } else if (!spare_since) {
      spare_since = fb.now;
    } else if (fb.now - *spare_since >= idle_ms) {
      // 用不到的那一截沒有驗過：退回來，畫面真的動起來再走回去。只記真的送到過的量。畫面完全不動時也要退
      probe_to = std::max(probe_to, std::min(carried * 0.85, jam_cap()));
      remembered = std::max(remembered, carried);
      current = cap;
      good_since = fb.now;
      spare_since.reset();
    }
    if (current >= cap && cap < limit && carried < cap) {
      ramp = !ever_down || fb.now - last_down > carried_calm_ms;
    }
    if (fb.now - evidence_at > evidence_ms) {
      return;
    }
    if (current >= cap) {
      return;
    }
    probe_to = std::min(probe_to, limit);  // 主機的上限可能之後才知道
    if (probe_to > current && standing_known(fb.now)) {
      // 開場走回上次的能力：每一步都要看到新的樣本沒有排隊。沒有樣本時照下面一般的步伐
      if (fb.now - good_since >= probe_every_ms) {
        current = std::min({current * probe_step, probe_to, cap});
        learned = true;
        good_since = probed_at = fb.now;
        raise_wait = current >= probe_to ? recover_wait_ms : raise_wait;
      }
      return;
    }
    if (fb.now - good_since >= (ramp && standing_known(fb.now) ? probe_every_ms : raise_wait)) {
      // 一直很順就越調越快（5、8、11、14%），不然從谷底爬回來要好幾分鐘；快到上次塞住的地方時改成小步試探
      // 停在用量決定的地方、這條路最近也沒塞過：畫面動起來時走快一點，不然開始玩之後要糊將近一分鐘
      double step = ramp ? 0.14 : std::min(0.05 + 0.03 * raises, 0.14);
      if (current >= proven || fb.now - proven_at > proven_ms) {
        proven = current;
        proven_at = fb.now;
      }
      if (current > ceiling * ceiling_passed) {
        ceiling = 0;  // 已經比上次塞住的地方高一截還是沒有排隊：線路變寬了
      }
      if (ceiling > 0 && fb.now - last_down < ceiling_ms && current * (1 + step) > ceiling * 0.92) {
        step = 0.05;
        // 上次就是在這裡塞住的：停久一點再試，不要每十秒塞一次。比這條路順順送過的一半還低時是暫時訊號差，越低越早再試。
        // 不可以拿上限比：直連的上限常是線路的好幾倍，那樣穩定的線路會每十幾秒試一次、每次都多排隊
        const double part = std::min(2 * ceiling / std::max(proven, 1.0), 1.0);
        const double hold = std::max(static_cast<double>(ceiling_ms) / 2 * part * part, static_cast<double>(ceiling_hold_min_ms));
        if (current * (1 + step) > ceiling * 0.98 && static_cast<double>(fb.now - last_down) < hold) {
          return;
        }
      } else {
        ++raises;
      }
      if (std::all_of(jams.begin(), jams.end(), [this](const jam_t &j) {
            return current > j.kbps * jam_passed;
          })) {
        jams.clear();
      }
      if (current * (1 + step) > jam_cap()) {
        step = std::min(step, jam_step);
      }
      current = std::min({current * (1 + step), limit, cap});
      learned = true;
      good_since = last_raise = fb.now;
      raise_wait = raise_every_ms;
    }
  }

  bool rate_controller_t::standing_known(uint64_t now) const {
    return recent.size() >= 2 && now - recent.front().now >= standing_window_ms * 3 / 5;
  }

  int64_t rate_controller_t::standing(uint64_t now) const {
    // 樣本不夠就當作沒有：TCP 掉一個封包會停一下，那不是線路不夠
    if (!standing_known(now)) {
      return 0;
    }
    return std::min_element(recent.begin(), recent.end(), [](const auto &a, const auto &b) {
             return a.queue < b.queue;
           })
      ->queue;
  }

  void rate_controller_t::back_off(uint64_t now, double factor) {
    if (!before) {
      before = {current, ceiling, ceiling_ms, last_down, ever_down, remembered, learned};
      worst_delay = levels.empty() ? 0 : levels.back().delay;
    }
    probe_to = 0;
    burst.innocent = false;
    ramp = false;
    carried = 0;
    carried_at = now;
    remembered = 0;
    learned = true;
    // 又在差不多的地方塞住：線路就是這麼寬，記久一點。抖動大時不算：可能只是看錯，記久了會越記越低
    const bool same_place = ceiling > 0 && current > ceiling * 0.85 && current < ceiling * 1.15 && noise() < calm_wobble_ms / 2;
    if (ever_down && now - last_down > 3000) {
      ceiling_ms = same_place ? std::min(ceiling_ms * 2, ceiling_memory_max_ms) : ceiling_memory_ms;
    }
    ceiling = current;
    if (current <= lowest) {
      // §REVIEW-1223 R2 M4：已經降到底還塞：是訊號差，不是「這條線路就這麼寬」。記下來的話，線路好了還會停在最低好幾分鐘
      ceiling = 0;
      ceiling_ms = ceiling_memory_ms;
    }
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
    if (requested == current && now - requested_at < retry_wait) {
      return std::nullopt;
    }
    requested = applied = current;
    requested_at = now;
    return current_kbps();
  }

  void direct_memory_t::attach(uint64_t now, std::string_view who, std::string_view where, int from_kbps) {
    const bool again = !device.empty() && who == device && now - seen_at <= recent_ms;
    const bool moved = again && !where.empty() && !network.empty() && where != network;
    if (moved) {
      value = 0;
      own = true;  // 頁面帶來的也是在原本的網路記的
    } else if (!again || !own) {
      value = from_kbps;
      own = false;
    }
    device = who;
    if (!again || !where.empty()) {
      network = where;
    }
    seen_at = now;
    entered = false;
  }

  void direct_memory_t::seen(uint64_t now) {
    seen_at = now;
  }

  void direct_memory_t::on_enter(uint64_t now) {
    entered = true;
    unsettled_at = now;
  }

  void direct_memory_t::on_leave(uint64_t now, int kbps) {
    seen_at = now;
    entered = false;  // 之後在入口降的不算：多半是入口自己比較窄
    if (now - unsettled_at < settled_ms) {
      value = 0;
    } else if (kbps > 0) {
      value = kbps;
    } else {
      return;  // 整段都沒有動靜，或碼率是固定的：什麼都沒學到
    }
    own = true;
  }

  void direct_memory_t::on_lowered(uint64_t now) {
    if (!entered) {
      return;
    }
    value = 0;
    own = true;
    unsettled_at = now;
  }

  void rtc_retry_t::on_active(uint64_t now) {
    active_at = now;
    failures = 0;
  }

  uint64_t rtc_retry_t::on_dropped(uint64_t now, bool never_connected) {
    const bool settled = active_at && now - *active_at >= settled_ms;
    active_at.reset();
    if (settled) {
      quick = 0;
    }
    if ((never_connected || settled) && quick < quick_tries) {
      ++quick;
      return quick_ms;
    }
    const auto wait = std::min(first_ms << std::min(failures, 6), longest_ms);
    ++failures;
    return wait;
  }

  void frame_rule_t::start(uint64_t now, int width, int height, int fps, double scale) {
    *this = {};
    settle(now);
    pixels = static_cast<double>(width) * height * scale;
    full = current = fps;
    enabled = pixels > 0 && fps > 0;
  }

  void frame_rule_t::settle(uint64_t now) {
    settled_at = now + settle_ms;
  }

  void frame_rule_t::disable() {
    reset();
    enabled = false;
  }

  int frame_rule_t::reset() {
    changed_at.reset();
    low_since.reset();
    high_since.reset();
    return current = full;
  }

  int frame_rule_t::update(uint64_t now, int kbps, int limit_kbps, bool climbing) {
    if (!enabled) {
      return current;
    }
    const auto bits = [this](double rate, int fps) {
      return rate * 1000 / (pixels * fps);
    };
    const auto lasting = [now](std::optional<uint64_t> &since, bool is, uint64_t ms) {
      if (!is) {
        since.reset();
        return false;
      }
      since = since.value_or(now);
      return now - *since >= ms;
    };
    // 上限本來就低的（高更新率時自動的上限不跟著張數加）：離上限不遠就是線路撐得起，不可以整場只剩一半
    const auto scarce = [&](int fps) {
      return std::min(lower_bits, bits(limit_kbps * 0.8, fps));
    };
    const double enough = std::max(std::min(raise_bits, bits(limit_kbps * 0.95, current * 2)), scarce(current * 2) * 1.1);
    const bool lower = lasting(low_since, !climbing && now >= settled_at && current % 2 == 0 && current / 2 >= min_fps && bits(kbps, current) < scarce(current), lower_after_ms);
    const bool raise = lasting(high_since, current < full && bits(kbps, current * 2) > enough, raise_after_ms);
    if ((!lower && !raise) || (changed_at && now - *changed_at < dwell_ms)) {
      return current;
    }
    current = lower ? current / 2 : current * 2;
    changed_at = now;
    low_since.reset();
    high_since.reset();
    return current;
  }

  void report_summary_t::on_report(uint16_t highest_seq, int32_t cumulative_lost, uint32_t jitter, std::optional<int> rtt_ms) {
    if (!begin) {
      begin = last = {highest_seq, cumulative_lost};
    }
    if (const auto step = static_cast<int16_t>(highest_seq - last.seq); step > 0) {
      packets += static_cast<uint32_t>(step);
      last.seq = highest_seq;
    }
    last.lost = cumulative_lost;
    jitter_sum += jitter;
    ++reports;
    if (rtt_ms) {
      rtt_sum += *rtt_ms;
      ++rtts;
    }
  }

  report_summary_t::summary_t report_summary_t::take() {
    summary_t s;
    if (packets > 0) {
      s.loss_permille = static_cast<int>(std::max<int64_t>(static_cast<int64_t>(last.lost) - begin->lost, 0) * 1000 / packets);
    }
    if (reports > 0) {
      s.jitter_ms = static_cast<int>(jitter_sum / reports / 90);
    }
    if (rtts > 0) {
      s.rtt_ms = static_cast<int>(rtt_sum / rtts);
    }
    if (begin) {
      begin = last;
    }
    packets = 0;
    jitter_sum = rtt_sum = 0;
    reports = rtts = 0;
    return s;
  }

  size_t ws_video_window_bytes(int kbps, int min_rtt_ms) {
    if (kbps <= 0 || min_rtt_ms <= 0) {
      return ws_video_window_unknown;
    }
    // kbps × ms ÷ 8 ＝ 位元組；兩倍留給關鍵幀與碼率往上爬
    const uint64_t twice = static_cast<uint64_t>(kbps) * static_cast<uint64_t>(min_rtt_ms) / 4;
    return static_cast<size_t>(std::clamp<uint64_t>(twice, ws_video_window_floor, ws_video_window_max));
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
