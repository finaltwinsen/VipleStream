/**
 * @file src/flat_mv_layout.h
 * @brief §FLAT-MV-LAYOUT：主機有黑邊或螢幕旋轉時，把擷取貼圖的動態向量對齊到送出去的編碼影像。
 *
 * 只用標準 C++ 與 flat_mv_wire.h，不含平台標頭，方便單元測試。
 * client 一律把標頭的 src_w×src_h 當成鋪滿整張編碼影像來換算；這裡在主機端先將向量轉正、
 * 並在等比置中留黑邊的兩側補上零向量格，同時更新標頭的網格與來源尺寸，client 不必修改。
 */
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "flat_mv_wire.h"

namespace flat_mv_layout {

  struct layout_t {
    int rotation = 0;  ///< 0／1／2／3＝桌面相對擷取貼圖順時針 0／90／180／270 度（DXGI rotation − 1；UNSPECIFIED 當 0）
    int pad_x = 0;  ///< 左右各補幾格零向量
    int pad_y = 0;  ///< 上下各補幾格
    int grid_w = 0, grid_h = 0;  ///< 轉正＋補格之後的網格
    int src_w = 0, src_h = 0;  ///< 寫進標頭的來源尺寸

    bool identity() const {
      return rotation == 0 && pad_x == 0 && pad_y == 0;
    }
  };

  /**
   * @brief 計算向量轉正與黑邊補格計畫。
   * @param src_w, src_h 擷取貼圖尺寸（轉正前）。
   * @param grid_w, grid_h 原始向量網格尺寸（轉正前）。
   * @param cell 每格像素數（2^cell_log2）。
   * @param enc_w, enc_h 編碼輸出影像尺寸（0＝不知道或該路徑非等比置中＝不補格）。
   * @param rotation 0／1／2／3＝桌面相對擷取貼圖順時針 0／90／180／270 度。
   */
  inline layout_t plan(int src_w, int src_h, int grid_w, int grid_h, int cell, int enc_w, int enc_h, int rotation) {
    if (src_w <= 0 || src_h <= 0 || grid_w <= 0 || grid_h <= 0 || cell <= 0) {
      return layout_t {0, 0, 0, grid_w, grid_h, src_w, src_h};
    }
    const int rot = (rotation >= 0 && rotation <= 3) ? rotation : 0;
    const bool swap = (rot == 1 || rot == 3);
    const int gw = swap ? grid_h : grid_w;
    const int gh = swap ? grid_w : grid_h;
    // 最後一格可能不滿 cell 像素，旋轉後不滿的那一側會翻到另一邊；有旋轉時改用網格完整範圍對齊。
    const int w = (rot == 0) ? src_w : (gw * cell);
    const int h = (rot == 0) ? src_h : (gh * cell);
    layout_t out {rot, 0, 0, gw, gh, w, h};
    if (enc_w <= 0 || enc_h <= 0) {
      return out;
    }

    const double sw = static_cast<double>(enc_w) / static_cast<double>(w);
    const double sh = static_cast<double>(enc_h) / static_cast<double>(h);
    const double scalar = sw < sh ? sw : sh;
    const double off_x = (static_cast<double>(enc_w) / scalar - static_cast<double>(w)) * 0.5;
    const double off_y = (static_cast<double>(enc_h) / scalar - static_cast<double>(h)) * 0.5;
    const double px_d = off_x > 0.0 ? std::round(off_x / static_cast<double>(cell)) : 0.0;
    const double py_d = off_y > 0.0 ? std::round(off_y / static_cast<double>(cell)) : 0.0;
    if (px_d > flat_mv_wire::k_max_grid || py_d > flat_mv_wire::k_max_grid) {
      return out;
    }
    const int pad_x = static_cast<int>(px_d);
    const int pad_y = static_cast<int>(py_d);
    const int new_gw = gw + 2 * pad_x;
    const int new_gh = gh + 2 * pad_y;
    const std::int64_t new_sw = static_cast<std::int64_t>(w) + 2LL * pad_x * cell;
    const std::int64_t new_sh = static_cast<std::int64_t>(h) + 2LL * pad_y * cell;
    if (new_gw > flat_mv_wire::k_max_grid || new_gh > flat_mv_wire::k_max_grid || new_sw > 65535 || new_sh > 65535) {
      return out;
    }
    // 已發佈的 Vulkan client（vkfruc.cpp m_SrvFieldMaxCells，2.0.382 起）只配 ((w+7)/8+2)*((h+7)/8+2) 格（w×h＝串流解析度），超過整張不用、整場停在平均混合
    const std::int64_t vk_cap_raw = static_cast<std::int64_t>((enc_w + 7) / 8 + 2) * ((enc_h + 7) / 8 + 2);
    const std::int64_t vk_cap = vk_cap_raw < 16 ? 16 : vk_cap_raw;
    if (static_cast<std::int64_t>(new_gw) * new_gh > vk_cap) {
      return out;
    }
    out.pad_x = pad_x;
    out.pad_y = pad_y;
    out.grid_w = new_gw;
    out.grid_h = new_gh;
    out.src_w = static_cast<int>(new_sw);
    out.src_h = static_cast<int>(new_sh);
    return out;
  }

