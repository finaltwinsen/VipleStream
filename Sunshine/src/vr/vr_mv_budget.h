/**
 * @file src/vr/vr_mv_budget.h
 * @brief VipleStream §VR-MV-BUDGET：協力補幀向量的流量預算（純邏輯，沒有平台相依，Windows 與 Linux 共用）。
 *
 * 為什麼：2026-12-04 在外地經 VPN 玩拳擊遊戲，影像碼率只剩約 5 Mbps，向量卻吃 5～12 Mbps（每張約 21 KB、18 個封包，
 * 少一個封包整張作廢）。這裡依目前的影像碼率決定向量能用多少，超過就改用比較粗的網格；頭盔端依標頭的格數重建貼圖，
 * 不必改版。安靜的場景用不到預算，維持無損的 1/8。
 *
 * 等級的順序與相對大小來自離線量測（錄下的 VR 影片、真正的向量計算程式，補出來的畫面和下一張真畫面比 PSNR／SSIM）。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace vr::mv_budget {

  /// 一級：每眼幾格併一格、取樣視窗（格）、近無損的誤差上限（1/4096 SBS UV；0＝無損）、相對第 0 級的大小（千分比）
  struct level_t {
    uint8_t stride;
    uint8_t window;
    uint8_t tolerance;
    uint16_t size_permille;
  };

  /// 第 0 級＝原本的無損 1/8。之後 1/16、1/24、1/32、1/40、1/48、1/64
  inline constexpr level_t k_levels[] = {
    {1, 1, 0, 1000},
    {2, 4, 2, 290},
    {3, 5, 2, 145},
    {4, 6, 2, 86},
    {5, 7, 2, 59},
    {6, 8, 2, 43},
    {8, 10, 2, 27},
  };
  inline constexpr int k_level_count = static_cast<int>(sizeof(k_levels) / sizeof(k_levels[0]));
  inline constexpr int k_packet_bytes = 1156;  ///< 一個 T_MV 封包裝得下的壓縮流位元組數
  inline constexpr int k_unlimited = -1;
  inline constexpr int k_limit_kbps = 40000;  ///< 影像碼率低於這個值才限制向量
  inline constexpr std::size_t k_dense_cap_bytes = 6 * k_packet_bytes;  ///< 見 controller_t::set_dense_cap
  inline constexpr int k_release_kbps = 60000;  ///< 限制過之後，要回到這個值才解除

  /// 影像目標碼率 → 向量預算（kbps）。k_unlimited＝不限制：碼率未知（≤0），或 40 Mbps 以上（品質要和沒有預算時一樣）
  constexpr int budget_kbps(int video_kbps) noexcept {
    struct pt_t {
      int video, mv;
    };
    constexpr pt_t pts[] = {{1000, 250}, {3000, 500}, {5000, 900}, {10000, 1500}, {20000, 3000}, {k_limit_kbps, 16000}};
    if (video_kbps <= 0 || video_kbps >= k_limit_kbps) {
      return k_unlimited;
    }
    if (video_kbps <= pts[0].video) {
      return pts[0].mv;
    }
    for (std::size_t i = 1; i < sizeof(pts) / sizeof(pts[0]); ++i) {
      if (video_kbps <= pts[i].video) {
        const pt_t a = pts[i - 1], b = pts[i];
        return a.mv + static_cast<int>(static_cast<int64_t>(video_kbps - a.video) * (b.mv - a.mv) / (b.video - a.video));
      }
    }
    return k_unlimited;
  }

  /**
   * @brief 逐張決定等級。用法：set_rate() → level() → 編碼 → 超過 frame_cap_bytes() 就用 fallback_level() 重編 → on_frame()。
   *        時間由呼叫端給（微秒，單調遞增）。不是執行緒安全的，只在算向量的那條執行緒用。
   */
  class controller_t {
  public:
    static constexpr int64_t k_up_hold_us = 1'000'000;  ///< 升回更好的等級：至少隔這麼久、這段時間都有餘裕（升錯一次加倍）
    static constexpr int64_t k_up_hold_max_us = 16'000'000;
    static constexpr int64_t k_up_fail_us = 3'000'000;  ///< 升級後這麼短就被打回來＝升錯了
    static constexpr int64_t k_up_forget_us = 30'000'000;  ///< 這麼久沒有降級就忘掉之前的失敗

    /// 目前影像目標碼率（kbps）與串流 fps（只當起始值，之後用實際的張距）。每張都可以呼叫；碼率突然下降時馬上降級，
    /// 不等下一張的大小
    void set_rate(int video_kbps, int fps, int64_t now_us) noexcept {
      video_kbps_ = video_kbps;
      if (last_frame_us_ < 0) {
        frame_us_ = 1'000'000 / std::clamp(fps <= 0 ? 72 : fps, 15, 240);
      }
      // 受限過的場次要到 60 Mbps 才解除限制：在 40 Mbps 附近爬升時，激烈內容會一下多送 10 Mbps 以上的向量，把剛好夠用的線路塞住，
      // 碼率降回來又重來一次。往下掉（75 → 45 Mbps）仍不限制
      const bool hold = budget_ != k_unlimited && video_kbps >= k_limit_kbps && video_kbps < k_release_kbps;
      budget_ = budget_kbps(hold ? k_limit_kbps - 1 : video_kbps);
      maybe_down(now_us);
    }

    /**
     * §VR-MV-PARALLAX：第 0 級單張最多幾個位元組（0＝不管），碼率再高也算。頭在移動時整張都有位移，1/8 要 13 Mbps，
     * 1/16 只要 2.6 Mbps，補出來的畫面一樣好（離線量測）；只有少數東西在動的畫面不會超過，照舊用 1/8。
     */
    void set_dense_cap(std::size_t bytes) noexcept {
      dense_cap_ = bytes;
    }

    int level() const noexcept {
      return level_;
    }

    int video_kbps() const noexcept {
      return video_kbps_;
    }

    int budget() const noexcept {
      return budget_;
    }

    /// 單張上限：平均每張預算的 4 倍，2～12 個封包。0＝不限制
    std::size_t frame_cap_bytes() const noexcept {
      if (budget_ == k_unlimited) {
        return 0;
      }
      return static_cast<std::size_t>(std::clamp<int64_t>(avg_budget_bytes() * 4, 2 * k_packet_bytes, 12 * k_packet_bytes));
    }

    /// 這一張用 lvl 編出來 bytes 太大：改用哪一級重編（-1＝可以送，或已經是最省的）
    int fallback_level(int lvl, std::size_t bytes) const noexcept {
      const std::size_t cap = frame_cap_bytes();
      if (cap == 0 && lvl == 0 && dense_cap_ != 0 && bytes > dense_cap_) {
        return 1;
      }
      if (cap == 0 || bytes <= cap || lvl + 1 >= k_level_count) {
        return -1;
      }
      int next = lvl + 1;
      while (next + 1 < k_level_count && scaled(static_cast<int64_t>(bytes), lvl, next) > static_cast<int64_t>(cap)) {
        ++next;
      }
      return next;
    }

    /// 這一張最後用 lvl 送出、大小 bytes
    void on_frame(int lvl, std::size_t bytes, int64_t now_us) noexcept {
      const int64_t gap = last_frame_us_ < 0 ? -1 : now_us - last_frame_us_;
      if (gap > 0 && gap < 250'000) {  // 更久＝中斷過，不是張距
        frame_us_ = std::clamp<int64_t>(frame_us_ + (gap - frame_us_) / 16, 4'000, 70'000);
      }
      last_frame_us_ = std::max<int64_t>(now_us, 0);
      lvl = std::clamp(lvl, 0, k_level_count - 1);
      const int64_t q8 = static_cast<int64_t>(std::min<std::size_t>(bytes, 1u << 24)) * 256;
      if (lvl != level_) {
        // 單張上限逼出來的降級：留在這一級，升回去照一般的遲滯（頭盔端每次換格數都要重建貼圖）
        ema_q8_ = have_ema_ ? scaled(ema_q8_, level_, lvl) : q8;
        have_ema_ = true;
        change(lvl, now_us);
        return;  // 暴衝的這一張不算進平均
      }
      ema_q8_ = have_ema_ ? ema_q8_ + (q8 - ema_q8_) / 16 : q8;
      have_ema_ = true;
      if (!maybe_down(now_us)) {
        maybe_up(static_cast<int64_t>(bytes), now_us);
      }
    }

    uint32_t switches() const noexcept {
      return switches_;
    }

  private:
    std::size_t dense_cap_ = 0;

    static int64_t scaled(int64_t v, int from, int to) noexcept {
      return v * k_levels[to].size_permille / k_levels[from].size_permille;
    }

    int64_t avg_budget_bytes() const noexcept {
      return static_cast<int64_t>(budget_) * frame_us_ / 8000;
    }

    void change(int lvl, int64_t now_us) noexcept {
      if (lvl > level_) {
        if (last_up_us_ >= 0 && now_us - last_up_us_ < k_up_fail_us) {
          up_hold_us_ = std::min(up_hold_us_ * 2, k_up_hold_max_us);
        }
        last_down_us_ = now_us;
        last_up_us_ = -1;
      } else {
        last_up_us_ = now_us;
      }
      level_ = lvl;
      reset_window();
      ++switches_;
    }

    bool maybe_down(int64_t now_us) noexcept {
      if (budget_ == k_unlimited || !have_ema_ || level_ + 1 >= k_level_count) {
        return false;
      }
      const int64_t want = avg_budget_bytes() * 256 * 11 / 10;  // 一成的寬容，免得在邊界上來回
      if (ema_q8_ <= want) {
        return false;
      }
      int next = level_ + 1;
      while (next + 1 < k_level_count && scaled(ema_q8_, level_, next) > want) {
        ++next;
      }
      ema_q8_ = scaled(ema_q8_, level_, next);
      change(next, now_us);
      return true;
    }

    /// 每隔 up_hold_us_ 看一次這段時間最忙的時候（短期平均的最大值、最大的一張）：換到更好的等級也放得下才升，
    /// 一次到位（少換幾次格數）
    void maybe_up(int64_t bytes, int64_t now_us) noexcept {
      if (level_ == 0) {
        return;
      }
      if (win_n_ == 0) {
        win_start_us_ = now_us;
      }
      ++win_n_;
      win_busy_q8_ = std::max(win_busy_q8_, ema_q8_);
      win_peak_ = std::max(win_peak_, bytes);
      if (now_us - win_start_us_ < up_hold_us_) {
        return;
      }
      if (last_down_us_ >= 0 && now_us - last_down_us_ > k_up_forget_us) {
        up_hold_us_ = k_up_hold_us;
      }
      int best = 0;
      if (budget_ != k_unlimited) {
        const int64_t want = avg_budget_bytes() * 256 * 95 / 100;
        const int64_t cap = static_cast<int64_t>(frame_cap_bytes()) * 9 / 10;
        while (best < level_ && (scaled(win_busy_q8_, level_, best) > want || scaled(win_peak_, level_, best) > cap)) {
          ++best;
        }
      } else if (video_kbps_ > 0) {
        // 剛解除限制：換回去之後向量會超過影像的四分之一就先不換，免得一下把線路塞住、碼率又掉回來
        const int64_t want = static_cast<int64_t>(video_kbps_) * frame_us_ / 8000 * 256 / 4;
        while (best < level_ && scaled(win_busy_q8_, level_, best) > want) {
          ++best;
        }
      }
      if (best == 0 && level_ > 0 && dense_cap_ != 0 && budget_ == k_unlimited && scaled(win_peak_, level_, 0) > static_cast<int64_t>(dense_cap_) * 9 / 10) {
        best = 1;
      }
      if (best < level_) {
        ema_q8_ = scaled(ema_q8_, level_, best);
        change(best, now_us);
      } else {
        reset_window();
      }
    }

    void reset_window() noexcept {
      win_n_ = 0;
      win_busy_q8_ = 0;
      win_peak_ = 0;
    }

    int video_kbps_ = 0;
    int64_t frame_us_ = 1'000'000 / 72;  ///< 實際的張距（約 16 張的平均）
    int64_t last_frame_us_ = -1;
    int budget_ = k_unlimited;
    int level_ = 0;
    int64_t ema_q8_ = 0;  ///< 目前等級的每張平均位元組數 × 256（約 16 張）
    bool have_ema_ = false;
    int64_t win_start_us_ = 0;  ///< 升級用的觀察視窗
    int64_t win_n_ = 0, win_busy_q8_ = 0, win_peak_ = 0;
    int64_t up_hold_us_ = k_up_hold_us;
    int64_t last_up_us_ = -1;
    int64_t last_down_us_ = -1;
    uint32_t switches_ = 0;
  };

}  // namespace vr::mv_budget
