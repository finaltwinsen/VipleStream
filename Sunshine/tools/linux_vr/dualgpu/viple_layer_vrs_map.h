// SPDX-License-Identifier: GPL-3.0-only
// 異色瞳不對稱：密度附件的一格離「弱卡那隻眼的中心」多遠。純函式（tests/unit/test_dualgpu_vrs_map.cpp）
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace vrsmap {
  /// 弱卡那隻眼在繪圖目標裡的位置
  enum kind_e : uint8_t {
    whole = 0,  ///< 整張都是它：兩眼各畫一張，或一次畫兩眼時的其中一層
    right_half = 1,  ///< 兩眼並排在同一張，它是右半
  };

  /**
   * @brief 像素 (px, py) 的橢圓距離：眼睛中心＝0、上下左右邊緣＝1。
   * 並排時左半不是弱卡畫的那隻眼（只有全畫面的繪圖會碰到），一律回 0＝維持 1x1。
   */
  inline float radius(float px, float py, uint32_t w, uint32_t h, kind_e kind) {
    const float half_w = kind == right_half ? w * 0.25f : w * 0.5f;
    const float mid_x = kind == right_half ? w * 0.75f : w * 0.5f;
    if (kind == right_half && px < w * 0.5f) return 0.0f;
    const float cx = (px - mid_x) / half_w, cy = (py - h * 0.5f) / (h * 0.5f);
    return std::sqrt(cx * cx + cy * cy);
  }

  /// 像素 (px, py) 離「眼睛中心偏移 (cx, cy)」的橢圓距離（cx／cy 以半寬、半高＝1，x 右正、y 下正）。
  /// 並排時左半不是弱卡畫的那隻眼，一律回 0＝維持 1x1。
  inline float radius_at(float px, float py, uint32_t w, uint32_t h, kind_e kind, float cx, float cy) {
    const float half_w = kind == right_half ? w * 0.25f : w * 0.5f;
    const float mid_x = kind == right_half ? w * 0.75f : w * 0.5f;
    if (kind == right_half && px < w * 0.5f) return 0.0f;
    const float nx = (px - mid_x) / half_w, ny = (py - h * 0.5f) / (h * 0.5f);
    const float dx = nx - cx, dy = ny - cy;
    return std::sqrt(dx * dx + dy * dy);
  }

  // ── §ASYM-VRS-GAZE：清晰的 1x1 區跟著視線走 ────────────────────────────────────────
  // 中心格點：9×9，涵蓋 ±0.6（半寬＝1），間隔 0.15。格點量化誤差（含遲滯的 0.6 格，取對角）加進 1x1 半徑，
  // 視線落在格點附近時，周圍 gaze_center 的圓一定還在 1x1 區內。
  inline constexpr int kGridN = 9;
  inline constexpr float kGridHalf = 0.6f;
  inline constexpr float kGridStep = 2.0f * kGridHalf / static_cast<float>(kGridN - 1);
  inline constexpr int kGridCount = kGridN * kGridN;
  inline constexpr float kKeepCells = 0.6f;  ///< 遲滯：離目前格點超過 0.6 格才換格
  inline constexpr float kQuantDiag = kGridStep * kKeepCells * 1.4142135623730951f;  ///< 視線離採用中的格點最遠多少（要算遲滯，不是半格）
  inline constexpr int64_t kGazeFreshNs = 250'000'000LL;  ///< 主機收到的視線超過這麼久＝失效
  inline constexpr int64_t kGazeHoldNs = 300'000'000LL;  ///< 失效後先維持最後位置這麼久，之後退回中央

  inline float grid_pos(int i) {
    return -kGridHalf + kGridStep * static_cast<float>(i);
  }

  /// 最近的格點（超出格點範圍夾到邊上；非有限值回中央）
  inline int grid_nearest(float v) {
    if (!std::isfinite(v)) return kGridN / 2;
    const long i = std::lround((v + kGridHalf) / kGridStep);
    if (i < 0) return 0;
    if (i >= kGridN) return kGridN - 1;
    return static_cast<int>(i);
  }

  /// 格點 (ix, iy) 對應的附件層：0＝中央＋一般半徑（原本那張），1 起＝9×9 格點
  inline int grid_layer(int ix, int iy) {
    return 1 + iy * kGridN + ix;
  }

  /// 帶遲滯的選格：目前格點離視線超過 0.6 格才換到最近的格點；ix／iy < 0 或非有限值時直接選最近的
  inline void grid_pick(float x, float y, int &ix, int &iy) {
    if (ix < 0 || ix >= kGridN) ix = grid_nearest(x);
    else if (std::isfinite(x) && std::fabs(x - grid_pos(ix)) > kKeepCells * kGridStep) ix = grid_nearest(x);
    if (iy < 0 || iy >= kGridN) iy = grid_nearest(y);
    else if (std::isfinite(y) && std::fabs(y - grid_pos(iy)) > kKeepCells * kGridStep) iy = grid_nearest(y);
  }

  /// 視線格的 1x1 半徑：要求的半徑再加格點量化誤差（含遲滯，取對角）
  inline float widen_radius(float clear_radius) {
    return clear_radius + kQuantDiag;
  }

  /// 格點 (ix, iy) 的選格範圍內，視線離格點最遠的距離：內部格＝遲滯範圍（0.6 格）的對角；邊緣格要算到畫面邊緣（±limit）
  inline float cell_quant_error(int ix, int iy, float limit = 1.0f) {
    auto axis = [limit](int i) {
      const float g = grid_pos(i);
      const float lo = i == 0 ? -limit : std::max(-limit, g - kKeepCells * kGridStep);
      const float hi = i == kGridN - 1 ? limit : std::min(limit, g + kKeepCells * kGridStep);
      return std::max(std::fabs(lo - g), std::fabs(hi - g));
    };
    const float ex = axis(ix), ey = axis(iy);
    return std::sqrt(ex * ex + ey * ey);
  }

  /// 某一格視線層的 1x1 半徑：視野要求的半徑再加那一格的最壞量化誤差
  inline float widen_radius_cell(float clear_radius, int ix, int iy, float limit = 1.0f) {
    return clear_radius + cell_quant_error(ix, iy, limit);
  }

  /// 離中心距離 dist 的一格屬於第幾級（0＝1x1、1＝2x1、2＝2x2、3＝4x4），依 clear_radius 與 ring 分圈，夾在 max_level
  inline int level_for(float dist, float clear_radius, float ring, int max_level) {
    int lv = 0;
    if (dist >= clear_radius) lv = 1;
    if (dist >= clear_radius + ring) lv = 2;
    if (dist >= clear_radius + 2.0f * ring) lv = 3;
    return lv > max_level ? max_level : lv;
  }

  /// 視線方向 tan（tx 右正、ty 上正）→ 眼睛畫面的 NDC（x 右正、y 下正）。
  /// fov 是四邊的 tan 大小（left、right、up、down 都是正）：不對稱視野時光軸不一定是畫面中心。
  inline bool tan_to_ndc(float tx, float ty, float left, float right, float up, float down, float *out_x, float *out_y) {
    if (!std::isfinite(tx) || !std::isfinite(ty)) return false;
    if (!(left > 0.0f) || !(right > 0.0f) || !(up > 0.0f) || !(down > 0.0f)) return false;
    if (!std::isfinite(left) || !std::isfinite(right) || !std::isfinite(up) || !std::isfinite(down)) return false;
    const float ew = left + right, eh = up + down;
    if (!(ew > 1e-6f) || !(eh > 1e-6f)) return false;
    const float nx = 2.0f * ((tx + left) / ew) - 1.0f;
    const float ny = 2.0f * ((up - ty) / eh) - 1.0f;
    if (!std::isfinite(nx) || !std::isfinite(ny)) return false;
    if (out_x) *out_x = nx;
    if (out_y) *out_y = ny;
    return true;
  }

  /// 視線狀態機的累積狀態（純資料，不碰時鐘；呼叫端每一幀帶 now_ns 進來）
  struct gaze_state_t {
    bool have = false;  ///< 這一場曾經有過有效視線（才有「最後位置」可以維持）
    bool holding = false;  ///< 失效但在 300 ms 維持期內
    bool fallback = true;  ///< 現在用中央＋一般半徑那張（層 0）
    int ix = kGridN / 2, iy = kGridN / 2;  ///< 最後一次採用的格點
    int64_t invalid_since_ns = 0;
    uint64_t frames = 0, valid_frames = 0, switches = 0, fallbacks = 0;
  };

  /// 一幀的選層結果：layer 0＝中央＋一般半徑；1..kGridCount＝格點
  struct gaze_step_t {
    bool use_gaze = false;
    int layer = 0;
    int ix = kGridN / 2, iy = kGridN / 2;
    bool switched = false;
    bool fell_back = false;
    bool valid = false;
  };

  inline int64_t gaze_age_ns(int64_t arrival_ns, int64_t now_ns) {
    return now_ns >= arrival_ns ? now_ns - arrival_ns : 0;
  }

  /**
   * @brief 視線失效狀態機。raw_valid＝來源（旗標／閉眼／沒有資料）說這筆有效；x、y 是 NDC（右正、下正），
   * arrival_ns＝主機收到的時刻。超過 250 ms 或非有限值也算失效。失效時先維持最後位置 300 ms，之後退回層 0；
   * 一恢復有效立刻回到視線層。
   */
  inline gaze_step_t gaze_step(gaze_state_t &s, bool raw_valid, float x, float y, int64_t arrival_ns, int64_t now_ns) {
    gaze_step_t out;
    ++s.frames;
    const bool finite = std::isfinite(x) && std::isfinite(y);
    const bool fresh = raw_valid && finite && arrival_ns > 0 && gaze_age_ns(arrival_ns, now_ns) <= kGazeFreshNs;
    if (fresh) {
      ++s.valid_frames;
      s.invalid_since_ns = 0;
      s.holding = false;
      if (!s.have) {
        s.have = true;
        s.ix = grid_nearest(x);
        s.iy = grid_nearest(y);
      } else {
        const int ox = s.ix, oy = s.iy;
        grid_pick(x, y, s.ix, s.iy);
        out.switched = s.ix != ox || s.iy != oy;
        if (out.switched) ++s.switches;
      }
      s.fallback = false;
      out.use_gaze = true;
      out.ix = s.ix;
      out.iy = s.iy;
      out.layer = grid_layer(s.ix, s.iy);
      out.valid = true;
      return out;
    }
    if (!s.have) {
      s.fallback = true;
      s.holding = false;
      return out;
    }
    if (!s.fallback) {
      if (!s.holding) {
        s.holding = true;
        s.invalid_since_ns = now_ns;
      }
      const int64_t held = now_ns >= s.invalid_since_ns ? now_ns - s.invalid_since_ns : 0;
      if (held >= kGazeHoldNs) {
        s.fallback = true;
        s.holding = false;
        ++s.fallbacks;
        out.fell_back = true;
        return out;
      }
      out.use_gaze = true;
      out.ix = s.ix;
      out.iy = s.iy;
      out.layer = grid_layer(s.ix, s.iy);
      return out;
    }
    return out;
  }

  /// 弱卡實際用的多重取樣數：cap 是上限（0＝不限）。只往下壓，不會把沒開的變成有開
  inline uint32_t cap_samples(uint32_t n, uint32_t cap) {
    return cap && n > cap ? cap : n;
  }

  /// 設定值：只收 2、4；其他（含 off、1、8）都是 0＝不限。1 倍的來源不能 resolve，所以不收
  inline uint32_t parse_cap(const char *v) {
    return v && v[1] == 0 && (v[0] == '2' || v[0] == '4') ? (uint32_t) (v[0] - '0') : 0;
  }
}  // namespace vrsmap