  /// 取負號時避免 -(-32768) 溢位，夾成 32767。
  inline std::int16_t neg_i16(std::int16_t v) {
    return v == INT16_MIN ? INT16_MAX : static_cast<std::int16_t>(-v);
  }

  /**
   * @brief 依 plan() 的結果將向量場轉正並置中填入補格後的輸出陣列（四周黑邊為 0）。
   * 對應關係與 platform/windows/display_ram_rotate.h 及 base_vs.hlsl 一致（W、H 為轉正後網格寬高）。
   */
  inline void apply(const layout_t &l, const std::int16_t *qx, const std::int16_t *qy, int grid_w, int grid_h, std::vector<std::int16_t> &ox, std::vector<std::int16_t> &oy) {
    const std::size_t total = (l.grid_w > 0 && l.grid_h > 0) ? static_cast<std::size_t>(l.grid_w) * static_cast<std::size_t>(l.grid_h) : 0;
    ox.assign(total, 0);
    oy.assign(total, 0);
    if (!qx || !qy || grid_w <= 0 || grid_h <= 0 || total == 0) {
      return;
    }
    const bool swap = (l.rotation == 1 || l.rotation == 3);
    const int W = swap ? grid_h : grid_w;
    const int H = swap ? grid_w : grid_h;
    if (l.pad_x < 0 || l.pad_y < 0 || W + l.pad_x > l.grid_w || H + l.pad_y > l.grid_h) {
      return;
    }
    for (int y = 0; y < H; ++y) {
      for (int x = 0; x < W; ++x) {
        int tx;
        int ty;
        switch (l.rotation) {
          case 1:  // 90 度：桌面 (x, y) ← 貼圖 (y, W-1-x)
            tx = y;
            ty = W - 1 - x;
            break;
          case 2:  // 180 度：桌面 (x, y) ← 貼圖 (W-1-x, H-1-y)
            tx = W - 1 - x;
            ty = H - 1 - y;
            break;
          case 3:  // 270 度：桌面 (x, y) ← 貼圖 (H-1-y, x)
            tx = H - 1 - y;
            ty = x;
            break;
          default:  // 0 度
            tx = x;
            ty = y;
            break;
        }
        const std::size_t si = static_cast<std::size_t>(ty) * static_cast<std::size_t>(grid_w) + static_cast<std::size_t>(tx);
        const std::size_t di = static_cast<std::size_t>(y + l.pad_y) * static_cast<std::size_t>(l.grid_w) + static_cast<std::size_t>(x + l.pad_x);
        const std::int16_t vx = qx[si];
        const std::int16_t vy = qy[si];
        switch (l.rotation) {
          case 1:
            ox[di] = neg_i16(vy);
            oy[di] = vx;
            break;
          case 2:
            ox[di] = neg_i16(vx);
            oy[di] = neg_i16(vy);
            break;
          case 3:
            ox[di] = vy;
            oy[di] = neg_i16(vx);
            break;
          default:
            ox[di] = vx;
            oy[di] = vy;
            break;
        }
      }
    }
  }

}  // namespace flat_mv_layout

