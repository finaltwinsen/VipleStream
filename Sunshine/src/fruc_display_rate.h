/**
 * @file src/fruc_display_rate.h
 * @brief §FRUC-HOSTHZ：主機協力補幀的場次，主機螢幕要開到送出幀率的幾倍（純函式，Windows 與 Linux 共用）。
 *
 * 補幀只需要主機送一半的張數，但主機螢幕也跟著降成一半時，開垂直同步的遊戲就只畫一半，反應時間變成兩倍。
 * 2026-12-27 在主機上量「滑鼠移動到畫面畫好」，同一場裡輪流切：
 *   - 開垂直同步、顯示卡很閒的畫面：60 Hz 79 ms，120 Hz 40 ms。
 *   - 沒限幀、顯示卡吃滿的遊戲：60 Hz 136 ms，120 Hz 155 ms（三輪都是 120 比較慢）。
 * 所以不能一律開兩倍，要看這個遊戲跑在一倍時顯示卡還有沒有餘裕。螢幕模式中途不切（畫面會閃），由上一場決定這一場。
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace fruc_display_rate {
  /**
   * @brief 主機螢幕更新率相對於送出幀率的倍數；1＝不動。
   *
   * 三倍場次中途會在 1/3 與 1/2 之間換幀率，更新率卻是開場就定的：三倍時兩種都整除得到。
   * 送出幀率在 50 以下、又沒說是三倍的，分不出是哪一種，也用三倍。
   * @param has_headroom 已經知道這個遊戲在一倍時顯示卡有餘裕（見 learn）。只影響兩倍補幀的場次。
   */
  constexpr int multiplier(double stream_fps, bool server_assisted_fruc, bool triple, bool has_headroom = false) {
    if (!server_assisted_fruc || !(stream_fps > 0)) {
      return 1;
    }
    if (triple || stream_fps <= 50.0) {
      return 3;
    }
    return has_headroom ? 2 : 1;
  }

  /**
   * @brief 這一場適不適合開兩倍（還要看遊戲有沒有餘裕）。
   * @param viewer_locked 沒開補幀，而且觀看端每個更新週期剛好顯示一張（§VIEW-PHASE）：主機螢幕要比串流快，
   *        才有空間微調擷取的時刻，讓每張剛好趕在觀看端更新之前到；一倍時主機與觀看端的時鐘差只能一路漂。
   */
  constexpr bool may_double(double stream_fps, bool server_assisted_fruc, bool triple, bool viewer_locked) {
    if (server_assisted_fruc) {
      return multiplier(stream_fps, true, triple, true) == 2;
    }
    return viewer_locked && stream_fps > 50.0;
  }

  /**
   * @brief 顯示器實際給得出的更新率（模式表裡最接近的）能不能用。
   *
   * 兩倍的場次要剛好是整數倍：60 張從 144 Hz 裡挑，有時隔兩格、有時隔三格，看起來會一頓一頓，不如留在 60 Hz。
   * 三倍的場次照原本的規則，到得了三倍就用。
   */
  inline bool usable(double display_hz, double stream_fps, int mult) {
    if (mult <= 1 || !(stream_fps > 0) || display_hz < stream_fps * mult - 0.5) {
      return false;
    }
    if (mult != 2) {
      return true;
    }
    const double ratio = display_hz / stream_fps;
    return std::fabs(ratio - std::round(ratio)) < 0.02;
  }

  /// 記在每個「遊戲＋尺寸＋幀率」上的結論
  enum class state_e {
    unknown,  ///< 還沒看過：照送出的幀率
    raise,  ///< 有餘裕：開兩倍
    full  ///< 開過兩倍、顯示卡吃滿：不再開
  };

  /// 前幾個 10 秒視窗不算（啟動、載入），剩下的要有這麼多個才下結論
  inline constexpr std::size_t k_skip_windows = 2;
  inline constexpr std::size_t k_min_windows = 4;
  /// 一倍時的中位數在這以下才試兩倍。顯示卡閒的時候會降頻，看起來比實際忙，所以不是 50
  inline constexpr double k_raise_below_pct = 65.0;
  /// 兩倍時的中位數到這裡就算吃滿
  inline constexpr double k_full_above_pct = 90.0;

  /**
   * @brief 一場結束後的新結論。
   * @param raised 這一場螢幕是不是開在兩倍。
   * @param load_pct 每 10 秒一個的顯示卡使用率。
   */
  inline state_e learn(state_e before, bool raised, std::vector<double> load_pct) {
    if (load_pct.size() < k_skip_windows + k_min_windows) {
      return before;
    }
    load_pct.erase(load_pct.begin(), load_pct.begin() + k_skip_windows);
    std::sort(load_pct.begin(), load_pct.end());
    const double mid = load_pct[load_pct.size() / 2];
    if (raised) {
      return mid >= k_full_above_pct ? state_e::full : state_e::raise;
    }
    if (before == state_e::unknown && mid <= k_raise_below_pct) {
      return state_e::raise;
    }
    // 決定要開、但這一場顯示器給不出來：變忙了就收回
    return before == state_e::raise && mid > k_raise_below_pct ? state_e::unknown : before;
  }
}  // namespace fruc_display_rate
