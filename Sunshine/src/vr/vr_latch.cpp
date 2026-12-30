/**
 * @file src/vr/vr_latch.cpp
 * @brief VipleStream 2.0 §VR（M4a R3）：LATCH 相位回授的頻率鎖控制器，見 vr_latch.h。
 */
#include "vr_latch.h"

#include <algorithm>
#include <cmath>

namespace vr::latch {

  namespace {
    // 相位運算（單位都是 µs）
    /// 折到 [−period/2, period/2)
    double wrap_half(double x, double period) {
      x = std::fmod(x + period / 2, period);
      if (x < 0) {
        x += period;
      }
      return x - period / 2;
    }

    /// 折到 [0, period)
    double wrap_pos(double x, double period) {
      x = std::fmod(x, period);
      if (x < 0) {
        x += period;
      }
      return x < period ? x : 0.0;  // 極小的負值加上 period 會捨入成 period 本身
    }

    /// 已排序的 n 筆的中位數（偶數筆取中間兩筆的平均）
    double median_sorted(const double *v, std::size_t n) {
      if (n == 0) {
        return 0.0;
      }
      return (n % 2) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
    }

  }  // namespace

  circ_stat_t circ_median(const double *xs, std::size_t n, double period_us) {
    circ_stat_t out;
    if (xs == nullptr || n == 0 || !(period_us > 0)) {
      return out;
    }
    n = std::min(n, controller_t::kBufMax);  // 控制器最多留這麼多筆；多的不看
    // 參考點：到其他樣本的環狀距離總和最小的那一筆（同分取先出現的）
    std::size_t ref = 0;
    double ref_sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
      double sum = 0;
      for (std::size_t j = 0; j < n; ++j) {
        sum += std::abs(wrap_half(xs[j] - xs[i], period_us));
      }
      if (i == 0 || sum < ref_sum) {
        ref = i;
        ref_sum = sum;
      }
    }
    std::array<double, controller_t::kBufMax> u {};
    for (std::size_t i = 0; i < n; ++i) {
      u[i] = wrap_half(xs[i] - xs[ref], period_us);
    }
    std::sort(u.begin(), u.begin() + (std::ptrdiff_t) n);
    out.center_us = wrap_pos(xs[ref] + median_sorted(u.data(), n), period_us);
    for (std::size_t i = 0; i < n; ++i) {
      u[i] = std::abs(wrap_half(xs[i] - out.center_us, period_us));
    }
    std::sort(u.begin(), u.begin() + (std::ptrdiff_t) n);
    out.mad_us = median_sorted(u.data(), n);
    return out;
  }

  void controller_t::configure(int target_pct, uint32_t host_period_ns, const options_t &options) {
    target_pct_ = std::clamp(target_pct, kTargetPctMin, kTargetPctMax);
    host_period_ns_ = host_period_ns >= 5'000'000 && host_period_ns <= 50'000'000 ? host_period_ns : 0;
    options_ = options;
    options_.step_ppm = std::clamp(options_.step_ppm, kStepPpmMin, kStepPpmMax);
  }

  void controller_t::reset() {
    const auto pct = target_pct_;
    const auto host = host_period_ns_;
    const auto options = options_;
    *this = controller_t {};
    target_pct_ = pct;
    host_period_ns_ = host;
    options_ = options;
  }

  double controller_t::modulus_us() const {
    uint32_t p = period_ns_;
    if (host_period_ns_ != 0 && host_period_ns_ < p) {
      p = host_period_ns_;
    }
    return (double) p / 1000.0;
  }

  double controller_t::target_v2_us() const {
    return modulus_us() * (double) target_pct_ / 100.0;
  }

  void controller_t::fill_observability(result_t &r) const {
    r.integral_ppm = integral_;
    r.refills = refills_;
    r.slips = slips_;
    r.dropped = dropped_;
    r.suspects = suspects_;
    r.sample = sample_;
    r.coh_frozen = coh_frozen_;
    r.period_jumps = period_jumps_;
    // log 的欄位：slackEma＝目標＋誤差（誤差＝環狀中位數到目標的最短路徑，方向鎖存之後）
    r.target_us = target_v2_us();
    r.err_us = have_ema_ ? ema_ : 0.0;
    r.slack_ema_us = r.target_us + r.err_us;
  }

  void controller_t::count_slip(double slack_us, double period_us) {
    if (have_prev_slack_ && std::abs(slack_us - prev_slack_us_) > kSlipPeriods * period_us) {
      ++slips_;
    }
    prev_slack_us_ = slack_us;
    have_prev_slack_ = true;
  }

  result_t controller_t::decide(int64_t now_ns, int32_t ppm) {
    result_t r;
    r.ppm = ppm;
    const bool changed = std::abs(ppm - sent_ppm_) >= kMinDelta;
    const bool due = !sent_once_ || now_ns - last_sent_ns_ >= kRefreshNs;
    if (changed || due) {
      r.update = true;
      sent_ppm_ = ppm;
      sent_once_ = true;
      last_sent_ns_ = now_ns;
    }
    fill_observability(r);
    return r;
  }

  result_t controller_t::on_latch(int32_t slack_us, uint32_t display_period_ns, int64_t now_ns, uint32_t frame_id, sample_e sample) {
    const bool dup_frame = have_frame_ && frame_id == last_frame_id_;
    bool period_reset = false;
    uint32_t period_old_ns = 0;
    uint32_t period_new_ns = 0;
    double period_prev_integ = 0;

    // 顯示週期只接受 5 ms～50 ms（200～20 Hz）；其他值沿用上次
    if (display_period_ns >= 5'000'000 && display_period_ns <= 50'000'000) {
      if (!have_period_) {
        period_ns_ = display_period_ns;
        have_period_ = true;
      } else if (!dup_frame) {
        // 單筆跳動（例如漏格）不可清空狀態；連續 kPeriodChangeConfirm 筆且彼此相差 ≤ 2% 才算換更新率
        const bool differs = std::abs((double) display_period_ns - (double) period_ns_) > kPeriodChange * (double) period_ns_;
        if (!differs) {
          pending_period_n_ = 0;
          pending_period_min_ns_ = 0;
          pending_period_max_ns_ = 0;
          period_ns_ = display_period_ns;
        } else {
          if (pending_period_n_ > 0) {
            const uint32_t lo = std::min(pending_period_min_ns_, display_period_ns);
            const uint32_t hi = std::max(pending_period_max_ns_, display_period_ns);
            if ((double) (hi - lo) <= kPeriodChange * (double) hi) {
              pending_period_min_ns_ = lo;
              pending_period_max_ns_ = hi;
              ++pending_period_n_;
            } else {
              pending_period_n_ = 1;
              pending_period_min_ns_ = display_period_ns;
              pending_period_max_ns_ = display_period_ns;
            }
          } else {
            pending_period_n_ = 1;
            pending_period_min_ns_ = display_period_ns;
            pending_period_max_ns_ = display_period_ns;
          }
          if (pending_period_n_ < kPeriodChangeConfirm) {
            // 還沒確認換更新率前跳過這一筆的相位更新，避免異常週期對應的 slack 毒化 EMA／積分或誤發 burst
            ++period_jumps_;
            last_latch_ns_ = now_ns;
            have_frame_ = true;
            last_frame_id_ = frame_id;
            have_prev_slack_ = false;
            return hold();
          }
          pending_period_n_ = 0;
          pending_period_min_ns_ = 0;
          pending_period_max_ns_ = 0;
          // 換更新率（例如 120→90 Hz）時舊的誤差與積分都不再適用
          // §VR-LATCH-ONTIME：影像一直沒趕上格線時 have_ema_ 也是 false，但這個顯示週期收過 LATCH——換更新率照樣要重來
          if (have_ema_ || suspect_since_ns_ != 0) {
            period_reset = true;
            period_old_ns = period_ns_;
            period_new_ns = display_period_ns;
            period_prev_integ = integral_;
            have_ema_ = false;
            clear_phase_samples();
            integral_ = 0;
            have_prev_slack_ = false;
            coh_n_ = 0;
            // §VR-LATCH-V2-ACQ：換更新率＝新的開場，一次對準重新開放
            reopen_acquire();
          }
          period_ns_ = display_period_ns;
        }
      }
    }

    // 過場期（連續 unknown ≥ 2 s）結束、首度出現 host 判定（clean 或 suspect）時重置
    bool intro_reset = false;
    double intro_prev_integ = 0;
    if (!dup_frame || sample == sample_e::suspect) {
      if (sample == sample_e::unknown) {
        if (!have_unknown_since_) {
          have_unknown_since_ = true;
          unknown_since_ns_ = now_ns;
        }
      } else if (have_unknown_since_) {
        const int64_t unknown_dur = now_ns - unknown_since_ns_;
        have_unknown_since_ = false;
        unknown_since_ns_ = 0;
        if (unknown_dur >= kUnknownIntroNs) {
          intro_reset = true;
          intro_prev_integ = integral_;
          integral_ = 0;
          have_ema_ = false;
          clear_phase_samples();
          coh_n_ = 0;
          have_prev_slack_ = false;
          reopen_acquire();
        }
      }
    }

    // §VR-LATCH-ONTIME：client 重送的上一筆（同一個 frameId）不改判定
    result_t r;
    if (sample == sample_e::suspect) {
      r = on_suspect(now_ns, frame_id);
    } else {
      if (!dup_frame) {
        end_suspect(now_ns);
        sample_ = sample;
      }
      r = on_latch_v2(slack_us, now_ns, frame_id);
    }
    if (intro_reset) {
      r.intro_reset = true;
      r.intro_reset_prev_integ = intro_prev_integ;
    }
    if (period_reset) {
      r.period_reset = true;
      r.period_reset_old_ns = period_old_ns;
      r.period_reset_new_ns = period_new_ns;
      r.period_reset_prev_integ = period_prev_integ;
    }
    return r;
  }

  // ── §VR-LATCH-ONTIME ─────────────────────────────────────────────────

  void controller_t::reopen_acquire() {
    acq_done_ = false;
    acq_open_ns_ = 0;
    acq_ok_since_ns_ = 0;
    acq_last_sgn_ = 0;
    acq_reversals_ = 0;
  }

  bool controller_t::integral_trusted(double err_us, double period_us) {
    if (sample_ != sample_e::clean) {
      return true;  // 沒有 host 的判定：照原本的做法
    }
    const double a = 6.283185307179586 * err_us / period_us;
    coh_[coh_head_] = {(float) std::cos(a), (float) std::sin(a)};
    coh_head_ = (coh_head_ + 1) % kCohN;
    coh_n_ = std::min(coh_n_ + 1, kCohN);
    if (coh_n_ < kCohN) {
      return true;
    }
    double x = 0;
    double y = 0;
    for (const auto &v : coh_) {
      x += v[0];
      y += v[1];
    }
    return std::hypot(x, y) >= kCohMin * (double) kCohN;
  }

  result_t controller_t::on_suspect(int64_t now_ns, uint32_t frame_id) {
    sample_ = sample_e::suspect;
    ++suspects_;
    if (suspect_since_ns_ == 0) {
      suspect_since_ns_ = now_ns;
    }
    if (now_ns - suspect_since_ns_ >= kSuspectHoldNs) {
      refill_pending_ = false;  // 排定的補緩衝等不到可用的樣本，過期了
      return on_hold(now_ns, frame_id);  // 輸出只留積分，積分不動
    }
    // 偶爾掉一拍：當作這一筆沒來。時刻照記，on_idle() 才不會當成 LATCH 停了、下一筆的積分 dt 也是正常的間隔
    last_latch_ns_ = now_ns;
    have_frame_ = true;
    last_frame_id_ = frame_id;
    have_prev_slack_ = false;
    return hold();
  }

  void controller_t::end_suspect(int64_t now_ns) {
    if (suspect_since_ns_ == 0) {
      return;
    }
    const int64_t blind = now_ns - suspect_since_ns_;
    suspect_since_ns_ = 0;
    if (blind >= kSuspectHoldNs) {
      coh_n_ = 0;
      clear_phase_samples();  // 隔這麼久的樣本不和新的一起取中位數
    }
    if (blind >= kSuspectReopenNs) {
      reopen_acquire();
    }
  }

  result_t controller_t::on_latch_v2(int32_t slack_us, int64_t now_ns, uint32_t frame_id) {
    // §VR-BUFFER-REFILL：補緩衝的 burst 還在走（或剛走完，管線裡還有舊節拍的幀）：不取樣本、不寫 pacing（寫了 bridge 會把
    // burst 取消）。時刻與 frameId 照記——on_idle() 才不會把盲區當成 LATCH 停了，盲區後第一筆的積分 dt 也是正常的間隔
    if (now_ns < refill_blind_until_ns_) {
      last_latch_ns_ = now_ns;
      have_frame_ = true;
      last_frame_id_ = frame_id;
      have_prev_slack_ = false;  // 相位滑移只比相鄰兩筆量測；隔著 burst 的兩筆不比
      return hold();
    }
    // client 沒有新幀時每 100 ms 重送上一筆（同一個 frameId）：不是新的相位量測
    if (have_frame_ && frame_id == last_frame_id_) {
      ++dropped_;
      result_t r;
      r.ppm = sent_ppm_;
      fill_observability(r);
      return r;
    }
    have_frame_ = true;
    last_frame_id_ = frame_id;
    // §VR-BUFFER-REFILL：排定的補緩衝在這一則新幀的 LATCH 發出（session 每秒看一次 CLIENT_TIMING，這裡最多晚 100 ms）
    if (refill_pending_) {
      refill_pending_ = false;
      last_latch_ns_ = now_ns;
      return start_refill(now_ns);
    }

    const double period_us = modulus_us();
    const double s = (double) slack_us;
    if (std::abs(s) > kOutlierPeriods * period_us) {
      ++dropped_;
      result_t r;
      r.ppm = sent_ppm_;
      fill_observability(r);
      return r;
    }
    count_slip(s, period_us);

    const double dt_s = last_latch_ns_ > 0 ? std::clamp((double) (now_ns - last_latch_ns_) / 1e9, 0.0, 1.0) : 0.1;
    last_latch_ns_ = now_ns;
    ++count_;

    // slack 是取模一個週期的相位：晚到 δ 的幀被量成 T−δ（協定仍允許負值，取模之後也是 T−δ）。各筆各自折返再平均會被那些剛錯過 latch
    // 的樣本拉到假的平衡點（見標頭），所以改用環狀中位數；單筆的 e 只給 integral_trusted()（相位一致性）
    const double target_us = target_v2_us();
    const double phase_us = wrap_pos(s, period_us);
    push_phase(phase_us);
    const double e = wrap_half(phase_us - target_us, period_us);

    // §VR-LATCH-V2-ACQ（2026-10-31，頭盔實測）：開場遊戲開始出幀後相位常差 2～3 ms，±200 ppm 每秒只移 0.2 ms，
    // 每場前 10～20 s client 都在重複／跳張。最近 kAcqN 筆一致地偏離目標超過 0.15 個週期就一次移到位
    bool acq_noisy_now = false;
    if (options_.acquire && !acq_done_) {
      if (acq_open_ns_ == 0) {
        acq_open_ns_ = now_ns;
      }
      if (buf_n_ >= kAcqN && now_ns >= acq_no_until_ns_ && can_step(now_ns)) {
        const auto cs = phase_center(kAcqN);
        const double med = wrap_half(cs.center_us - target_us, period_us);
        // 分散太大（host 還沒穩定出幀、或兩群樣本各一半）：相位不可信，交給 PI。門檻維持原本的嚴格程度（最大減最小 < T/3），不改成 MAD
        const bool coherent = phase_spread_us(kAcqN, cs.center_us, period_us) < 2.0 * kMadMaxFrac * period_us;
        if (coherent && std::abs(med) > kStepEnterFrac * period_us) {
          const int sgn = med > 0 ? 1 : -1;
          if (acq_last_sgn_ != 0 && sgn != acq_last_sgn_ && now_ns - acq_open_ns_ >= kAcqMinOpenNs) {
            ++acq_reversals_;
          }
          if (acq_reversals_ < kAcqMaxReversals) {
            acq_last_sgn_ = sgn;
            return start_acquire_v2(med, now_ns);
          }
          acq_done_ = true;
          acq_noisy_now = true;
        }
      }
    }

    // 誤差＝最近 kMedianN 筆的環狀中位數到目標的最短路徑（再過方向鎖存）；樣本不足時用現有的筆數
    // 2026-12-21 試過中位數之後再過 EMA（α＝0.2）來壓輸出的雜訊（ppm 標準差 52～129 → 41～83），頭盔上六場對照沒有比較好：
    // 雙卡全速晚到平均 4.6%（不平滑 5.4%）、雙卡半速 18.1%（10～12%）、單卡全速 1.0%（0.2%）。場次好壞跟著頭盔端的緩衝深度走，
    // 不是跟著這裡的雜訊走，所以不加。
    ema_ = track_error(target_us, period_us).err_us;
    have_ema_ = true;
    const double err = ema_;  // 正值：幀太早到 → 放慢（ppm > 0）

    // §VR-LATCH-V2-ACQ：開場滿 kAcqMinOpenNs、平滑誤差又連續 kAcqSettledNs 在進入門檻內 → 這個開場不再一次對準
    bool acq_closed_now = acq_noisy_now;
    if (options_.acquire && !acq_done_ && acq_open_ns_ != 0) {
      if (std::abs(err) <= kStepEnterFrac * period_us) {
        if (acq_ok_since_ns_ == 0) {
          acq_ok_since_ns_ = now_ns;
        }
        if (now_ns - acq_open_ns_ >= kAcqMinOpenNs && now_ns - acq_ok_since_ns_ >= kAcqSettledNs) {
          acq_done_ = true;
          acq_closed_now = true;
        }
      } else {
        acq_ok_since_ns_ = 0;
      }
    }

    // 條件式 anti-windup：輸出已經飽和、而且誤差同向時不再積分（飽和時照樣累加是鋸齒的成因之一）
    const double max = (double) VR_LATCH_PPM_MAX;
    const double prop = std::clamp(kKpV2 * err, -max, max);  // 只夾比例項，見 VR_LATCH_PPM_TOTAL_MAX
    const bool saturated_same = std::abs(prop) >= max;
    const bool trusted = integral_trusted(e, period_us);
    if (!saturated_same) {
      if (trusted) {
        integral_ = std::clamp(integral_ + kKiV2 * err * dt_s, -kIntegralMax, kIntegralMax);
      } else {
        ++coh_frozen_;
      }
    }
    const int32_t ppm = (int32_t) std::lround(prop + integral_);
    result_t r = decide(now_ns, ppm);
    if (acq_closed_now) {
      r.acq_closed = true;
      r.acq_noisy = acq_noisy_now;
      r.acq_open_s = (double) (now_ns - acq_open_ns_) / 1e9;
    }
    return r;
  }

  result_t controller_t::on_idle(int64_t now_ns) {
    if (now_ns < refill_blind_until_ns_) {
      return hold();  // §VR-BUFFER-REFILL：bridge 的 burst 還在走，寫 pacing 會把它取消
    }
    if (!sent_once_ || last_latch_ns_ == 0 || now_ns - last_latch_ns_ < kStaleNs) {
      result_t r;
      r.ppm = sent_ppm_;
      fill_observability(r);
      return r;
    }
    // 沒有新的相位資訊：每次 idle 把修正減半，最後回到 0（標稱週期）
    integral_ *= 0.5;
    int32_t ppm = sent_ppm_ / 2;
    if (std::abs(ppm) < kMinDelta) {
      ppm = 0;
      integral_ = 0;
    }
    have_ema_ = false;
    clear_phase_samples();
    have_prev_slack_ = false;
    have_unknown_since_ = false;
    unknown_since_ns_ = 0;
    return decide(now_ns, ppm);
  }

  result_t controller_t::on_hold(int64_t now_ns, uint32_t frame_id) {
    // §VR-FENCE-LATE：LATCH 還在來，只是這一筆不當相位量測。時刻與 frameId 照常記（理由見標頭）
    last_latch_ns_ = now_ns;
    have_frame_ = true;
    last_frame_id_ = frame_id;
    have_prev_slack_ = false;  // 相位滑移只比相鄰兩筆量測；隔著暫停的兩筆不比
    // 比例項拿掉，輸出只留積分；積分不動。過載旗標要看滿一段時間才設，設起來之前已經有幾筆過載的樣本
    // 進了控制器——本控制器的增益下 3 筆「晚 4 ms」就把輸出推到 ±200 ppm，而積分只動 2 ppm 上下。照原樣凍結的話，
    // 那個被帶偏的輸出會維持到過載結束（200 ppm＝每秒漂 0.2 ms）。誤差的平滑值也是髒的：作廢，恢復後從第一筆
    // 新樣本重新開始。
    have_ema_ = false;
    clear_phase_samples();
    // §VR-BUFFER-REFILL：補緩衝的盲區內不寫 pacing（bridge 的 burst 還在走，寫了會把它取消）
    return now_ns < refill_blind_until_ns_ ? hold() : decide(now_ns, (int32_t) std::lround(integral_));
  }

  // ── 相位樣本與追蹤誤差（開場對準與補緩衝共用）────────────────────────

  int64_t controller_t::stream_period_ns() const {
    return (host_period_ns_ != 0 ? (int64_t) host_period_ns_ : (int64_t) period_ns_) * stream_div_;
  }

  void controller_t::set_stream_div(int div) {
    div = div >= 1 && div <= 4 ? div : 1;
    if (div == stream_div_) {
      return;
    }
    stream_div_ = div;
    have_frame_ = false;  // 分頻變了，frameId 前進的速度不同：去重紀錄清掉重收
  }

  result_t controller_t::hold() const {
    result_t r;
    r.ppm = sent_ppm_;
    fill_observability(r);
    return r;
  }

  void controller_t::push_phase(double phase_us) {
    buf_[buf_head_] = phase_us;
    buf_head_ = (buf_head_ + 1) % kBufMax;
    buf_n_ = std::min(buf_n_ + 1, kBufMax);
  }

  circ_stat_t controller_t::phase_center(std::size_t last_n) const {
    const std::size_t n = std::min(last_n, buf_n_);
    std::array<double, kBufMax> xs {};
    for (std::size_t i = 0; i < n; ++i) {
      xs[i] = buf_[(buf_head_ + kBufMax - n + i) % kBufMax];  // 依時間順序（舊 → 新）
    }
    return circ_median(xs.data(), n, modulus_us());
  }

  double controller_t::phase_spread_us(std::size_t last_n, double center_us, double period_us) const {
    const std::size_t n = std::min(last_n, buf_n_);
    double lo = 0;
    double hi = 0;
    for (std::size_t i = 0; i < n; ++i) {
      const double d = wrap_half(buf_[(buf_head_ + kBufMax - n + i) % kBufMax] - center_us, period_us);
      lo = i == 0 ? d : std::min(lo, d);
      hi = i == 0 ? d : std::max(hi, d);
    }
    return hi - lo;
  }

  void controller_t::clear_phase_samples() {
    buf_n_ = 0;
    buf_head_ = 0;
    dir_ = 0;
  }

  controller_t::track_t controller_t::track_error(double target_us, double period_us) {
    track_t t;
    const auto cs = phase_center(kMedianN);
    t.center_us = cs.center_us;
    double e = wrap_half(cs.center_us - target_us, period_us);
    t.raw_us = e;

    // 方向鎖存：誤差靠近反相點（目標 ± T/2）時，一點雜訊就讓最短路徑的方向翻面；鎖住之後維持同一個方向走完。
    // 樣本未收滿或雙峰分散太大時不鎖方向，避免少數晚到樣本把主群推向反方向。
    const bool may_arm = buf_n_ >= kAcqN && phase_spread_us(kMedianN, cs.center_us, period_us) < 2.0 * kMadMaxFrac * period_us;
    if (dir_ == 0 && may_arm && std::abs(e) > kDirLatchFrac * period_us) {
      dir_ = e > 0 ? 1 : -1;
    }
    if (dir_ != 0) {
      if (std::abs(e) < kDirReleaseFrac * period_us) {
        dir_ = 0;
      } else if (e * dir_ < 0) {
        e += dir_ * period_us;
      }
    }
    t.err_us = e;
    return t;
  }

  // ── §VR-LATCH-V2-ACQ ─────────────────────────────────────────────────

  result_t controller_t::start_acquire_v2(double err_us, int64_t now_ns) {
    // 基準＝積分（學到的時鐘差），誤差 > 0＝影像太早到 → 週期暫時變長；走 |誤差|／step_ppm 這麼久
    const int32_t base = (int32_t) std::lround(integral_);
    const int sgn = err_us > 0 ? 1 : -1;
    const double step_ppm = (double) options_.step_ppm;
    const int64_t dur_us = std::min<int64_t>(std::llround(std::abs(err_us) * 1e6 / step_ppm), kStepMaxUs);

    result_t r;
    r.update = true;
    r.ppm = base;
    r.burst_ppm = base + sgn * options_.step_ppm;
    r.burst_us = (uint32_t) dur_us;
    r.step_why = kStepAcq;
    r.step_err_us = err_us;

    refill_blind_until_ns_ = now_ns + dur_us * 1000 + kSettleNs;
    acq_no_until_ns_ = refill_blind_until_ns_ + kStepGapNs;
    step_times_[steps_ % kStepsPerMin] = now_ns;
    ++steps_;
    // 移完之後的相位和之前的樣本無關：誤差的平滑值與樣本重來，積分不動
    coh_n_ = 0;
    have_ema_ = false;
    clear_phase_samples();
    have_prev_slack_ = false;
    // burst 結束時由 bridge 改回基準。「已送出」記成基準，例行重送排在盲區一結束
    sent_ppm_ = base;
    sent_once_ = true;
    last_sent_ns_ = refill_blind_until_ns_ - kRefreshNs;
    fill_observability(r);
    r.center_us = r.target_us + err_us;
    return r;
  }

  // ── §VR-BUFFER-REFILL ─────────────────────────────────────────────────

  bool controller_t::request_refill(int64_t now_ns) {
    if (!options_.refill || !have_ema_ || !sent_once_ || refill_pending_ || now_ns < refill_blind_until_ns_) {
      return false;
    }
    // §REVIEW-1111：burst 最長 kRefillMaxUs（bridge 的上限），最多把相位提前 kRefillMaxUs × kRefillPpm（9 ms）。
    // 要跨過上一格需要「串流週期 − 目標 slack」；比這個短（60 Hz、或半速時的 2 × 顯示週期）就跨不過去：多不出一張來補緩衝，相位卻被推到半路，
    // PI 把它當成「晚到」再往回拉幾秒，期間延遲多出約 9 ms、之後照樣跳一張。移不滿就不要做。
    const double max_move_us = (double) kRefillMaxUs * (double) kRefillPpm / 1e6;
    if ((double) stream_period_ns() / 1000.0 - target_v2_us() > max_move_us) {
      return false;
    }
    refill_pending_ = true;
    return true;
  }

  result_t controller_t::start_refill(int64_t now_ns) {
    // 基準＝目前送出的週期修正（PI 的輸出，含學到的時鐘差）。burst 期間週期再短 kRefillPpm，之後的幀一張比一張早到；
    // 走滿「一個串流週期 ÷ kRefillPpm」這麼久，相位剛好提前一整格（取模不變，PI 的狀態照舊可用），多出來的那一張補進
    // client 的緩衝。半速串流的串流週期是顯示週期的兩倍（stream_period_ns）
    const int32_t base = sent_ppm_;
    const double period_us = (double) stream_period_ns() / 1000.0;
    const int64_t dur_us = std::min<int64_t>(std::llround(period_us * 1e6 / (double) kRefillPpm), kRefillMaxUs);

    result_t r;
    r.update = true;
    r.ppm = base;
    r.burst_ppm = base - kRefillPpm;
    r.burst_us = (uint32_t) dur_us;
    r.step_why = kStepRefill;
    r.step_err_us = -(double) dur_us * (double) kRefillPpm / 1e6;  // 這次要移的量（負＝提前）

    refill_blind_until_ns_ = now_ns + dur_us * 1000 + kRefillSettleNs;
    ++refills_;
    // burst 結束時由 bridge 改回基準。「已送出」記成基準，例行重送排在盲區一結束（第二道保險）
    sent_ppm_ = base;
    sent_once_ = true;
    last_sent_ns_ = refill_blind_until_ns_ - kRefreshNs;
    fill_observability(r);
    return r;
  }

  bool refill_watch_t::on_report(uint32_t lag1_total, uint32_t lag0_total, int64_t now_ns) {
    if (!have_ || lag1_total < lag1_ || lag0_total < lag0_) {
      // 第一則、或累計值倒退（client 重建了影像管線）：從這一則重新起算
      have_ = true;
      lag1_ = lag1_total;
      lag0_ = lag0_total;
      d1_ = 0;
      d0_ = 0;
      empty_run_ = 0;
      return false;
    }
    d1_ = lag1_total - lag1_;
    d0_ = lag0_total - lag0_;
    lag1_ = lag1_total;
    lag0_ = lag0_total;
    const uint64_t shown = (uint64_t) d1_ + d0_;
    if (shown < kMinShown) {
      empty_run_ = 0;  // 影像停住、暖機，或沒開緩衝（兩個都是 0）
      return false;
    }
    if ((uint64_t) d1_ * 2 >= shown) {
      // 緩衝在：上一次補過的話算成功，退避回到最短（已經排到更後面的下一次也拉回來）
      empty_run_ = 0;
      backoff_ns_ = kBackoffMinNs;
      if (requests_ > 0) {
        next_ok_ns_ = std::min(next_ok_ns_, last_req_ns_ + kBackoffMinNs);
      }
      return false;
    }
    if ((uint64_t) d0_ * 10 < shown * 9) {
      empty_run_ = 0;  // 一半以上是最新那張、但不到九成：在吸收抖動，不是空著
      return false;
    }
    ++empty_run_;
    return empty_run_ >= kEmptyRun && now_ns >= next_ok_ns_;
  }

  void refill_watch_t::on_requested(int64_t now_ns) {
    ++requests_;
    empty_run_ = 0;
    last_req_ns_ = now_ns;
    next_ok_ns_ = now_ns + backoff_ns_;
    backoff_ns_ = std::min(backoff_ns_ * 2, kBackoffMaxNs);
  }

  bool controller_t::can_step(int64_t now_ns) const {
    if (!options_.acquire) {
      return false;
    }
    // 一次到位與補緩衝的盲區都過了才可以再步進（burst 還在 bridge 那邊走時不能疊）
    if (now_ns < refill_blind_until_ns_) {
      return false;
    }
    // 任何 60 s 內最多 kStepsPerMin 步
    const std::size_t stored = std::min<std::size_t>(steps_, kStepsPerMin);
    std::size_t recent = 0;
    for (std::size_t i = 0; i < stored; ++i) {
      if (now_ns - step_times_[i] < kStepWindowNs) {
        ++recent;
      }
    }
    return recent < kStepsPerMin;
  }

}  // namespace vr::latch