// ---------------------------------------------------------------- §FLAT-MV-HALFPEL
// 半格候選（Windows／Linux 共用規則，只用標準 C++）：
//   wire 的 step_q3 是 1/8 px 單位；目前的 step_q3=8 是 1 px，改成 4 就是 0.5 px，
//   舊 client 本來就照標頭的 step_q3 乘，不必改格式。
//   最後一級（cs_final／flat_mv_final）以雙線性取樣試整數位移周圍的八個半格候選，
//   只有分數比整數中心好過 k_margin 才換，平坦區與靜止區保持整數。
//   縮圖級來源（小於 k_min_width×k_min_height）直接跳過；其餘場次照每秒量到的成本與預算，
//   超標先跳過半格（不要讓它把自動停用提前觸發），連續 calm 秒回到低負載才再開。
namespace flat_mv_halfpel {
  constexpr uint32_t k_flag_halfpel = 4u;  ///< cb flags b2：這一趟 cs_final／flat_mv_final 要跑半格候選
  constexpr uint8_t k_step_q3_half = 4;    ///< wire step_q3：4/8＝0.5 原始像素
  constexpr uint8_t k_step_q3_full = 8;    ///< wire step_q3：8/8＝1 原始像素
  constexpr float k_margin = 0.0015f;      ///< 半格候選要比整數中心好超過這個平均絕對差才採用（偏好整格）
  constexpr int k_min_width = 640;         ///< 縮圖級來源（小於這個尺寸）不跑半格
  constexpr int k_min_height = 360;
  constexpr double k_window_high_ratio = 0.30;  ///< 每秒平均成本超過幀預算的這個比例：跳過半格（自動停用門檻是 0.40）
  constexpr double k_window_low_ratio = 0.20;   ///< 低於這個比例連續 k_calm_windows 秒才恢復半格
  constexpr int k_calm_windows = 3;
  constexpr int k_bad_windows_to_stop = 3;  ///< 同一場反覆超過門檻這麼多次（每次都已先跳過）：這一場不再試半格

  /// 這一場的來源夠大、值得跑半格候選。縮圖級（小於 640×360）省下這一步。
  inline bool geometry_ok(bool half_input, int src_w, int src_h) {
    (void) half_input;
    return src_w >= k_min_width && src_h >= k_min_height;
  }

  /// 每個量化單位是幾個估計器像素：原尺寸時 1 原始像素＝1 估計器像素，縮一半時 1 原始像素＝0.5 估計器像素。
  /// halfpel 開＝原始畫面半格。
  inline float quant_step(bool half_input, bool halfpel) {
    const float original_px = half_input ? 0.5f : 1.0f;
    return halfpel ? original_px * 0.5f : original_px;
  }

  /// 寫進 flat_mv_wire::header_t::step_q3 的值（原始像素的 1/8 為單位）。
  inline uint8_t step_q3(bool halfpel) {
    return halfpel ? k_step_q3_half : k_step_q3_full;
  }

  /// 每秒成本窗口決定要不要跑半格；與 fruc_srv_auto 的自動停用分開（只先降半格，不影響停用計數）。
  struct gate_t {
    bool geometry = true;
    bool time_ok = true;
    bool stopped = false;
    int calm_windows = 0;
    int bad_windows = 0;

    void reset(bool geometry_ok_now) {
      geometry = geometry_ok_now;
      time_ok = geometry_ok_now;
      stopped = false;
      calm_windows = 0;
      bad_windows = 0;
    }

    /// 同一場重建資源（內顯加粗格子、來源換尺寸）：夠不夠大沒變就保留先前量到的結果，已經停掉的不會又打開
    void resize(bool geometry_ok_now) {
      if (geometry_ok_now != geometry) {
        reset(geometry_ok_now);
      }
    }

    void force_time_off() {
      time_ok = false;
      calm_windows = 0;
    }

    bool enabled() const {
      return geometry && time_ok && !stopped;
    }

    void observe_window(double avg_cost_ms, double budget_ms) {
      if (!geometry) {
        time_ok = false;
        calm_windows = 0;
        return;
      }
      if (stopped || budget_ms <= 0.0 || avg_cost_ms < 0.0) {
        return;
      }
      if (avg_cost_ms > budget_ms * k_window_high_ratio) {
        time_ok = false;
        calm_windows = 0;
        if (++bad_windows >= k_bad_windows_to_stop) {
          stopped = true;
        }
      } else if (avg_cost_ms < budget_ms * k_window_low_ratio) {
        if (!time_ok) {
          if (++calm_windows >= k_calm_windows) {
            time_ok = true;
            calm_windows = 0;
          }
        } else {
          calm_windows = 0;
        }
      } else {
        calm_windows = 0;
      }
    }
  };

}  // namespace flat_mv_halfpel
