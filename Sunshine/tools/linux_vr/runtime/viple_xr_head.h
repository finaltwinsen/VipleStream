// §VR-HEAD-SMOOTH（2026-12-26）：頭部位置的外插與接軌（規則見 docs/specs/linux_vr_backend.md §3.2／viple_xr_track.h）。
// 只依賴共享區版面與標準標頭：server、runtime、單元測試與探測程式都能各自 include，不拉進 OpenXR／平台層。
//
// 為什麼要有這份：舊的 runtime 對頭部位置只有等速外插，上限夾在 100 ms。外地線路的外插長度常在 77～100 ms
// 之間變，二次項（½·a·E²）跟著跳；上行停頓時 E 撞到 100 ms 上限，樣本補到以後位置一次跳回。這裡的公式把
// 上限放寬到 150 ms（120 ms 之後平滑收斂），有可信的加速度時補上二次項，並把相鄰兩幀因樣本替換造成的
// 位置落差用依外插長度調整的時間常數消掉。頭盔端重投影會校正轉動，位置沒有，所以只動位置。
#pragma once

#include "viple_xr_track.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace viple_xr {

  // 與 OpenXR 的 XrVector3f 同形狀；這裡不 include OpenXR 標頭
  struct HeadVec3 {
    float x = 0;
    float y = 0;
    float z = 0;
  };

  using HeadPos = HeadVec3;

  // 開關與新 server 都到齊才走新規則；否則整段照舊（輸出要與舊 predict_pose 的頭部逐位相同）
  inline bool head_smooth_on(const TrackShm &s) {
    return s.head_acc.writes == s.writes && (s.head_acc.flags & kHeadSmooth) != 0;
  }

  // 只留外插會用到的欄位（TrackShm 太大，快取與上一幀都不整份留存）
  struct head_sample_t {
    int64_t pose_time_ns = 0;
    uint64_t writes = 0;
    uint32_t sample_id = 0;
    uint16_t space_epoch = 0;
    float pos[3] {0, 0, 0};
    float rot[4] {0, 0, 0, 1};
    float lin_vel[3] {0, 0, 0};
    float ang_vel[3] {0, 0, 0};
    float acc[3] {0, 0, 0};
    float gain = 0;
    bool smooth = false;

    static head_sample_t from_track(const TrackShm &s) {
      head_sample_t h;
      h.pose_time_ns = s.pose_time_ns;
      h.writes = s.writes;
      h.sample_id = s.sample_id;
      h.space_epoch = s.space_epoch;
      for (int i = 0; i < 3; i++) {
        h.pos[i] = s.pose[0].pos[i];
        h.lin_vel[i] = s.pose[0].lin_vel[i];
        h.ang_vel[i] = s.pose[0].ang_vel[i];
        h.acc[i] = s.head_acc.lin[i];
      }
      for (int i = 0; i < 4; i++) {
        h.rot[i] = s.pose[0].rot[i];
      }
      h.gain = s.head_acc.gain;
      h.smooth = head_smooth_on(s);
      return h;
    }
  };

  inline constexpr double kHeadExtrapMin = -0.05;
  inline constexpr double kHeadTaperStart = 0.12;
  inline constexpr double kHeadTaperSpan = 0.03;
  inline constexpr double kHeadExtrapCap = 0.15;
  inline constexpr double kHeadQuadCap = 0.12;
  inline constexpr double kHeadAvgTau = 1.0;
  inline constexpr double kHeadTauMax = 0.05;
  inline constexpr double kHeadTauMinAvg = 0.035;
  inline constexpr double kHeadTauFullAvg = 0.070;
  inline constexpr double kHeadMinTau = 0.001;
  inline constexpr double kHeadMaxStepGap = 0.25;
  inline constexpr double kHeadMaxOff = 0.30;

  namespace detail {
    inline double head_clamp_unit(double v) {
      return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
    }

    inline HeadVec3 head_pos_fields(const float pos[3], const float vel[3], const float acc[3], float gain, int64_t pose_time_ns, int64_t t_ns) {
      const double raw_e = ((double) t_ns - (double) pose_time_ns) * 1e-9;
      // 時刻不知道（0）就不外插，跟舊的 predict_pose 一樣；不擋的話會當成樣本舊到底、一路外插到上限
      const bool time_ok = t_ns > 0 && pose_time_ns > 0 && std::isfinite(raw_e);
      const double e = time_ok ? std::max(raw_e, kHeadExtrapMin) : 0.0;
      double ec = e;
      if (e > kHeadTaperStart) {
        ec = kHeadTaperStart + kHeadTaperSpan * (1.0 - std::exp(-(e - kHeadTaperStart) / kHeadTaperSpan));
        if (ec > kHeadExtrapCap) ec = kHeadExtrapCap;
      }
      // 加速度或時刻不是有限值：當作沒有加速度（gain＝0）；gain 夾在 0～1
      bool acc_ok = time_ok && std::isfinite(gain);
      for (int i = 0; i < 3 && acc_ok; i++) acc_ok = std::isfinite(acc[i]);
      const float g = acc_ok ? (float) head_clamp_unit((double) gain) : 0.0f;
      const float ef = (float) ec;
      HeadVec3 r;
      if (!(g > 0.0f)) {
        // 這一支與舊 predict_pose 的算式、精度順序相同（e ≤ 0.12 時 ef 就是舊的 dt；負向下限相同）
        r.x = pos[0] + vel[0] * ef;
        r.y = pos[1] + vel[1] * ef;
        r.z = pos[2] + vel[2] * ef;
      } else {
        const double qd = ec < kHeadQuadCap ? ec : kHeadQuadCap;
        const float q = (float) qd;
        const float extra = 0.5f * q * q + q * (ef - q);
        r.x = pos[0] + vel[0] * ef + g * acc[0] * extra;
        r.y = pos[1] + vel[1] * ef + g * acc[1] * extra;
        r.z = pos[2] + vel[2] * ef + g * acc[2] * extra;
      }
      return r;
    }

    // 舊的頭部位置（predict_pose() 的等速外插；t 或 pose_time 為 0 時不外插）
    inline HeadVec3 head_pos_old_fields(const float pos[3], const float vel[3], int64_t pose_time_ns, int64_t t_ns) {
      HeadVec3 r {pos[0], pos[1], pos[2]};
      if (t_ns > 0 && pose_time_ns > 0) {
        const float dt = std::clamp((float) (((double) t_ns - (double) pose_time_ns) * 1e-9), -0.05f, 0.1f);
        r.x = pos[0] + vel[0] * dt;
        r.y = pos[1] + vel[1] * dt;
        r.z = pos[2] + vel[2] * dt;
      }
      return r;
    }
  }  // namespace detail

  // 單筆樣本在時刻 t 的頭部位置（不受頭部平滑開關影響；呼叫端先用 head_smooth_on 決定要不要走這條）
  inline HeadVec3 head_pos_at(const head_sample_t &s, int64_t t_ns) {
    return detail::head_pos_fields(s.pos, s.lin_vel, s.acc, s.gain, s.pose_time_ns, t_ns);
  }

  inline HeadVec3 head_pos_at(const TrackShm &s, int64_t t_ns) {
    const TrackPose &p = s.pose[0];
    return detail::head_pos_fields(p.pos, p.lin_vel, s.head_acc.lin, s.head_acc.gain, s.pose_time_ns, t_ns);
  }

  struct head_stats_t {
    bool on = false;
    uint64_t frames = 0;
    double extrap_p50_ms = 0;
    double extrap_p95_ms = 0;
    double extrap_max_ms = 0;
    uint64_t over100 = 0;
    uint32_t same_sample_max = 0;
    double off_p95_mm = 0;
    double off_max_mm = 0;
    double tau_ms = 0;
    uint64_t reask = 0;
  };

  // 頭部位置的接軌平滑器：狀態只有上一幀樣本、上一幀時刻、off、eAvg 與最近 4 個幀時刻的結果快取。
  // 統計用固定大小直方圖，不在熱路徑配置記憶體。
  class head_smoother_t {
  public:
    HeadVec3 advance(const TrackShm &sample, int64_t t_ns);
    HeadVec3 peek(const TrackShm &sample, int64_t t_ns) const;
    void note_off();
    bool can_advance(int64_t t_ns) const;
    const head_sample_t &used_sample() const { return used_; }
    head_stats_t take_stats();
    double tau_s() const { return tau_; }
    double e_avg_s() const { return e_avg_; }

  private:
    static constexpr int kCacheN = 4;
    // 外插 p50/p95：0.5 ms 一格、0～1024 ms；off：0.5 mm 一格、0～1024 mm
    static constexpr int kHistN = 2048;
    static constexpr double kExtrapBucketMs = 0.5;
    static constexpr double kOffBucketMm = 0.5;

    struct CacheEntry {
      bool valid = false;
      int64_t t_ns = 0;
      HeadVec3 pos {};
      head_sample_t sample {};
    };

    CacheEntry cache_[kCacheN];
    uint32_t cache_next_ = 0;
    bool have_frame_ = false;
    bool was_on_ = false;
    int64_t last_frame_t_ns_ = 0;
    head_sample_t prev_sample_ {};
    HeadVec3 off_ {};
    double e_avg_ = 0;
    double tau_ = 0;
    head_sample_t used_ {};

    // 統計（take_stats 取走後歸零；直方圖固定陣列）
    uint32_t extrap_hist_[kHistN] {};
    uint32_t off_hist_[kHistN] {};
    uint64_t stat_frames_ = 0;
    uint64_t stat_reask_ = 0;
    uint64_t stat_over100_ = 0;
    uint32_t stat_same_max_ = 0;
    uint32_t stat_streak_ = 1;
    bool stat_have_prev_writes_ = false;
    uint64_t stat_prev_writes_ = 0;
    double stat_extrap_max_ms_ = 0;
    double stat_off_max_mm_ = 0;
    bool stat_on_ = false;
    // 最近 4 次推進過的幀時刻（判斷同一幀被重複詢問；不依賴快取是否因重置清掉）
    int64_t seen_t_[kCacheN] {};
    bool seen_valid_[kCacheN] {};
    uint32_t seen_next_ = 0;

    const CacheEntry *find_cache_(int64_t t_ns) const {
      for (const CacheEntry &c : cache_) {
        if (c.valid && c.t_ns == t_ns) return &c;
      }
      return nullptr;
    }
    void clear_cache_() {
      for (CacheEntry &c : cache_) c = CacheEntry {};
      cache_next_ = 0;
    }
    void push_cache_(int64_t t_ns, const HeadVec3 &pos, const head_sample_t &sample) {
      CacheEntry &c = cache_[cache_next_ % kCacheN];
      c.valid = true;
      c.t_ns = t_ns;
      c.pos = pos;
      c.sample = sample;
      cache_next_ = (cache_next_ + 1) % kCacheN;
    }
    void reset_smoothing_() {
      have_frame_ = false;
      was_on_ = false;
      last_frame_t_ns_ = 0;
      prev_sample_ = head_sample_t {};
      off_ = HeadVec3 {};
      e_avg_ = 0;
      tau_ = 0;
      clear_cache_();
    }
    bool seen_recent_(int64_t t_ns) const {
      for (int i = 0; i < kCacheN; i++) {
        if (seen_valid_[i] && seen_t_[i] == t_ns) return true;
      }
      return false;
    }
    void push_seen_(int64_t t_ns) {
      seen_t_[seen_next_ % kCacheN] = t_ns;
      seen_valid_[seen_next_ % kCacheN] = true;
      seen_next_ = (seen_next_ + 1) % kCacheN;
    }
    void stat_note_frame_(const head_sample_t &s, int64_t t_ns, bool on, const HeadVec3 &off, double tau);
    static double hist_percentile_(const uint32_t *hist, uint64_t total, double p, double width);
  };

  inline void head_smoother_t::note_off() {
    if (was_on_ || have_frame_) reset_smoothing_();
  }

  inline bool head_smoother_t::can_advance(int64_t t_ns) const {
    if (!have_frame_) return true;
    if (t_ns > last_frame_t_ns_) return true;
    return find_cache_(t_ns) != nullptr;
  }

  inline void head_smoother_t::stat_note_frame_(const head_sample_t &s, int64_t t_ns, bool on, const HeadVec3 &off, double tau) {
    const double e_ms = s.pose_time_ns > 0 ? (((double) t_ns - (double) s.pose_time_ns) * 1e-9) * 1000.0 : 0.0;
    const double em = std::isfinite(e_ms) ? e_ms : 0.0;
    if (stat_frames_ == 0 || em > stat_extrap_max_ms_) stat_extrap_max_ms_ = em;
    const double eb = std::clamp(em, 0.0, (double) (kHistN - 1) * kExtrapBucketMs);
    extrap_hist_[(int) (eb / kExtrapBucketMs)]++;
    if (em > 100.0) stat_over100_++;
    const double off_mm = std::sqrt((double) off.x * off.x + (double) off.y * off.y + (double) off.z * off.z) * 1000.0;
    if (stat_frames_ == 0 || off_mm > stat_off_max_mm_) stat_off_max_mm_ = off_mm;
    const double ob = std::clamp(off_mm, 0.0, (double) (kHistN - 1) * kOffBucketMm);
    off_hist_[(int) (ob / kOffBucketMm)]++;
    if (stat_have_prev_writes_ && s.writes == stat_prev_writes_) stat_streak_++;
    else stat_streak_ = 1;
    stat_have_prev_writes_ = true;
    stat_prev_writes_ = s.writes;
    if (stat_streak_ > stat_same_max_) stat_same_max_ = stat_streak_;
    stat_frames_++;
    stat_on_ = on;
    (void) tau;
  }

  inline HeadVec3 head_smoother_t::advance(const TrackShm &sample, int64_t t_ns) {
    const head_sample_t cur = head_sample_t::from_track(sample);
    const bool on = cur.smooth;

    if (!on) {
      // 開關關閉：照舊（每次重讀），但仍記外插統計供對照；平滑狀態清掉，之後由關變開時直接到位
      if (seen_recent_(t_ns)) {
        stat_reask_++;
      } else {
        push_seen_(t_ns);
        stat_note_frame_(cur, t_ns, false, HeadVec3 {}, 0.0);
      }
      reset_smoothing_();
      used_ = cur;
      return detail::head_pos_old_fields(cur.pos, cur.lin_vel, cur.pose_time_ns, t_ns);
    }

    // 同一個幀時刻再問：位置回快取那一個（同一幀裡不可以跳），轉動、速度、編號一律用當下的樣本——算圖前再問一次
    // 就是為了拿較新的轉動，兩手也是當下的樣本。區網（不接軌）位置也直接用當下的樣本，跟沒有平滑時一樣。
    // 換了 space_epoch 就不算同一幀（recenter／換場要直接到位）
    if (const CacheEntry *c = find_cache_(t_ns); c && c->sample.space_epoch == cur.space_epoch) {
      stat_reask_++;
      used_ = cur;
      return tau_ < kHeadMinTau ? head_pos_at(cur, t_ns) : c->pos;
    }

    const bool repeat = seen_recent_(t_ns);
    if (repeat) {
      stat_reask_++;
    } else {
      push_seen_(t_ns);
    }

    bool full_reset = !was_on_ || !have_frame_;
    const bool had_frame = have_frame_;
    const int64_t prev_t = last_frame_t_ns_;
    const double dt_s = had_frame ? ((double) t_ns - (double) prev_t) * 1e-9 : 0.0;
    if (had_frame) {
      if (t_ns < prev_t) full_reset = true;  // 時刻倒退
      if (dt_s > kHeadMaxStepGap) full_reset = true;  // 兩幀相隔太久
      if (cur.space_epoch != prev_sample_.space_epoch) full_reset = true;  // 換場／recenter
    }
    if (full_reset) {
      off_ = HeadVec3 {};
      have_frame_ = false;
      e_avg_ = 0;
      tau_ = 0;
      clear_cache_();
    }

    const double e_s = cur.pose_time_ns > 0 ? ((double) t_ns - (double) cur.pose_time_ns) * 1e-9 : 0.0;
    // 只在換了樣本時更新，而且夾在外插上限內：追蹤停住時 e_s 會一直長，算進去的話區網恢復後好幾秒都還在接軌
    const double e_c = std::isfinite(e_s) ? std::clamp(e_s, 0.0, (double) kHeadExtrapCap) : 0.0;
    if (!have_frame_) {
      e_avg_ = e_c;  // 第一筆直接採用
    } else if (cur.writes != prev_sample_.writes) {
      const double alpha = 1.0 - std::exp(-dt_s / kHeadAvgTau);
      e_avg_ += (e_c - e_avg_) * alpha;
    }
    tau_ = kHeadTauMax * detail::head_clamp_unit((e_avg_ - kHeadTauMinAvg) / (kHeadTauFullAvg - kHeadTauMinAvg));
    if (!std::isfinite(tau_)) tau_ = 0.0;

    const HeadVec3 base = head_pos_at(cur, t_ns);
    if (!full_reset && have_frame_) {
      if (tau_ < kHeadMinTau) {
        off_ = HeadVec3 {};  // 區網的外插很短：不用消落差
      } else {
        HeadVec3 delta {};
        if (cur.writes != prev_sample_.writes) {
          const HeadVec3 prev_pos = head_pos_at(prev_sample_, t_ns);
          delta = {prev_pos.x - base.x, prev_pos.y - base.y, prev_pos.z - base.z};
        }  // 同一筆樣本差值剛好是 0
        const HeadVec3 pre {off_.x + delta.x, off_.y + delta.y, off_.z + delta.z};
        const double pre_len = std::sqrt((double) pre.x * pre.x + (double) pre.y * pre.y + (double) pre.z * pre.z);
        if (!std::isfinite(pre_len) || pre_len > kHeadMaxOff) {
          off_ = HeadVec3 {};  // 衰減前落差太大（真的大幅移動）：直接到位，不留拖尾
        } else {
          const double decay = std::exp(-dt_s / tau_);
          off_ = {(float) (pre.x * decay), (float) (pre.y * decay), (float) (pre.z * decay)};
        }
      }
    } else {
      off_ = HeadVec3 {};
    }

    HeadVec3 out;
    if (off_.x == 0.0f && off_.y == 0.0f && off_.z == 0.0f) {
      out = base;
    } else {
      out = {base.x + off_.x, base.y + off_.y, base.z + off_.z};
    }

    last_frame_t_ns_ = t_ns;
    prev_sample_ = cur;
    have_frame_ = true;
    was_on_ = true;
    used_ = cur;
    push_cache_(t_ns, out, cur);
    stat_note_frame_(cur, t_ns, true, off_, tau_);
    return out;
  }

  inline HeadVec3 head_smoother_t::peek(const TrackShm &sample, int64_t t_ns) const {
    const head_sample_t cur = head_sample_t::from_track(sample);
    if (!cur.smooth) return detail::head_pos_old_fields(cur.pos, cur.lin_vel, cur.pose_time_ns, t_ns);
    const HeadVec3 base = head_pos_at(cur, t_ns);
    if (!have_frame_ || tau_ < kHeadMinTau || cur.space_epoch != prev_sample_.space_epoch) return base;
    // 上一幀之後換了樣本：下一次 advance 會把這段落差接起來，這裡也要一樣算，不然會先跳到新樣本、下一幀再跳回來
    HeadVec3 pre = off_;
    if (cur.writes != prev_sample_.writes) {
      const HeadVec3 prev_pos = head_pos_at(prev_sample_, t_ns);
      pre = {off_.x + prev_pos.x - base.x, off_.y + prev_pos.y - base.y, off_.z + prev_pos.z - base.z};
    }
    const double pre_len = std::sqrt((double) pre.x * pre.x + (double) pre.y * pre.y + (double) pre.z * pre.z);
    if (!std::isfinite(pre_len) || pre_len > kHeadMaxOff || pre_len == 0.0) return base;
    const double dt_s = std::fabs((double) t_ns - (double) last_frame_t_ns_) * 1e-9;
    if (!std::isfinite(dt_s)) return base;
    // 用與 advance 同一個 τ 衰減；用絕對距離，早於上一幀時只會不變或變小、不放大
    const double decay = std::exp(-dt_s / tau_);
    const HeadVec3 out {base.x + (float) (pre.x * decay), base.y + (float) (pre.y * decay), base.z + (float) (pre.z * decay)};
    return out;
  }

  inline double head_smoother_t::hist_percentile_(const uint32_t *hist, uint64_t total, double p, double width) {
    if (total == 0) return 0.0;
    uint64_t target = (uint64_t) std::ceil(p * (double) total);
    if (target < 1) target = 1;
    uint64_t cum = 0;
    for (int i = 0; i < kHistN; i++) {
      cum += hist[i];
      if (cum >= target) return (double) i * width;
    }
    return (double) (kHistN - 1) * width;
  }

  inline head_stats_t head_smoother_t::take_stats() {
    head_stats_t r;
    r.on = stat_on_;
    r.frames = stat_frames_;
    r.over100 = stat_over100_;
    r.same_sample_max = stat_same_max_;
    r.extrap_p50_ms = hist_percentile_(extrap_hist_, stat_frames_, 0.50, kExtrapBucketMs);
    r.extrap_p95_ms = hist_percentile_(extrap_hist_, stat_frames_, 0.95, kExtrapBucketMs);
    r.extrap_max_ms = stat_frames_ ? stat_extrap_max_ms_ : 0.0;
    r.off_p95_mm = hist_percentile_(off_hist_, stat_frames_, 0.95, kOffBucketMm);
    r.off_max_mm = stat_frames_ ? stat_off_max_mm_ : 0.0;
    r.tau_ms = std::isfinite(tau_) ? tau_ * 1000.0 : 0.0;
    r.reask = stat_reask_;

    for (int i = 0; i < kHistN; i++) {
      extrap_hist_[i] = 0;
      off_hist_[i] = 0;
    }
    stat_frames_ = 0;
    stat_reask_ = 0;
    stat_over100_ = 0;
    stat_same_max_ = 0;
    stat_streak_ = 1;
    stat_have_prev_writes_ = false;
    stat_prev_writes_ = 0;
    stat_extrap_max_ms_ = 0;
    stat_off_max_mm_ = 0;
    for (int i = 0; i < kCacheN; i++) seen_valid_[i] = false;
    seen_next_ = 0;
    return r;
  }

}  // namespace viple_xr
