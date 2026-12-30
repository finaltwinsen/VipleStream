/**
 * @file src/vr/vr_dualgpu_record.h
 * @brief §VR-DUAL-AUTO（異色瞳第 4 期）：「自動」依每款遊戲在這台主機量到的結果，決定用一張卡還是兩張卡。
 *
 * 純邏輯、只用標準函式庫：量測紀錄（每款遊戲、每種方式一筆彙總）、收集器（場次中每 10 秒餵一次樣本）、
 * 同一種方式最近三場的中位數、兩種方式的比較（像素吞吐＋遲滯）、「自動」的選擇規則、指紋比對與 log 行格式化。
 * 儲存格式在 vr_compat_store.h（併進既有的相容性紀錄檔），接線在 vr_dualgpu_decision.h 的 decide()、
 * vr_dualgpu_negotiate.h 與編排器。
 *
 * 一筆彙總紀錄包含：樣本秒數、張數中位數、面板 Hz、每眼實際算圖像素、延遲（主機端量得到的 p95，
 * 沒有就 -1 標未知），以及環境指紋（兩張卡名稱、驅動版本、遊戲 build id、面板 Hz、協商的每眼尺寸）。
 * 指紋不同就當沒有這筆紀錄（effective() 只回指紋相同者）。
 *
 * 用兩張卡有兩種方式：split（一卡一眼）與 offload（強卡畫兩眼、弱卡編右眼）。先用 pick_two_gpu_way() 定這一對卡用哪一種，
 * 「自動」再拿那一種跟單卡比。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace vr::dualgpu {

  /// 這一場用哪一種方式（異色瞳三種）
  enum class way_e : uint8_t {
    one = 0,      ///< 一張卡畫兩眼（單卡）
    split = 1,    ///< 一卡一眼（兩張卡分眼）
    offload = 2,  ///< 強卡畫兩眼、弱卡接手編右眼
  };

  inline const char *way_name(way_e w) {
    switch (w) {
      case way_e::one:
        return "one";
      case way_e::split:
        return "split";
      case way_e::offload:
        return "offload";
    }
    return "one";
  }

  inline constexpr size_t way_index(way_e w) {
    return static_cast<size_t>(w);
  }

  /// 收集器：開場忽略的秒數（進遊戲後還在載入／選單）
  inline constexpr double k_collect_warmup_sec = 30.0;
  /// 收集器：餵樣本的間隔（秒）；間隔超過這麼久的樣本不信（迴圈卡住太久）
  inline constexpr double k_collect_max_gap_sec = 30.0;
  /// 穩定樣本累計滿這麼久才成一筆
  inline constexpr double k_collect_min_stable_sec = 60.0;
  /// 同一種方式保留最近幾場（算中位數用；單一壞場不該帶走結果）
  inline constexpr size_t k_auto_history_keep = 3;
  /// 「到面板 Hz」的定義：張數中位數 ≥ 面板 Hz 的這個比例
  inline constexpr double k_auto_panel_ratio = 0.97;
  /// 「自動」從單卡換到兩張卡：像素吞吐要快超過這個比例
  inline constexpr double k_auto_gain_dual = 0.05;
  /// 遲滯：已經選了兩張卡的，快不到這個比例才換回單卡
  inline constexpr double k_auto_gain_keep = 0.02;
  /// 兩張卡的延遲 p95 最多比單卡多這麼多毫秒（任一邊未知就不看）
  inline constexpr double k_auto_latency_slack_ms = 1.0;

  /// 環境指紋：任一欄位不同＝換了環境，舊紀錄不算（當成沒有）
  struct fingerprint_t {
    /// 兩張卡的分工或量法大改、舊數字不能再比時加 1。2＝邊編邊搬、張數改算編完的（2.1.284）
    static constexpr int k_method_rev = 2;

    std::string gpu0;    ///< 第一張卡名稱（空＝查不到）
    std::string gpu1;    ///< 第二張卡名稱（同上）
    std::string driver;  ///< 驅動版本（NVML 系統驅動版本；空＝查不到，兩邊都空時當相同）
    std::string buildid; ///< 遊戲 build id
    int panel_hz = 0;    ///< 這一場協商的串流更新率（0＝不知道）
    int eye_w = 0;       ///< 協商的每眼尺寸寬（0＝不知道）
    int eye_h = 0;       ///< 協商的每眼尺寸高
    int method_rev = k_method_rev;  ///< 量的時候是哪一版做法（紀錄檔沒寫＝0，對不上就作廢）

    bool operator==(const fingerprint_t &) const = default;

    /// 協商的每眼像素（0＝不知道）。算圖比例有沒有被降是跟這個比
    uint64_t negotiated_pixels() const {
      return eye_w > 0 && eye_h > 0 ? static_cast<uint64_t>(eye_w) * static_cast<uint64_t>(eye_h) : 0;
    }
  };

  /// 一種方式的一筆彙總紀錄（最近三場的中位數彙總也用這個形狀）
  struct record_t {
    way_e way = way_e::one;
    fingerprint_t fp;
    double sample_sec = 0.0;      ///< 穩定樣本的總秒數
    double fps = 0.0;             ///< 張數中位數（每秒餵進來的間隔張數之中位數）
    int panel_hz = 0;             ///< 面板 Hz（指紋裡的；0＝不知道）
    uint64_t eye_pixels = 0;      ///< 每眼實際算圖像素（中位數）
    double latency_p95_ms = -1.0; ///< 主機端量到的延遲 p95（毫秒）；-1＝未知
    bool from_on = false;         ///< 這一場（或最近幾場任一場）是使用者選「啟用」時量到的
    int64_t time = 0;             ///< 收場時刻（unix 秒；0＝不知道）

    bool valid() const {
      return sample_sec > 0.0 && fps > 0.0 && std::isfinite(fps) && eye_pixels > 0;
    }

    /// 每秒畫出的像素（張數 × 每眼實際像素）：比較用這個，因為自動算圖比例會把張數拉到一樣高
    double pixels_per_sec() const {
      return fps * static_cast<double>(eye_pixels);
    }

    /// 算圖比例被降過：實際像素少於協商尺寸（協商尺寸不知道時當作沒降）
    bool scale_lowered() const {
      const uint64_t neg = fp.negotiated_pixels();
      return neg > 0 && eye_pixels < neg;
    }

    /// 張數中位數到面板 Hz 的 97%
    bool at_panel() const {
      return panel_hz > 0 && fps >= k_auto_panel_ratio * static_cast<double>(panel_hz);
    }
  };

  namespace auto_detail {
    inline double median_d(std::vector<double> v) {
      if (v.empty()) {
        return 0.0;
      }
      std::sort(v.begin(), v.end());
      const size_t n = v.size();
      return n % 2 == 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) * 0.5;
    }

    inline uint64_t median_u(std::vector<uint64_t> v) {
      if (v.empty()) {
        return 0;
      }
      std::sort(v.begin(), v.end());
      const size_t n = v.size();
      return n % 2 == 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
    }
  }  // namespace auto_detail

  /// 一次餵進收集器的樣本（場次中每 10 秒一筆，由現成的統計點組出來）
  struct sample_t {
    double now_sec = 0.0;        ///< 場次開始後的秒數（單調時鐘）
    double fps = -1.0;           ///< 這一段間隔的張數／秒（≤0 或非有限＝這段量不到）
    uint64_t eye_pixels = 0;     ///< 這一段每眼實際算圖像素（0＝不知道）
    int panel_hz = 0;            ///< 這一段的面板 Hz
    double latency_p95_ms = -1.0;///< 主機端量到的延遲 p95（毫秒）；-1＝未知
    bool has_new_frames = true;  ///< 這一段有新的畫面（選單停住、載入沒有跳張時是 false）
    bool worn = true;            ///< 頭盔戴著（拿下時是 false）
  };

  /**
   * 收集器：一場場次用一個。規則：
   *   - 開場 30 秒的樣本不算（載入、選單）；
   *   - 沒有新畫面、頭盔拿下、量不到張數的時段不算，穩定秒數停在那裡（不歸零，之後穩定的再繼續累計）；
   *   - 穩定樣本累計滿 60 秒才成一筆，張數／像素取樣本中位數，延遲取有量到的樣本之中位數（都沒有就未知）。
   * 餵樣本只做常數時間的判斷與 push 進固定小的向量（每 10 秒一次，不在每張的熱路徑上）。
   */
  class collector_t {
  public:
    void begin(way_e way, const fingerprint_t &fp, bool from_on, double start_sec) {
      way_ = way;
      fp_ = fp;
      from_on_ = from_on;
      start_sec_ = start_sec;
      begun_ = true;
      discarded_ = false;
      discard_why_.clear();
      have_last_ = false;
      last_now_ = start_sec;
      stable_sec_ = 0.0;
      fps_samples_.clear();
      pixel_samples_.clear();
      latency_samples_.clear();
      panel_last_ = 0;
    }

    bool begun() const {
      return begun_;
    }

    way_e way() const {
      return way_;
    }

    bool discarded() const {
      return discarded_;
    }

    const char *discard_why() const {
      return discard_why_.c_str();
    }

    /// 這一場作廢（例：一卡一眼中途停分眼，之後的張數不代表 split）
    void discard(const char *why) {
      if (begun_ && !discarded_) {
        discarded_ = true;
        discard_why_ = why ? why : "discarded";
      }
    }

    double stable_seconds() const {
      return stable_sec_;
    }

    size_t samples() const {
      return fps_samples_.size();
    }

    void feed(const sample_t &s) {
      if (!begun_ || discarded_) {
        return;
      }
      if (!std::isfinite(s.now_sec)) {
        return;
      }
      if (have_last_ && s.now_sec < last_now_) {
        return;  // 時鐘倒退：這筆不信，也不動基準
      }
      const double dt = have_last_ ? s.now_sec - last_now_ : 0.0;
      last_now_ = s.now_sec;
      have_last_ = true;
      if (s.panel_hz > 0) {
        panel_last_ = s.panel_hz;
      }
      if (s.now_sec <= start_sec_ + k_collect_warmup_sec) {
        return;  // 開場 30 秒（載入、選單）：到第 30 秒的那一格，代表的區間還在開場裡
      }
      if (!(dt > 0.0) || dt > k_collect_max_gap_sec) {
        return;  // 沒有間隔、或間隔太久（迴圈卡住），這一格的張數不可信
      }
      if (!s.has_new_frames || !s.worn) {
        return;  // 沒有新畫面（選單停住、載入）、頭盔拿下：不算穩定
      }
      if (!(s.fps > 0.0) || !std::isfinite(s.fps) || s.eye_pixels == 0) {
        return;
      }
      stable_sec_ += dt;
      fps_samples_.push_back(s.fps);
      pixel_samples_.push_back(s.eye_pixels);
      if (s.latency_p95_ms >= 0.0 && std::isfinite(s.latency_p95_ms)) {
        latency_samples_.push_back(s.latency_p95_ms);
      }
    }

    /// 成一筆（不成回 nullopt；why_not() 說得出原因）
    std::optional<record_t> finish(int64_t unix_time) const {
      if (!begun_ || discarded_ || stable_sec_ < k_collect_min_stable_sec || fps_samples_.size() < 3) {
        return std::nullopt;
      }
      record_t r;
      r.way = way_;
      r.fp = fp_;
      r.sample_sec = stable_sec_;
      r.fps = auto_detail::median_d(fps_samples_);
      r.panel_hz = fp_.panel_hz > 0 ? fp_.panel_hz : panel_last_;
      if (r.fp.panel_hz == 0) {
        r.fp.panel_hz = r.panel_hz;
      }
      r.eye_pixels = auto_detail::median_u(pixel_samples_);
      r.latency_p95_ms = latency_samples_.empty() ? -1.0 : auto_detail::median_d(latency_samples_);
      r.from_on = from_on_;
      r.time = unix_time;
      return r.valid() ? std::optional<record_t>(r) : std::nullopt;
    }

    /// finish() 成不了的原因（收場 log 用）
    std::string why_not() const {
      if (!begun_) {
        return "not started";
      }
      if (discarded_) {
        return discard_why_.empty() ? std::string("discarded") : discard_why_;
      }
      if (stable_sec_ < k_collect_min_stable_sec) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "only %.0f s of stable samples (< %.0f s)", stable_sec_, k_collect_min_stable_sec);
        return buf;
      }
      if (fps_samples_.size() < 3) {
        return "too few stable samples";
      }
      return "no valid record";
    }

  private:
    way_e way_ = way_e::one;
    fingerprint_t fp_;
    bool from_on_ = false;
    double start_sec_ = 0.0;
    bool begun_ = false;
    bool discarded_ = false;
    std::string discard_why_;
    bool have_last_ = false;
    double last_now_ = 0.0;
    double stable_sec_ = 0.0;
    int panel_last_ = 0;
    std::vector<double> fps_samples_;
    std::vector<uint64_t> pixel_samples_;
    std::vector<double> latency_samples_;
  };

  /**
   * 一款遊戲的「自動」紀錄：每種方式保留最近三場的彙總紀錄，加上上一次「自動」選了哪一種（遲滯用）。
   * 指紋換了（effective 時比對不上）就當沒有；新的一筆進來時會把同方式指紋不同的舊筆清掉。
   */
  struct game_records_t {
    std::array<std::vector<record_t>, 3> history;  ///< 下標＝way_index(way)，最舊在前
    bool has_last_auto = false;
    way_e last_auto = way_e::one;

    bool empty() const {
      return history[0].empty() && history[1].empty() && history[2].empty() && !has_last_auto;
    }

    void clear() {
      for (auto &h : history) {
        h.clear();
      }
      has_last_auto = false;
      last_auto = way_e::one;
    }

    /// 併入一場收場量到的結果（同一種方式只留最近三場，指紋不同的不留）
    void fold(const record_t &rec) {
      auto &h = history[way_index(rec.way)];
      std::vector<record_t> keep;
      for (const record_t &old : h) {
        if (old.fp == rec.fp) {
          keep.push_back(old);
        }
      }
      keep.push_back(rec);
      if (keep.size() > k_auto_history_keep) {
        keep.erase(keep.begin(), keep.begin() + static_cast<long>(keep.size() - k_auto_history_keep));
      }
      h = std::move(keep);
    }

    /// 現在的指紋下，這種方式的有效紀錄（最近三場的中位數；指紋不同就當沒有）
    std::optional<record_t> effective(way_e way, const fingerprint_t &cur) const {
      std::vector<double> fps;
      std::vector<uint64_t> pixels;
      std::vector<double> seconds;
      std::vector<double> latencies;
      bool from_on = false;
      int64_t latest_time = 0;
      int panel = cur.panel_hz;
      for (const record_t &r : history[way_index(way)]) {
        if (r.fp != cur || !r.valid()) {
          continue;
        }
        fps.push_back(r.fps);
        pixels.push_back(r.eye_pixels);
        seconds.push_back(r.sample_sec);
        if (r.latency_p95_ms >= 0.0) {
          latencies.push_back(r.latency_p95_ms);
        }
        from_on = from_on || r.from_on;
        latest_time = std::max(latest_time, r.time);
        if (panel == 0) {
          panel = r.panel_hz;
        }
      }
      if (fps.empty()) {
        return std::nullopt;
      }
      record_t r;
      r.way = way;
      r.fp = cur;
      r.sample_sec = auto_detail::median_d(seconds);
      r.fps = auto_detail::median_d(fps);
      r.panel_hz = panel;
      r.eye_pixels = auto_detail::median_u(pixels);
      r.latency_p95_ms = latencies.empty() ? -1.0 : auto_detail::median_d(latencies);
      r.from_on = from_on;
      r.time = latest_time;
      return r.valid() ? std::optional<record_t>(r) : std::nullopt;
    }
  };

  struct compare_result_t {
    way_e way = way_e::one;
    double gain = 0.0;  ///< 兩張卡像素吞吐比單卡快多少的比例（split 對 one）
    const char *why = "";
  };

  /**
   * 比較單卡與兩張卡（兩筆都要是有效、且指紋已比對過的彙總紀錄）：
   *   - 單卡已到面板 Hz 的 97% 且算圖比例沒有被降 → 單卡（畫面已滿格，再加一張卡沒有好處）；
   *   - 否則用「每秒像素」（張數 × 每眼實際像素）：兩張卡快 5% 以上、且延遲 p95 沒有多超過「1 ms＋每張省下的時間」→ 兩張卡
   *     （100 → 140 張時每張早 2.9 ms 換新，這麼多的延遲看不出來）；
   *   - 遲滯：已經選了兩張卡的（prev_auto_dual），要掉到快不到 2% 才換回單卡，避免來回跳。
   */
  inline compare_result_t compare_records(const record_t &one, const record_t &split, bool prev_auto_dual) {
    if (!one.valid() || !split.valid()) {
      return {way_e::one, 0.0, "a measurement is missing or invalid"};
    }
    const double p_one = one.pixels_per_sec();
    const double p_split = split.pixels_per_sec();
    const double gain = p_one > 0.0 ? (p_split - p_one) / p_one : 0.0;
    if (one.at_panel() && !one.scale_lowered()) {
      return {way_e::one, gain, "one GPU already reaches the panel rate at full render size"};
    }
    const bool latency_known = one.latency_p95_ms >= 0.0 && split.latency_p95_ms >= 0.0;
    const double saved_ms = std::max(0.0, 1000.0 / one.fps - 1000.0 / split.fps);  // valid() 保證張數大於 0
    if (latency_known && split.latency_p95_ms > one.latency_p95_ms + k_auto_latency_slack_ms + saved_ms) {
      return {way_e::one, gain, "two GPUs add more host latency (p95) than 1 ms plus the frame time they save"};
    }
    if (prev_auto_dual) {
      if (gain >= k_auto_gain_keep) {
        return {way_e::split, gain, "two GPUs still ahead; keeping them (hysteresis)"};
      }
      return {way_e::one, gain, "two-GPU advantage fell below 2%; back to one GPU"};
    }
    if (gain > k_auto_gain_dual) {
      return {way_e::split, gain, "two GPUs draw more than 5% more pixels per second without a latency cost"};
    }
    return {way_e::one, gain, "two GPUs do not draw more than 5% more pixels per second"};
  }

  /**
   * 用兩張卡時走哪一種。相近的一對預設一卡一眼；差太多的一對預設弱卡編右眼：弱卡不到強卡一半速度時，它畫一眼比強卡
   * 畫兩眼還久，一卡一眼一定輸。兩種在這台主機都量過時，另一種快 5% 以上就換過去。
   * 只量過另一種時：「自動」用量過的那種（它不拿使用者的場次去試），「啟用」照預設（順便量到）。
   */
  inline way_e pick_two_gpu_way(bool pair_suitable, bool automatic, const std::optional<record_t> &split, const std::optional<record_t> &offload) {
    const way_e usual = pair_suitable ? way_e::split : way_e::offload;
    const std::optional<record_t> &a = pair_suitable ? split : offload;
    const std::optional<record_t> &b = pair_suitable ? offload : split;
    if (!b || !b->valid()) {
      return usual;
    }
    if (!a || !a->valid()) {
      return automatic ? b->way : usual;
    }
    return b->pixels_per_sec() > a->pixels_per_sec() * (1.0 + k_auto_gain_dual) ? b->way : usual;
  }

  struct auto_verdict_t {
    bool dual = false;
    const char *why = "";
  };

  /**
   * 「自動」這一場選一張還是兩張（pair_suitable＝pair_ok() 的結果；one／split 都是已比對指紋的有效紀錄）。
   *   - pair_ok() 成立：沒有任何紀錄 → 照舊用兩張卡；只有兩張卡那筆、而且沒到面板 Hz → 下一場用一張卡量一次；
   *     只有單卡那筆 → 下一場用兩張卡量一次；兩筆都有 → 照比較結果（含遲滯）。
   *   - pair_ok() 不成立（強弱配）：不可以自己拿使用者的場次去試兩張卡。只有使用者選「啟用」留下的兩張卡紀錄
   *     （from_on）、加上單卡紀錄都有、而且比較判兩張卡贏，才用兩張卡；其他照舊用一張卡。
   * 「啟用」與「關閉」不走這裡（由 decide() 直接處理）。
   * split 這個參數是 pick_two_gpu_way() 選出的那一種（一卡一眼或弱卡編碼）的紀錄。
   */
  inline auto_verdict_t auto_choose(bool pair_suitable, const std::optional<record_t> &one, const std::optional<record_t> &split,
                                    bool prev_auto_dual) {
    if (pair_suitable) {
      if (!one && !split) {
        return {true, "no measurements on this host yet; using two GPUs as before"};
      }
      if (split && !one) {
        return split->at_panel() ? auto_verdict_t {true, "only a two-GPU record, and it reaches the panel rate"} :
                                   auto_verdict_t {false, "only a two-GPU record below the panel rate; measuring one GPU for one session"};
      }
      if (one && !split) {
        return {true, "only a one-GPU record; measuring two GPUs for one session"};
      }
      const compare_result_t c = compare_records(*one, *split, prev_auto_dual);
      return {c.way == way_e::split, c.why};
    }
    if (one && split && split->from_on) {
      const compare_result_t c = compare_records(*one, *split, prev_auto_dual);
      if (c.way == way_e::split) {
        return {true, c.why};
      }
      return {false, c.why};
    }
    return {false, "the two GPUs are different classes; automatic does not try two GPUs without an On record that wins"};
  }

  /// 一筆紀錄的 log 摘要（數字欄位；沒有就 "-"）
  inline std::string format_record_brief(const record_t *r) {
    if (!r) {
      return "-";
    }
    char buf[192];
    if (r->latency_p95_ms >= 0.0) {
      std::snprintf(buf, sizeof(buf), "%s fps=%.1f panel=%d eyePx=%llu lat=%.2fms fromOn=%d sec=%.0f", way_name(r->way), r->fps, r->panel_hz,
                    static_cast<unsigned long long>(r->eye_pixels), r->latency_p95_ms, r->from_on ? 1 : 0, r->sample_sec);
    } else {
      std::snprintf(buf, sizeof(buf), "%s fps=%.1f panel=%d eyePx=%llu lat=?ms fromOn=%d sec=%.0f", way_name(r->way), r->fps, r->panel_hz,
                    static_cast<unsigned long long>(r->eye_pixels), r->from_on ? 1 : 0, r->sample_sec);
    }
    return buf;
  }

  /// 協商時一行：這一場選了什麼、為什麼、兩筆紀錄的數字
  inline std::string format_auto_choice_line(uint32_t appid, const char *chosen, const std::string &why, const record_t *one,
                                             const record_t *split) {
    return std::string("[VIPLE-VR-DUAL-AUTO] appid=") + std::to_string(appid) + " choice=" + (chosen ? chosen : "?") + " why=" + why +
           " one[" + format_record_brief(one) + "] split[" + format_record_brief(split) + "]";
  }

  /// 收場時一行：這一場量到什麼、有沒有存（*why_not 在沒有存時說明）
  inline std::string format_auto_session_line(uint32_t appid, way_e way, const record_t *measured, bool saved, const std::string &why_not) {
    std::string s = std::string("[VIPLE-VR-DUAL-AUTO] appid=") + std::to_string(appid) + " session way=" + way_name(way) +
                    " measured[" + format_record_brief(measured) + "] saved=" + (saved ? "yes" : "no");
    if (!saved && !why_not.empty()) {
      s += " (" + why_not + ")";
    }
    return s;
  }

}  // namespace vr::dualgpu
