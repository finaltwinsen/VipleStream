/**
 * @file src/vr/vr_dualgpu_latency.h
 * @brief §VR-DUAL-AUTO：主機端延遲的純邏輯（姿態被主機收到／發布 → 這一張編碼完成），
 *        每 10 秒一個窗口的 p95，給編排器的量測收集段餵給收集器（vr_dualgpu_record.h）。
 *
 * 定義（兩條路完全相同，終點也相同）：
 *   - 起點：這張畫面用的那顆回聲姿態被主機收到／發布的時刻（vr_frame_meta_t::echo_published_ns，
 *     vr_clock 的奈秒時間軸）。SteamVR 路徑是 bridge 把樣本發布進 tracking ring 的 QPC，
 *     換成 ns；我們的 runtime 路徑是 publish_tracking_sample 把樣本寫進 tracking
 *     共享區的時刻（runtime 時鐘的 ns，與 QPC 換來的 ns 是同一條時間軸，見
 *     display_linux_vr.cpp 的 runtime_ns_to_vr_ticks()）。
 *   - 終點：這一張真的編完、封包交出去的時刻，同樣換成 vr_clock 的奈秒。單卡在 video.cpp
 *     的 encode() 返回時記；一卡一眼的 encode() 在管線開著時只是交出工作，改由工作執行緒
 *     （display_linux_vr.cpp 的 run_job）在兩眼都編完時記。
 *   - 不用 [VIPLE-VR-LAT10] 的 host 段：它從畫面抓完才開始算，兩張卡時遊戲多排的
 *     一兩張（姿態到畫面變慢）完全看不出來。這裡的起點在姿態發布，涵蓋遊戲等姿態、
 *     算圖、Present、擷取複製、編碼佇列與編碼本身；不含網路、client 解碼與顯示。
 *
 * 窗口規則：
 *   - 固定大小直方圖（0.25 ms 一格、到 1000 ms），不配置記憶體；sample() 在編碼
 *     執行緒呼叫，只做一次索引與加一（自己的短鎖，別人不會久握）。
 *   - 每 10 秒收成一個窗口，latest_p95_ms() 只回最近一個「完整」窗口的 p95；
 *     完成後超過 15 秒沒有新窗口（編碼停了、場次結束）回未知。
 *   - 換場次（reset_for_session()，encode_run 每次重進時呼叫）：generation 加一、
 *     兩個窗口都清掉。讀者帶著自己看到的 generation 來問，對不上就是未知——
 *     上一場的數字不會漏進這一場。
 *   - 窗口樣本不到 k_min_samples 不發布（幾張的 p95 沒有意義）。對不到姿態的張
 *     （echo_published_ns＝0）由呼叫端直接不餵，不進來這裡。
 */
#pragma once

// standard includes
#include <array>
#include <cmath>
#include <cstddef>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>

namespace vr::dualgpu_latency {

  inline constexpr int64_t k_window_ns = 10 * 1'000'000'000LL;  ///< 一個窗口的長度（10 秒）
  inline constexpr int64_t k_stale_ns = 15 * 1'000'000'000LL;  ///< 完成後超過這麼久沒下一個窗口＝未知
  inline constexpr int64_t k_max_age_ns = 1'000'000'000LL;  ///< 年齡超過 1 秒當不可信（時鐘接錯、跨場次）
  inline constexpr uint64_t k_min_samples = 30;  ///< 一個窗口至少要有這麼多張才發布 p95
  inline constexpr double k_bin_ms = 0.25;  ///< 直方圖一格的寬度（毫秒）；比較的遲滯是 1 ms，解析度要細得多
  inline constexpr std::size_t k_bins = 4000;  ///< 0.25 ms × 4000 ＝ 1000 ms

  /**
   * @brief 年齡（毫秒）＝ end − start；兩個時刻都是 vr_clock 的奈秒（正值、單調）。
   *        回 nullopt：start 不存在（0＝沒對到姿態）、end 不在 start 之後、年齡超過 1 秒。
   *        差值用無號減法算，不會有有號溢位。
   */
  inline std::optional<double> age_ms(int64_t start_ns, int64_t end_ns) {
    if (start_ns <= 0 || end_ns <= start_ns) {
      return std::nullopt;
    }
    const uint64_t diff = static_cast<uint64_t>(end_ns) - static_cast<uint64_t>(start_ns);
    if (diff > static_cast<uint64_t>(k_max_age_ns)) {
      return std::nullopt;
    }
    return static_cast<double>(diff) / 1'000'000.0;
  }

  /// 10 秒窗口的 p95 直方圖追蹤器。sample() 只給編碼執行緒呼叫（單一寫入者）；
  /// latest_p95_ms() 給編排器執行緒讀（自己的一把短鎖，不碰別人長持的鎖）。
  class tracker_t {
  public:
    /// 新場次：generation 加一，兩個窗口都清掉，下一個窗口從 now 起算
    void reset_session(int64_t now_ns) {
      std::lock_guard lk(mu_);
      ++generation_;
      if (generation_ == 0) {
        ++generation_;  // 繞回 0 時跳過（0 永遠讀不到，防呆）
      }
      cur_ = window_t {};
      done_ = window_t {};
      done_have_ = false;
      done_end_ns_ = 0;
      window_start_ns_ = now_ns;
      started_ = true;
    }

    uint64_t generation() const {
      std::lock_guard lk(mu_);
      return generation_;
    }

