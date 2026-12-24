/**
 * @file src/nvenc/nvenc_cuda_tune.h
 * @brief §VR-CUDA-TUNE：使用者的 NVENC 設定（sunshine.conf 的 nvenc_*）怎麼套到 CUDA 編碼器（NvencCuda），以及編碼太慢時怎麼往下退。
 *
 * NvencCuda 以前固定 P1＋超低延遲、其他照 preset 帶的值、VBV 一張，不讀任何設定。盤點（對照 nvenc_base.cpp）：
 *   nvenc_preset        有寫才套。兩邊沒寫時都是 P1。
 *   nvenc_twopass       有寫才套。沒寫時維持 preset 帶的值（nvenc_base 沒寫時是 quarter_res）。
 *   nvenc_spatial_aq    有寫才套。沒寫時維持 preset 帶的值（nvenc_base 沒寫時是開）。
 *   nvenc_vbv_increase  有寫才套，而且只有 HEVC。沒寫時維持一張（nvenc_base 沒寫時是 +20%）：VR 的一張影像要在一個週期內送完，
 *                       不替沒要求的人放大突發。AV1 固定兩張（nvenc_vr_vbv.h），nvenc_base 的 VR＋AV1 也是。
 *   nvenc_split_encode  不是 disabled 就套；驅動不收時整組退回內建值。disabled＝不設（跟 nvenc_base 一樣）：這條路一直用 13.x 的結構，
 *                       欄位是 0＝NV_ENC_SPLIT_AUTO_MODE，要不要分由驅動決定，log 印 split:default；要明確關掉用 native_off。
 *   nvenc_h264_cavlc    用不到：這個編碼器不出 H.264。
 *   weighted prediction、min QP、filler data：nvenc_config 有欄位、sunshine.conf 沒有鍵，這裡維持關。
 * 「有寫」看 nvenc_config 的 *_set（config.cpp 解析到值才設），不是跟預設值比：網頁顯示的預設（AQ 關、VBV 0）跟程式的預設
 * （AQ 開、VBV +20）不同，用比的會讓「在網頁把 AQ 打開」沒有作用。什麼都沒寫時，這條路的行為跟以前完全相同。
 *
 * 把關：較慢的設定可能讓某張卡編不完。每隻眼（每張卡）各自拿量到的時間跟一幀的預算比，持續超過就往下退一級，只退不升。
 * 不看顯示卡型號，也不會因此改成一張卡。
 *
 * 純函式、只依賴標準函式庫（nvenc_cuda.cpp 的獨立測試不能拉進 video／config）；測試 tests/unit/test_nvenc_cuda_tune.cpp。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// local includes
#include "nvenc_config.h"

namespace nvenc::cuda_tune {

  /// 套到 CUDA 編碼器的設定。預設建構＝內建值（跟沒有這個功能時一樣）；nullopt＝維持 preset 帶的值
  struct tune_t {
    int preset = 1;  ///< 1～7
    std::optional<nvenc_two_pass> two_pass;
    std::optional<bool> spatial_aq;
    int vbv_increase_pct = 0;
    nvenc_split_encode split = nvenc_split_encode::disabled;

    bool operator==(const tune_t &) const = default;

    bool built_in() const {
      return *this == tune_t {};
    }
  };

  inline tune_t from_config(const nvenc_config &config) {
    tune_t t;
    if (config.quality_preset_set) {
      t.preset = std::clamp(config.quality_preset, 1, 7);
    }
    if (config.two_pass_set) {
      t.two_pass = config.two_pass;
    }
    if (config.adaptive_quantization_set) {
      t.spatial_aq = config.adaptive_quantization;
    }
    if (config.vbv_percentage_increase_set) {
      t.vbv_increase_pct = std::max(0, config.vbv_percentage_increase);
    }
    t.split = config.split_encode;
    return t;
  }

  /// 退一級最多差幾個 preset。兩眼最多差一級（pair_levels），所以也是兩眼 preset 的最大差距
  inline constexpr int kPresetStep = 3;

  /**
   * 由慢到快的各級，[0]＝使用者要的。每一級：preset 降 kPresetStep（到 P1 為止），full_res 先降成 quarter_res；
   * 到了 P1 再把明確打開的 AQ 拿掉，回到 P1 帶的值（這條路一直以來的設定）。明確關掉的（本來就比較快）不動。
   * VBV 跟編碼快慢無關、split encode 只會更快，每一級都留著。
   * §REVIEW-1224 P4：quarter_res 不單獨算一級。P1＋超低延遲自己就帶 quarter_res（[VIPLE-VR-ENCCFG] 的 driver: multipass=1），
   * 「拿掉明確寫的」沒有比較快，只多一張 IDR。也不改成明確關掉：真的 VR 畫面低 0.9～2.9 dB，那是使用者自己的取捨。
   * 只有一級＝沒有更快的可以退，不把關。
   */
  inline std::vector<tune_t> ladder(const tune_t &wanted) {
    std::vector<tune_t> levels {wanted};
    tune_t t = wanted;
    const auto push = [&] {
      if (!(t == levels.back())) {
        levels.push_back(t);
      }
    };
    while (t.preset > 1 || t.two_pass == nvenc_two_pass::full_resolution) {
      t.preset = std::max(1, t.preset - kPresetStep);
      if (t.two_pass == nvenc_two_pass::full_resolution) {
        t.two_pass = nvenc_two_pass::quarter_resolution;
      }
      push();
    }
    if (t.spatial_aq == true) {
      t.spatial_aq.reset();
      if (t.two_pass == nvenc_two_pass::quarter_resolution) {
        t.two_pass.reset();
      }
      push();
    }
    return levels;
  }

  inline const char *two_pass_name(const std::optional<nvenc_two_pass> &value) {
    if (!value) {
      return "preset";
    }
    switch (*value) {
      case nvenc_two_pass::disabled:
        return "disabled";
      case nvenc_two_pass::quarter_resolution:
        return "quarter_res";
      case nvenc_two_pass::full_resolution:
        return "full_res";
    }
    return "?";
  }

  inline const char *split_name(nvenc_split_encode value) {
    switch (value) {
      case nvenc_split_encode::disabled:
        return "default";  // 沒有設這個欄位，不是真的關（見檔頭）
      case nvenc_split_encode::auto_mode:
        return "auto";
      case nvenc_split_encode::auto_forced:
        return "auto_forced";
      case nvenc_split_encode::two:
        return "two";
      case nvenc_split_encode::three:
        return "three";
      case nvenc_split_encode::native_off:
        return "native_off";
    }
    return "?";
  }

  inline std::string describe(const tune_t &t) {
    return "P" + std::to_string(t.preset) + "/twopass:" + two_pass_name(t.two_pass) + "/aq:" + (!t.spatial_aq ? "preset" : (*t.spatial_aq ? "on" : "off")) +
           "/vbv:+" + std::to_string(t.vbv_increase_pct) + "%/split:" + split_name(t.split);
  }

  /// 一幀的編碼預算：目前更新率的一個週期，留一成給接起來與送出。半速的場次也用全速的週期（編得慢就是多那麼多延遲）
  inline double budget_ms(int hz) {
    return 0.9 * 1000.0 / std::max(1, hz);
  }

  /// 一隻眼（一張卡）的編碼時間把關。note() 只餵一般的幀；want() 問現在該在哪一級
  class speed_guard_t {
  public:
    static constexpr int kSkipFrames = 30;  ///< 剛開、剛換設定之後不算的幀數
    static constexpr int kMinWindow = 60;
    static constexpr double kFarOver = 1.5;  ///< 平均超過預算這麼多倍就直接退到最後一級

    struct window_t {
      int frames = 0;
      int over = 0;  ///< 超過預算的幀數
      double sum_ms = 0;
      double max_ms = 0;
      double budget_ms = 0;

      double avg_ms() const {
        return frames > 0 ? sum_ms / frames : 0;
      }
    };

    /// 編碼器重開、換了設定之後
    void reset() {
      skip_ = kSkipFrames;
      slow_windows_ = 0;
      step_ = 0;
      current_ = {};
      last_ = {};
    }

    /// 一幀編好。busy_ms＝這張卡為這一幀忙了多久。IDR 與等待畫面不要餵（大小不是平常的樣子）
    void note(double busy_ms, int hz) {
      if (busy_ms < 0 || hz <= 0) {
        return;
      }
      const double budget = cuda_tune::budget_ms(hz);
      if (budget != current_.budget_ms) {
        current_ = {};  // 更新率換了：門檻不同，重新起算
        current_.budget_ms = budget;
        slow_windows_ = 0;
        step_ = 0;
      }
      if (skip_ > 0) {
        --skip_;
        return;
      }
      ++current_.frames;
      current_.over += busy_ms > budget ? 1 : 0;
      current_.sum_ms += busy_ms;
      current_.max_ms = std::max(current_.max_ms, busy_ms);
      if (current_.frames < std::max(kMinWindow, hz)) {
        return;
      }
      // 滿一個窗口（約一秒）：平均超過預算、或一成以上的幀超過，就是慢的窗口。連續兩個才退：
      // 退了不會升回來，遊戲讀取時一兩秒內的 GPU 尖峰不可以算
      last_ = current_;
      const bool slow = last_.avg_ms() > budget || last_.over * 10 >= last_.frames;
      slow_windows_ = slow ? slow_windows_ + 1 : 0;
      if (slow_windows_ >= 2) {
        step_ = last_.avg_ms() > budget * kFarOver ? kToLast : 1;
      }
      current_ = {};
      current_.budget_ms = budget;
    }

    /// 該在哪一級（≥ level、≤ last_level）。沒有超過預算就是 level
    int want(int level, int last_level) const {
      if (step_ == 0 || level >= last_level) {
        return level;
      }
      return step_ == kToLast ? last_level : level + step_;
    }

    /// 最近滿的那個窗口（給 log）。還沒有滿過時 frames＝0
    const window_t &last_window() const {
      return last_;
    }

  private:
    static constexpr int kToLast = 1 << 20;
    int skip_ = kSkipFrames;
    int slow_windows_ = 0;
    int step_ = 0;
    window_t current_;
    window_t last_;
  };

  /// 兩眼各自要的級數 → 實際要換到的級數：只往下退，而且兩眼最多差一級（差太多時同一個畫面兩眼清晰度不一樣）。
  /// last＝各自最後一級（驅動不收更快設定的那隻眼，last＝現在這一級，這時才可能差超過一級）。
  /// 開編碼器時就不收使用者設定、改用內建值的那隻眼要算在最後一級（不是 0），另一隻眼才會跟上來
  inline std::array<int, 2> pair_levels(const std::array<int, 2> &current, const std::array<int, 2> &wanted, const std::array<int, 2> &last) {
    std::array<int, 2> base {};
    for (size_t i = 0; i < 2; ++i) {
      base[i] = std::max(current[i], std::min(wanted[i], last[i]));
    }
    std::array<int, 2> out {};
    for (size_t i = 0; i < 2; ++i) {
      out[i] = std::max(base[i], std::min(base[1 - i] - 1, last[i]));
    }
    return out;
  }

  /// 退過的級數留給短時間內重開的編碼器（場次中途重建、來源換卡再換回來），不然每次重開都從最慢的設定再卡一次。
  /// 隔了 kKeepS 秒才重開的算新的場次，從使用者的設定重新量。sticky＝驅動不收場次中途換設定，下次一開始就用退過的
  class level_memory_t {
  public:
    static constexpr double kKeepS = 60.0;

    void remember(const std::string &key, int level, double now_s, bool sticky = false) {
      entry_t &e = entries_[key];
      const bool live = e.sticky || now_s - e.at_s <= kKeepS;
      e.level = live ? std::max(e.level, level) : level;
      e.sticky = e.sticky || sticky;
      e.at_s = now_s;
    }

    /// 沒有退過、或隔太久：0
    int recall(const std::string &key, double now_s) const {
      const auto it = entries_.find(key);
      if (it == entries_.end() || (!it->second.sticky && now_s - it->second.at_s > kKeepS)) {
        return 0;
      }
      return it->second.level;
    }

  private:
    struct entry_t {
      int level = 0;
      double at_s = -1e18;
      bool sticky = false;
    };

    std::unordered_map<std::string, entry_t> entries_;
  };

}  // namespace nvenc::cuda_tune