    /// 喂一張的年齡（毫秒）。非有限、負數、超過上限（直方圖範圍外）的忽略；
    /// now 比窗口起點早（時鐘倒退）也忽略。跨過窗口邊界時先把舊窗口收成「最近完成」。
    void sample(double age_ms_value, int64_t now_ns) {
      if (!std::isfinite(age_ms_value) || age_ms_value < 0.0 || age_ms_value >= static_cast<double>(k_bins) * k_bin_ms) {
        return;
      }
      std::lock_guard lk(mu_);
      if (!started_) {
        started_ = true;
        window_start_ns_ = now_ns;
      }
      if (now_ns < window_start_ns_) {
        return;  // 時鐘倒退：不餵（基準不動，下一張再看）
      }
      roll_locked(now_ns);
      const std::size_t bin = static_cast<std::size_t>(age_ms_value / k_bin_ms);
      ++cur_.bins[bin];
      ++cur_.count;
    }

    /**
     * @brief 最近一個完整窗口的 p95（毫秒）。回 nullopt：generation 對不上（換過場次）、
     *        還沒有任何完整窗口、上一個窗口完成後已超過 15 秒、窗口樣本太少。
     * @param now_ns 現在的 vr_clock 奈秒；gen＝讀者先前用 generation() 記下的值
     */
    std::optional<double> latest_p95(int64_t now_ns, uint64_t gen) const {
      std::lock_guard lk(mu_);
      if (gen != generation_ || !done_have_ || done_.count < k_min_samples) {
        return std::nullopt;
      }
      if (now_ns < done_end_ns_) {
        return std::nullopt;  // 讀者的時鐘比完成時刻還早：這一筆不可信
      }
      if (static_cast<uint64_t>(now_ns - done_end_ns_) > static_cast<uint64_t>(k_stale_ns)) {
        return std::nullopt;  // 過期：超過 15 秒沒有更新
      }
      return p95_of(done_);
    }

    /// 最近一個完整窗口的張數（還沒有＝0；測試與診斷用）
    uint64_t completed_samples() const {
      std::lock_guard lk(mu_);
      return done_have_ ? done_.count : 0;
    }

  private:
    struct window_t {
      std::array<uint32_t, k_bins> bins {};
      uint64_t count = 0;
    };

    /// 把到期的窗口一格一格收成「最近完成」；中間整格沒有樣本時，最近完成的是最末那格
    /// （空的）——隔了很久才回來的第一張不會把舊窗口的 p95 當成新的用
    void roll_locked(int64_t now_ns) {
      while (static_cast<uint64_t>(now_ns - window_start_ns_) >= static_cast<uint64_t>(k_window_ns)) {
        done_ = cur_;
        done_have_ = true;
        done_end_ns_ = window_start_ns_ + k_window_ns;
        cur_ = window_t {};
        window_start_ns_ = done_end_ns_;
        if (now_ns < window_start_ns_) {
          break;  // 理論上不會發生（now ≥ 窗口起點＋窗口長）；防呆，不讓迴圈狂轉
        }
      }
    }

    /// p95 定義：累計張數第一次達到 ceil(0.95 × N) 的那一格，回該格的上緣
    static double p95_of(const window_t &w) {
      const uint64_t need = (95 * w.count + 99) / 100;  // ceil
      uint64_t acc = 0;
      for (std::size_t i = 0; i < w.bins.size(); ++i) {
        acc += w.bins[i];
        if (acc >= need) {
          return static_cast<double>(i + 1) * k_bin_ms;
        }
      }
      return static_cast<double>(w.bins.size()) * k_bin_ms;  // 理論上到不了（acc 最後等於 count）
    }

    mutable std::mutex mu_;
    window_t cur_ {};
    window_t done_ {};
    bool done_have_ = false;
    int64_t done_end_ns_ = 0;  ///< 最近完成窗口的結束時刻（下個窗口的起點）
    int64_t window_start_ns_ = 0;
    bool started_ = false;
    uint64_t generation_ = 0;
  };

  // ── 全域單例：編碼執行緒寫（note_encode_age_ms）、編排器讀（latest_p95_ms）──────
  // 函式區域 static：init 只做一次，之後兩邊拿到同一個物件。
  inline tracker_t &global_tracker() {
    static tracker_t t;
    return t;
  }

  /// 編碼執行緒：encode_run 每次重進（新場次／編碼器重建）時呼叫
  inline void reset_for_session(int64_t now_ns) {
    global_tracker().reset_session(now_ns);
  }

  /// 編碼執行緒：一張編碼完成的年齡（呼叫端先用 age_ms() 把起訖換成毫秒）
  inline void note_encode_age_ms(double age_ms_value, int64_t now_ns) {
    global_tracker().sample(age_ms_value, now_ns);
  }

  /// 累計編完幾張新畫面（重編的舊張不算）。張數比較用它，不用擷取端推了幾張：編碼來不及時遊戲畫 108 張、
  /// 只送得出 84 張，拿前者會高估
  inline std::atomic<uint64_t> &encoded_total() {
    static std::atomic<uint64_t> total {0};
    return total;
  }

  /// 一張真的編完時呼叫（單卡：encode() 返回；一卡一眼：兩眼都編完的工作執行緒）。對不到姿態、重編的舊張不列入
  inline void note_encoded(int64_t echo_published_ns, bool echo_matched, bool repeated, int64_t done_ns) {
    if (!repeated) {
      encoded_total().fetch_add(1, std::memory_order_relaxed);
    }
    if (echo_published_ns <= 0 || !echo_matched || repeated) {
      return;
    }
    if (const auto age = age_ms(echo_published_ns, done_ns)) {
      note_encode_age_ms(*age, done_ns);
    }
  }

  inline uint64_t session_generation() {
    return global_tracker().generation();
  }

  /// 編排器：最近一個完整窗口的 p95（毫秒）；過期／換場次回 nullopt
  inline std::optional<double> latest_p95_ms(int64_t now_ns, uint64_t gen) {
    return global_tracker().latest_p95(now_ns, gen);
  }

}  // namespace vr::dualgpu_latency
