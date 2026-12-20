/**
 * @file src/vr/vr_dual_consist.h
 * @brief §VR-DUAL-CONSIST（2026-12-12）：一卡一眼場次的兩眼一致性檢查——純邏輯。
 *
 * server 每隔約 2 秒把左右眼縮成 64×64 灰階（取樣在編碼前的 CPU 端，見 nvenc_cuda.cpp／display_linux_vr.cpp），
 * 比對平均亮度比、容許左右眼視差的水平位移後的相關係數，以及單眼全黑／全單色。抓「一隻眼畫錯但不是全黑」
 * （例：Windows 上 Assetto Corsa Competizione 右眼平均亮度約 27、左眼約 51）。
 *
 * 2026-12-13 第二輪：相關係數改成先 2×2 低通再算（高頻場景的正常相關不會掉太低）；另外算低通後
 * 16×16 區塊相關的第 25 百分位，抓「整張仍有部分相似、但局部結構對不上」的錯解析度／錯張。
 * 低通把 1 px 週期細紋平均成常數時（變異數不足）退回原始縮圖，避免棋盤格場景誤判。
 * 取樣由同一個 dual_sample_scheduler_t 每 2 秒發一個序號，兩眼在同一幀一起取，不再各自計時。
 *
 * 2026-12-13 第四輪：C3 實測發現 16×16 區塊 p25 對正常的一卡一眼太嚴（Pixel Dungeon 的
 * 0.01–0.27 都是正常畫面，整體 corr 0.80–0.94）。區塊 p25 改為只記錄、不參與判定；判定改用
 * 「梯度區塊相關」：4×4 低通後取 |dx|+|dy|，每個 16×16 區塊在整體最佳位移 ±3 內各自找最佳位移，
 * 取第 25 百分位。正常畫面不同深度的視差可以在區塊內對齊；一眼被放大／縮小時邊緣間距改變，
 * 區塊內怎麼平移都對不齊，分數會掉到 0.20 以下（離線重算：正常最低 0.49，放大 1.15 倍 6/21、
 * 1.25 倍 13/21、錯張 19/21）。整體 corr 低於 min_corr 仍然直接算不一致。
 *
 * 先只記錄、不自動退回單卡：連續 N 次不一致印一行警告，每 10 秒一行摘要，結果接到相容結果紀錄
 * （匿名 log 的 [VIPLE-VR-COMPAT] outcome 行與 vrCompat= 摘要）。
 * 門檻是從 CachyOS 白名單遊戲的一卡一眼正常場次分布訂的（見報告）。
 *
 * 2026-12-16 §DUAL-CONSIST-FOV：2.1.16 真頭盔實測，畫面正常的場次有三到七成樣本被判成不一致。原因與修法：
 *  - 頭盔視錐不對稱，無限遠的點在兩眼縮圖上本來就差約 11 px，±10 的搜尋對不齊。有場次 FOV 時改成以
 *    「無限遠視差」為中心搜尋 [中心−shift_near, 中心+shift_far]（近物視差只會往負的方向加）；沒有 FOV 照舊 ±shift_range。
 *  - 最佳位移貼在近物端邊界、整體相關過、只有梯度不過＝多半是還沒對齊，記成 unsure（不算不一致、不動連續計數）。
 *  - 兩眼平均都 ≤dark_mean（40）＝暗場，只判整體相關；「一眼全黑」要一眼 ≤black_mean 而且另一眼 >dark_mean。
 *  - 亮度差小於 min_mean_diff（12 階）不判比值。
 *  - 兩眼低通後標準差都小於 flat_std＝畫面太平，不判結構。
 *  - 新增「一眼停格」（eye_freeze_tracker_t）：一眼連續 3 個樣本完全相同、另一眼兩次都有明顯變化。
 *  判定本身抽成 judge_consist()（只吃量測值），之後可以拿 log 的欄位離線重算。
 *
 * 2026-12-20 §DUAL-CONSIST-DRIFT：縮圖改成面積平均（§DUAL-CONSIST-AREA）之後，正常畫面的數值高而且穩，第二張卡的右眼
 * 少畫三分之一時數值明顯變差卻還在絕對門檻之上（見 consist_drift_t）。另外加一個「跟這一場自己先前的水準比」的偵測：
 * 明顯掉下來就請驅動層核對一次，不改樣本的 ok／bad。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace vr::compat {

  inline constexpr int kThumbEdge = 64;
  inline constexpr std::size_t kThumbSamples = static_cast<std::size_t>(kThumbEdge) * kThumbEdge;

  using thumb_t = std::array<uint8_t, kThumbSamples>;

  /// §DUAL-CONSIST-AREA：從已拷回 CPU 的 rows_copied 列 Y 平面（每列 width bytes、pitch 可大於 width）做面積平均成 64×64。
  /// 原本 16 列＋每格 2 點的點取樣對 2160→64 混疊嚴重：2026-12-20 真頭盔 2245 對同步錄影中 grad 最低掉到 0.15（0.58% 誤判 <0.20）；
  /// 改 128 列＋整格平均後 grad 中位由 0.56 升到 0.84、最低 0.61、0 誤判。rows_copied < 64 時垂直方向仍重複使用列。
  inline bool thumb_from_y_rows(const uint8_t *rows, std::size_t row_pitch, int width, int height, int rows_copied, thumb_t &out) {
    if (rows == nullptr || width < kThumbEdge || height < kThumbEdge || rows_copied <= 0 || row_pitch < static_cast<std::size_t>(width)) {
      return false;
    }
    for (int j = 0; j < kThumbEdge; ++j) {
      const int y0 = j * rows_copied / kThumbEdge;
      const int y1 = rows_copied >= kThumbEdge ? (j + 1) * rows_copied / kThumbEdge : y0 + 1;
      const uint32_t row_count = static_cast<uint32_t>(y1 - y0);
      for (int i = 0; i < kThumbEdge; ++i) {
        const int x0 = i * width / kThumbEdge;
        const int x1 = (i + 1) * width / kThumbEdge;
        uint32_t sum = 0;
        for (int y = y0; y < y1; ++y) {
          const uint8_t *row = rows + static_cast<std::size_t>(y) * row_pitch;
          for (int x = x0; x < x1; ++x) {
            sum += row[x];
          }
        }
        const uint32_t count = static_cast<uint32_t>(x1 - x0) * row_count;
        out[static_cast<std::size_t>(j) * kThumbEdge + i] = static_cast<uint8_t>((sum + count / 2u) / count);
      }
    }
    return true;
  }

  /// 從 BGRA8 的 64 列（Windows 的 staging 讀回）取 64×64 灰階（BT.709）。
  inline bool thumb_from_bgra_rows(const uint8_t *rows, std::size_t row_pitch, int width, int height, thumb_t &out) {
    if (rows == nullptr || width < kThumbEdge || height < kThumbEdge || row_pitch < static_cast<std::size_t>(width) * 4u) {
      return false;
    }
    for (int j = 0; j < kThumbEdge; ++j) {
      const uint8_t *row = rows + static_cast<std::size_t>(j) * row_pitch;
      for (int i = 0; i < kThumbEdge; ++i) {
        const int x = (2 * i + 1) * width / (2 * kThumbEdge);
        const std::size_t off = static_cast<std::size_t>(x) * 4u;
        const float b = row[off + 0];
        const float g = row[off + 1];
        const float r = row[off + 2];
        out[static_cast<std::size_t>(j) * kThumbEdge + i] = static_cast<uint8_t>(std::clamp(static_cast<int>(0.2126f * r + 0.7152f * g + 0.0722f * b + 0.5f), 0, 255));
      }
    }
    return true;
  }

  struct consist_limits_t {
    // 與 config.h 的 vr.dual_consist_min_* 預設一致；設定值非法時 dual_consist_limits() 也退回這裡。
    double min_ratio = 0.85;        ///< 左／右平均亮度比低於這個或高於 1/min_ratio＝一隻眼偏暗／偏亮
    double min_corr = 0.50;         ///< 低通後、最佳水平位移下的整體相關係數下限
    double min_grad_corr = 0.20;    ///< 4×4 低通後梯度 16×16 區塊（區塊內 ±3 位移）相關的 p25 下限：抓縮放／錯張
    int grad_shift = 3;             ///< 梯度區塊內額外允許的位移（圍繞整體最佳位移）
    double min_block_corr = 0.30;   ///< 低通後 16×16 整體強度區塊相關的 p25（只記錄，不參與判定；C3 正常樣本會低到 0.01）
    int shift_range = 10;           ///< 允許的水平位移（64×64 的像素；±10 ≈ 全寬 16%）
    int black_mean = 24;            ///< 平均亮度不超過這個＝這隻眼全黑（limited range 黑=16）
    int uniform_range = 3;          ///< 最大－最小不超過這個＝這隻眼全單色
    int warn_after = 5;             ///< 連續幾次不一致才印警告（約 10 秒）
    int64_t summary_ms = 10000;
    // ── §DUAL-CONSIST-FOV（2026-12-16）──
    bool shift_centered = false;    ///< 有場次 FOV：搜尋 [shift_center−shift_near, shift_center+shift_far]；false＝±shift_range（舊行為）
    int shift_center = 0;           ///< 無限遠的點在兩眼縮圖上的位移（infinity_shift_from_fov()；對稱 FOV＝0）
    int shift_near = 6;             ///< 往近物方向（更負）多搜幾格：6 px ≈ 0.2 m 的物體（64×ipd/(Z×兩眼 tan 寬) ≈ 1.25/Z）
    int shift_far = 2;              ///< 往遠的方向留的餘量（FOV 四捨五入、overscan、垂直主點差）
    bool shift_keep_range = false;  ///< 縮圖不是整眼的線性畫面（注視點變形／分塊）：中心視窗與 ±shift_range 取聯集
    int dark_mean = 40;             ///< 兩眼平均都不超過這個＝暗場：只判整體相關（不判全黑、亮度比、梯度）
    int min_mean_diff = 12;         ///< 兩眼平均亮度差小於這個（階）不判亮度比
    double flat_std = 6.0;          ///< 兩眼低通後標準差都小於這個＝畫面太平，不判結構
  };

  /// 中心的上限：再大重疊區就不到一半（shifted_corr 要求重疊 ≥32 px）
  inline constexpr int kConsistMaxCenter = 20;

  /// §DUAL-CONSIST-FOV：由場次 FOV 算無限遠的點在兩眼 64×64 縮圖上的位移（compare_thumbs 的 shift 慣例：左眼 x 對右眼 x+shift）。
  /// fov＝tan×10000，左眼 left,right,up,down、右眼同順序（launch_params_t::fov；正負號不拘，取絕對值）。
  /// 無限遠的點在每眼畫面的橫向位置是 tanLeft/(tanLeft+tanRight)。FOV 不合法（任一眼寬度 ≤0）回 false。
  inline bool infinity_shift_from_fov(const std::array<int, 8> &fov, int &center) {
    const double ll = std::abs(static_cast<double>(fov[0]));
    const double lr = std::abs(static_cast<double>(fov[1]));
    const double rl = std::abs(static_cast<double>(fov[4]));
    const double rr = std::abs(static_cast<double>(fov[5]));
    if (!(ll + lr > 0.0) || !(rl + rr > 0.0)) {
      return false;
    }
    const double d = ll / (ll + lr) - rl / (rl + rr);
    center = std::clamp(-static_cast<int>(std::lround(d * kThumbEdge)), -kConsistMaxCenter, kConsistMaxCenter);
    return true;
  }

  /// 這組門檻實際搜尋的位移範圍 [lo, hi]（lo＝近物端）
  inline void consist_shift_window(const consist_limits_t &lim, int &lo, int &hi) {
    const int range = std::max(0, lim.shift_range);
    lo = -range;
    hi = range;
    if (!lim.shift_centered) {
      return;
    }
    const int c = std::clamp(lim.shift_center, -kConsistMaxCenter, kConsistMaxCenter);
    const int clo = c - std::max(0, lim.shift_near);
    const int chi = c + std::max(0, lim.shift_far);
    if (lim.shift_keep_range) {
      lo = std::min(lo, clo);
      hi = std::max(hi, chi);
    } else {
      lo = clo;
      hi = chi;
    }
  }

  enum class consist_status_e : uint8_t {
    ok,
    one_eye_black,     ///< 一眼全黑、另一眼不是
    one_eye_uniform,   ///< 一眼全單色、另一眼有內容
    ratio,             ///< 平均亮度比超出範圍
    structure,         ///< 相關係數或區塊相關太低（畫錯、不是視差）
    // 新的值只能加在後面：consist_burst_stats_t::by_status 與開場摘要用 1–4 的索引
    unsure,            ///< 最佳位移貼在近物端邊界、整體相關過、只有梯度不過：多半沒對齊，不算不一致
    one_eye_frozen,    ///< 一眼連續 3 個樣本完全相同、另一眼有明顯變化（eye_freeze_tracker_t 判的）
  };

  /// unsure 不算不一致
  inline bool consist_status_is_bad(consist_status_e s) {
    return s != consist_status_e::ok && s != consist_status_e::unsure;
  }

  inline const char *consist_status_name(consist_status_e s) {
    switch (s) {
      case consist_status_e::ok:
        return "ok";
      case consist_status_e::one_eye_black:
        return "one_eye_black";
      case consist_status_e::one_eye_uniform:
        return "one_eye_uniform";
      case consist_status_e::ratio:
        return "ratio";
      case consist_status_e::structure:
        return "structure";
      case consist_status_e::unsure:
        return "unsure";
      case consist_status_e::one_eye_frozen:
        return "one_eye_frozen";
    }
    return "ok";
  }

  struct consist_compare_t {
    bool valid = false;
    int mean_l = 0;
    int mean_r = 0;
    double ratio = 0.0;  ///< mean_r / mean_l（左眼全黑時為 0）
    double corr = 0.0;   ///< 2×2 低通後、容許水平位移的最大相關係數（-1..1；低通不可用時是原始縮圖）
    double corr_raw = 0.0;      ///< 低通前的相關係數（只用來記錄／比較，不參與判定）
    double block_corr = 1.0;    ///< 低通後 16×16 強度區塊相關的 p25（只記錄；正常場景可能很低，不參與判定）
    double block_corr_p50 = 1.0;///< 同上，p50（只記錄）
    bool block_valid = false;   ///< 區塊樣本夠多（≥4 塊）才看 block_corr
    double grad_corr = 1.0;     ///< 低通後梯度 16×16 區塊（區塊內 ±grad_shift）相關的 p25：判定用
    bool grad_valid = false;    ///< 梯度區塊樣本夠多（≥4 塊）才採用
    int shift = 0;       ///< 最佳位移（右眼往右為正）
    bool black_l = false;
    bool black_r = false;
    bool uniform_l = false;
    bool uniform_r = false;
    // ── §DUAL-CONSIST-FOV：離線重算要用的量 ──
    double std_l = 0.0;   ///< 2×2 低通後的標準差
    double std_r = 0.0;
    int shift_lo = 0;     ///< 這次搜尋的位移範圍
    int shift_hi = 0;
    int edge = 0;         ///< 最佳位移貼邊界：-1＝近物端（lo）、+1＝遠端（hi）、0＝沒有
    int grad_blocks = 0;  ///< 梯度的有效區塊數
    bool dark = false;    ///< 暗場（兩眼平均都 ≤dark_mean）
    bool flat = false;    ///< 太平（兩眼低通標準差都 <flat_std），沒判結構
    consist_status_e status = consist_status_e::ok;
  };

  /// 判定用的量測值（compare_thumbs 算好之後交給 judge_consist；離線重算也可以直接填 log 的欄位）
  struct consist_metrics_t {
    double mean_l = 0.0;
    double mean_r = 0.0;
    bool uniform_l = false;
    bool uniform_r = false;
    double std_l = 0.0;  ///< 2×2 低通後的標準差
    double std_r = 0.0;
    double corr = 0.0;
    bool grad_valid = false;
    double grad_corr = 1.0;
    int edge = 0;        ///< -1＝最佳位移貼在近物端邊界
    double overlap_l = -1.0;  ///< 兩眼重疊範圍（照最佳位移對齊）的平均亮度；<0＝沒有算
    double overlap_r = -1.0;
  };

  struct consist_verdict_t {
    consist_status_e status = consist_status_e::ok;
    bool dark = false;
    bool flat = false;
  };

  /// §DUAL-CONSIST-FOV：判定規則（順序有意義）。
  ///  1. 兩眼都 ≤black_mean → ok（載入畫面）。
  ///  2. 一眼 ≤black_mean 而且另一眼 >dark_mean → one_eye_black。
  ///  3. 只有一眼是單色 → one_eye_uniform（暗場裡一眼純黑由這條抓）；兩眼都單色 → ok。
  ///  4. 不是暗場、亮度差 ≥min_mean_diff 而且比值超出範圍 → ratio。整張與重疊範圍都要超出才算：只有一眼看得到的亮物體
  ///     （畫面邊緣的白色看板）會拉開整張的平均（12-16 The Thrill of the Fight，1.36 倍、畫面正常）；真的偏暗時兩個都超出。
  ///  5. 兩眼都太平 → ok（不判結構）。
  ///  6. 整體相關 <min_corr → structure。
  ///  7. 不是暗場、梯度有效而且 <min_grad_corr：最佳位移貼近物端邊界 → unsure，否則 structure。
  inline consist_verdict_t judge_consist(const consist_metrics_t &m, const consist_limits_t &lim = {}) {
    consist_verdict_t v;
    const bool black_l = m.mean_l <= lim.black_mean;
    const bool black_r = m.mean_r <= lim.black_mean;
    if (black_l && black_r) {
      return v;  // 兩眼都黑＝載入畫面
    }
    if ((black_l && m.mean_r > lim.dark_mean) || (black_r && m.mean_l > lim.dark_mean)) {
      v.status = consist_status_e::one_eye_black;
      return v;
    }
    if (m.uniform_l != m.uniform_r) {
      v.status = consist_status_e::one_eye_uniform;
      return v;
    }
    if (m.uniform_l && m.uniform_r) {
      return v;  // 兩眼都是單色（例如整片天空）
    }
    v.dark = m.mean_l <= lim.dark_mean && m.mean_r <= lim.dark_mean;
    if (!v.dark && std::abs(m.mean_l - m.mean_r) >= lim.min_mean_diff) {
      auto out_of_range = [&lim](double l, double r) {
        const double ratio = l > 0.5 ? r / l : 0.0;
        return ratio < lim.min_ratio || ratio > 1.0 / lim.min_ratio;
      };
      const bool has_overlap = m.overlap_l >= 0.0 && m.overlap_r >= 0.0;
      if (out_of_range(m.mean_l, m.mean_r) && (!has_overlap || out_of_range(m.overlap_l, m.overlap_r))) {
        v.status = consist_status_e::ratio;
        return v;
      }
    }
    v.flat = m.std_l < lim.flat_std && m.std_r < lim.flat_std;
    if (v.flat) {
      return v;  // 幾乎沒有紋理：相關係數與梯度都是雜訊，不判
    }
    // 整體相關太低＝結構不同。整體還像、但梯度區塊對不齊＝局部結構被縮放／換掉。
    // 舊的強度區塊 p25 只記錄：正常一卡一眼的深度視差會讓它掉到 0.01，不能單獨判定。
    if (m.corr < lim.min_corr) {
      v.status = consist_status_e::structure;
      return v;
    }
    if (!v.dark && m.grad_valid && m.grad_corr < lim.min_grad_corr) {
      v.status = m.edge < 0 ? consist_status_e::unsure : consist_status_e::structure;
    }
    return v;
  }

  namespace consist_detail {
    struct stats_t {
      double mean = 0.0;
      double stddev = 0.0;
      int min_v = 255;
      int max_v = 0;
    };

    inline stats_t stats_of(const thumb_t &t) {
      stats_t s;
      uint64_t sum = 0;
      uint64_t sum_sq = 0;
      for (const uint8_t v : t) {
        sum += v;
        sum_sq += static_cast<uint64_t>(v) * v;
        s.min_v = std::min<int>(s.min_v, v);
        s.max_v = std::max<int>(s.max_v, v);
      }
      constexpr double n = static_cast<double>(kThumbSamples);
      s.mean = static_cast<double>(sum) / n;
      const double var = static_cast<double>(sum_sq) / n - s.mean * s.mean;
      s.stddev = std::sqrt(std::max(0.0, var));
      return s;
    }

    /// 2×2 盒狀低通（邊界用最近像素複製，整張都是同一種週期細紋時會變成常數）。只做在比對執行緒，不動取樣成本。
    inline thumb_t lowpass2x2(const thumb_t &t) {
      thumb_t out = t;
      for (int y = 0; y < kThumbEdge; ++y) {
        const int y1 = std::min(y + 1, kThumbEdge - 1);
        for (int x = 0; x < kThumbEdge; ++x) {
          const int x1 = std::min(x + 1, kThumbEdge - 1);
          const std::size_t i = static_cast<std::size_t>(y) * kThumbEdge + x;
          const std::size_t i1 = static_cast<std::size_t>(y1) * kThumbEdge + x1;
          out[i] = static_cast<uint8_t>((static_cast<int>(t[i]) + t[static_cast<std::size_t>(y) * kThumbEdge + x1] + t[static_cast<std::size_t>(y1) * kThumbEdge + x] + t[i1] + 2) / 4);
        }
      }
      return out;
    }

    /// 右眼往右位移 shift 後，矩形 [x0,x1)×[y0,y1) 的 Pearson。重疊太窄、或任一側標準差小於 min_std 回 -2（不採用）。
    inline double rect_corr(const thumb_t &l, const thumb_t &r, int shift, int x0, int x1, int y0, int y1, double min_std) {
      x0 = std::max(0, x0);
      x1 = std::min(kThumbEdge, x1);
      if (x1 - x0 < 2 || y1 - y0 < 2 || x0 + shift < 0 || x1 + shift > kThumbEdge) {
        return -2.0;
      }
      double n = 0.0, sl = 0.0, sr = 0.0, sll = 0.0, srr = 0.0, slr = 0.0;
      for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
          const double a = l[static_cast<std::size_t>(y) * kThumbEdge + x];
          const double b = r[static_cast<std::size_t>(y) * kThumbEdge + x + shift];
          n += 1.0;
          sl += a;
          sr += b;
          sll += a * a;
          srr += b * b;
          slr += a * b;
        }
      }
      const double var_l = (n * sll - sl * sl) / (n * n);
      const double var_r = (n * srr - sr * sr) / (n * n);
      if (var_l < min_std * min_std || var_r < min_std * min_std) {
        return -2.0;
      }
      return (n * slr - sl * sr) / std::sqrt((n * sll - sl * sl) * (n * srr - sr * sr));
    }

    /// 整張（只算兩眼重疊的橫向範圍）的相關係數；重疊不到一半或變異數不足回 -2（不採用）
    inline double shifted_corr(const thumb_t &l, const thumb_t &r, int shift) {
      const int x0 = std::max(0, -shift);
      const int x1 = std::min(kThumbEdge, kThumbEdge - shift);
      if (x1 - x0 < kThumbEdge / 2) {
        return -2.0;
      }
      return rect_corr(l, r, shift, x0, x1, 0, kThumbEdge, 0.5);
    }

    /// 兩眼重疊範圍各自的平均亮度
    inline void overlap_means(const thumb_t &l, const thumb_t &r, int shift, double &mean_l, double &mean_r) {
      const int x0 = std::max(0, -shift);
      const int x1 = std::min(kThumbEdge, kThumbEdge - shift);
      uint64_t sum_l = 0, sum_r = 0;
      for (int y = 0; y < kThumbEdge; ++y) {
        for (int x = x0; x < x1; ++x) {
          sum_l += l[static_cast<std::size_t>(y) * kThumbEdge + x];
          sum_r += r[static_cast<std::size_t>(y) * kThumbEdge + x + shift];
        }
      }
      const double n = static_cast<double>(std::max(1, (x1 - x0) * kThumbEdge));
      mean_l = static_cast<double>(sum_l) / n;
      mean_r = static_cast<double>(sum_r) / n;
    }

    /// 4×4 盒狀低通（給梯度用）：把 1 px 細紋與 subpixel 視差造成的梯度雜訊壓下去，
    /// 只留下比較大的邊緣；縮放造成的邊緣間距變化仍然留著。
    inline thumb_t box_blur4(const thumb_t &t) {
      thumb_t out {};
      for (int y = 0; y < kThumbEdge; ++y) {
        for (int x = 0; x < kThumbEdge; ++x) {
          int sum = 0;
          for (int dy = -2; dy <= 1; ++dy) {
            const int yy = std::clamp(y + dy, 0, kThumbEdge - 1);
            for (int dx = -2; dx <= 1; ++dx) {
              const int xx = std::clamp(x + dx, 0, kThumbEdge - 1);
              sum += t[static_cast<std::size_t>(yy) * kThumbEdge + xx];
            }
          }
          out[static_cast<std::size_t>(y) * kThumbEdge + x] = static_cast<uint8_t>((sum + 8) / 16);
        }
      }
      return out;
    }

    /// 梯度強度 |dx|+|dy|（邊界用最近像素）。縮放會改變邊緣間距，整體平移不會。
    inline thumb_t gradient_mag(const thumb_t &t) {
      thumb_t out {};
      for (int y = 0; y < kThumbEdge; ++y) {
        const int ym = std::max(0, y - 1);
        const int yp = std::min(kThumbEdge - 1, y + 1);
        for (int x = 0; x < kThumbEdge; ++x) {
          const int xm = std::max(0, x - 1);
          const int xp = std::min(kThumbEdge - 1, x + 1);
          const int gx = std::abs(static_cast<int>(t[static_cast<std::size_t>(y) * kThumbEdge + xp]) - static_cast<int>(t[static_cast<std::size_t>(y) * kThumbEdge + xm]));
          const int gy = std::abs(static_cast<int>(t[static_cast<std::size_t>(yp) * kThumbEdge + x]) - static_cast<int>(t[static_cast<std::size_t>(ym) * kThumbEdge + x]));
          out[static_cast<std::size_t>(y) * kThumbEdge + x] = static_cast<uint8_t>(std::min(255, gx + gy));
        }
      }
      return out;
    }

    /// 低通後 16×16 區塊相關的分位數（只算紋理足夠、且落在兩眼重疊範圍的區塊）。
    /// local_shift＞0 時每個區塊在整體位移 ±local_shift 內各自找最大值（正常畫面的深度視差）。
    /// 有效區塊不到 4 塊時回 1.0、valid 設 0（不拿來判定）。
    inline double block_corr_quantile(const thumb_t &l, const thumb_t &r, int shift, int block_size, double q, double min_std, int local_shift, int *valid) {
      std::array<double, (kThumbEdge / 16) * (kThumbEdge / 16)> vals {};
      int n = 0;
      for (int y = 0; y + block_size <= kThumbEdge; y += block_size) {
        for (int x = 0; x + block_size <= kThumbEdge; x += block_size) {
          double best = -2.0;
          for (int s = shift - local_shift; s <= shift + local_shift; ++s) {
            if (x + s < 0 || x + s + block_size > kThumbEdge) {
              continue;
            }
            best = std::max(best, rect_corr(l, r, s, x, x + block_size, y, y + block_size, min_std));
          }
          if (best > -1.5 && n < static_cast<int>(vals.size())) {
            vals[static_cast<std::size_t>(n++)] = best;
          }
        }
      }
      if (valid != nullptr) {
        *valid = n;
      }
      if (n < 4) {
        return 1.0;
      }
      std::sort(vals.begin(), vals.begin() + n);
      const int idx = std::clamp(static_cast<int>(q * static_cast<double>(n - 1)), 0, n - 1);
      return vals[static_cast<std::size_t>(idx)];
    }
  }  // namespace consist_detail

  /// 比對兩張縮圖。兩張都全黑（載入畫面）或兩張都全單色且同亮度時不算不一致（無從判斷）。
  inline consist_compare_t compare_thumbs(const thumb_t &l, const thumb_t &r, const consist_limits_t &lim = {}) {
    consist_compare_t c;
    const auto sl = consist_detail::stats_of(l);
    const auto sr = consist_detail::stats_of(r);
    c.mean_l = static_cast<int>(sl.mean + 0.5);
    c.mean_r = static_cast<int>(sr.mean + 0.5);
    c.ratio = sl.mean > 0.5 ? sr.mean / sl.mean : 0.0;
    c.black_l = sl.mean <= lim.black_mean;
    c.black_r = sr.mean <= lim.black_mean;
    c.uniform_l = (sl.max_v - sl.min_v) <= lim.uniform_range;
    c.uniform_r = (sr.max_v - sr.min_v) <= lim.uniform_range;
    c.valid = true;

    // 低通只用在比對，不動取樣／D2H。低通後整體變異數太小（1 px 週期細紋被平均掉）就退回原始縮圖；
    // 否則棋盤格這種正常但高頻的畫面會變成兩張常數圖而被誤判。
    const thumb_t low_l = consist_detail::lowpass2x2(l);
    const thumb_t low_r = consist_detail::lowpass2x2(r);
    c.std_l = consist_detail::stats_of(low_l).stddev;
    c.std_r = consist_detail::stats_of(low_r).stddev;
    const bool lowpass_usable = c.std_l >= 2.0 && c.std_r >= 2.0;
    const thumb_t &cmp_l = lowpass_usable ? low_l : l;
    const thumb_t &cmp_r = lowpass_usable ? low_r : r;

    // §DUAL-CONSIST-FOV：有場次 FOV 時以無限遠視差為中心搜尋，沒有就照舊 ±shift_range
    consist_shift_window(lim, c.shift_lo, c.shift_hi);
    const int shift_lo = c.shift_lo;
    const int shift_hi = c.shift_hi;
    // 沒有任何位移算得出相關係數（變異數不足）時回報的位移：0 在範圍內用 0（舊行為），否則用最接近 0 的一端
    const int shift_none = std::clamp(0, shift_lo, shift_hi);
    auto best_corr = [&](const thumb_t &a, const thumb_t &b, int &best_shift, bool &found) {
      double best = -2.0;
      best_shift = shift_none;
      for (int s = shift_lo; s <= shift_hi; ++s) {
        const double v = consist_detail::shifted_corr(a, b, s);
        if (v > best) {
          best = v;
          best_shift = s;
        }
      }
      found = best > -1.5;
      return found ? best : 0.0;
    };
    int raw_shift = 0;
    bool raw_found = false;
    c.corr_raw = best_corr(l, r, raw_shift, raw_found);
    int best_shift = 0;
    bool best_found = false;
    c.corr = best_corr(cmp_l, cmp_r, best_shift, best_found);
    c.shift = best_shift;
    if (best_found && shift_lo < shift_hi) {
      c.edge = best_shift == shift_lo ? -1 : (best_shift == shift_hi ? 1 : 0);
    }
    if (lowpass_usable) {
      int valid_blocks = 0;
      c.block_corr = consist_detail::block_corr_quantile(cmp_l, cmp_r, best_shift, 16, 0.25, 2.0, 0, &valid_blocks);
      c.block_corr_p50 = consist_detail::block_corr_quantile(cmp_l, cmp_r, best_shift, 16, 0.50, 2.0, 0, &valid_blocks);
      c.block_valid = valid_blocks >= 4;
      // 判定用的梯度區塊相關：先 4×4 低通壓掉 1 px 細紋／subpixel 視差，每個區塊再在整體最佳位移
      // ±grad_shift 內各自對齊；正常深度視差不會被當成錯，縮放造成的邊緣間距變化仍然對不齊。
      const thumb_t grad_l = consist_detail::gradient_mag(consist_detail::box_blur4(cmp_l));
      const thumb_t grad_r = consist_detail::gradient_mag(consist_detail::box_blur4(cmp_r));
      int valid_grad = 0;
      c.grad_corr = consist_detail::block_corr_quantile(grad_l, grad_r, best_shift, 16, 0.25, 0.5, std::max(0, lim.grad_shift), &valid_grad);
      c.grad_blocks = valid_grad;
      c.grad_valid = valid_grad >= 4;
    }

    // 判定只吃量測值（規則與順序見 judge_consist）
    consist_metrics_t m;
    m.mean_l = sl.mean;
    m.mean_r = sr.mean;
    m.uniform_l = c.uniform_l;
    m.uniform_r = c.uniform_r;
    m.std_l = c.std_l;
    m.std_r = c.std_r;
    m.corr = c.corr;
    m.grad_valid = c.grad_valid;
    m.grad_corr = c.grad_corr;
    m.edge = c.edge;
    if (best_found) {
      consist_detail::overlap_means(l, r, best_shift, m.overlap_l, m.overlap_r);
    }
    const consist_verdict_t v = judge_consist(m, lim);
    c.dark = v.dark;
    c.flat = v.flat;
    c.status = v.status;
    return c;
  }

  /// §VR-DUAL-CONSIST：兩眼共用的取樣排程。由兩眼轉換的同一個迴圈每幀呼叫 due()；
  /// 回傳非 0 的序號代表「這一幀兩眼都要取樣」，兩眼把同一個序號帶進 convert。這樣不再靠兩眼各自的 2 秒計時，
  /// 相位不會漂開，每 2 秒恰好一對（不會像以前一樣每場只有 4–42 個樣本）。
  struct dual_sample_scheduler_t {
    int64_t period_ns = 2000000000;  ///< 2 秒
    int64_t next_ns = 0;             ///< 0＝下一幀就取（配合既有的「開場先取一組」行為）
    uint64_t seq = 0;

    /// now_ns＝steady clock 的奈秒。落後超過一個週期（暫停、卡頓）時不補跑，從現在重新計。
    uint64_t due(int64_t now_ns) {
      if (now_ns < next_ns) {
        return 0;
      }
      next_ns = now_ns + std::max<int64_t>(1, period_ns);
      return ++seq;
    }

    void reset() {
      next_ns = 0;
      seq = 0;
    }
  };

  /// §DUAL-CONSIST-BURST（2026-12-14）：場次開頭的逐幀抽樣窗口。兩眼錯位幾乎都在遊戲剛開始時出現、而且只有一兩幀，
  /// 2 秒一次的抽樣抓不到。開頭 len_ns 內每幀都取一對縮圖，結果只進開場統計（consist_burst_stats_t）與 log，
  /// 不進一致性判定（載入畫面近乎單色，抽到的不一致多半是誤判，不可以讓相容結果變成 bad）。
  struct dual_burst_window_t {
    int64_t len_ns = 20000000000ll;  ///< 20 秒；0＝不開
    int64_t start_ns = -1;  ///< 第一次問的時間（場次第一張可用的影像）

    bool active(int64_t now_ns) {
      if (len_ns <= 0) {
        return false;
      }
      if (start_ns < 0) {
        start_ns = now_ns;
      }
      return now_ns - start_ns < len_ns;
    }

    void reset() {
      start_ns = -1;
    }
  };

  struct consist_sample_t {
    int64_t now_ms = 0;
    bool ok = true;
    double ratio = 1.0;
    double corr = 1.0;
    double corr_raw = 1.0;
    double block_corr = 1.0;
    double block_corr_p50 = 1.0;
    bool block_valid = false;
    double grad_corr = 1.0;
    bool grad_valid = false;
    int shift = 0;
    int mean_l = 0;
    int mean_r = 0;
    double thumb_ms = 0.0;  ///< 兩眼取樣加起來的 CPU／D2H 成本（毫秒），只做記錄
    consist_status_e status = consist_status_e::ok;
    // ── §DUAL-CONSIST-FOV ──
    bool unsure = false;   ///< status==unsure：ok 仍是 true（不算不一致），但不清連續計數
    double std_l = 0.0;    ///< 2×2 低通後的標準差
    double std_r = 0.0;
    int edge = 0;          ///< 最佳位移貼邊界：-1 近物端、+1 遠端
    int shift_lo = 0;
    int shift_hi = 0;
    int grad_blocks = 0;
    int frozen_eye = -1;   ///< eye_freeze_tracker_t 的結果：0＝左眼停格、1＝右眼、-1＝沒有
  };

  /// 比對結果 → 樣本（ok＝不算不一致，含 unsure）
  inline consist_sample_t consist_sample_from(const consist_compare_t &cmp, int64_t now_ms, double thumb_ms = 0.0) {
    consist_sample_t s;
    s.now_ms = now_ms;
    s.ok = !consist_status_is_bad(cmp.status);
    s.unsure = cmp.status == consist_status_e::unsure;
    s.ratio = cmp.ratio;
    s.corr = cmp.corr;
    s.corr_raw = cmp.corr_raw;
    s.block_corr = cmp.block_corr;
    s.block_corr_p50 = cmp.block_corr_p50;
    s.block_valid = cmp.block_valid;
    s.grad_corr = cmp.grad_corr;
    s.grad_valid = cmp.grad_valid;
    s.shift = cmp.shift;
    s.mean_l = cmp.mean_l;
    s.mean_r = cmp.mean_r;
    s.thumb_ms = thumb_ms;
    s.status = cmp.status;
    s.std_l = cmp.std_l;
    s.std_r = cmp.std_r;
    s.edge = cmp.edge;
    s.shift_lo = cmp.shift_lo;
    s.shift_hi = cmp.shift_hi;
    s.grad_blocks = cmp.grad_blocks;
    return s;
  }

  /// §DUAL-CONSIST-DRIFT（2026-12-20，2.1.73）：跟這一場自己先前的水準比。
  ///
  /// 面積平均的縮圖讓正常畫面的相關係數高而且穩（2.1.72 真頭盔、Eleven Table Tennis：corr 0.95～0.97、grad 0.73～0.90）。
  /// 第二張卡的右眼每 3 筆 draw 少 1 筆（badeye 注入）時 corr 掉到 0.74～0.93、grad 0.37～0.76——明顯變差，卻都還在絕對門檻
  /// （min_corr 0.50、min_grad_corr 0.20）之上，整場判 ok，server 就不會請驅動層核對（點取樣的舊縮圖每 10 秒有 2～3 個 bad）。
  /// 絕對門檻不能跟著調高：別的遊戲正常的畫面就比這低。
  ///
  /// 做法：可用的樣本（判 ok、不是暗場、不是太平、梯度有效）依序進「最近 kRecent 個」，被擠出來的進「基準」（最多 kBase 個）。
  /// 最近那幾個的中位數比基準的平均低超過「基準標準差的 kSigma 倍」就回報一次（corr 與 grad 各算各的，任一個成立；標準差
  /// 有下限，等於 corr 至少掉 0.06、grad 至少掉 0.12）。用中位數是為了不被單一張轉場畫面帶動。回報＝server 請驅動層用
  /// 第一張卡重畫右眼核對（那才是定案）；這裡不改樣本的 ok／bad，也不進相容結果。
  ///
  /// 核對時第一張卡要畫兩眼，弱卡會頓一下，所以不能常做：
  ///  - 回報之後清掉重收（新的水準變成基準），兩次回報的最小間隔每次加倍（60 秒起、最長 10 分鐘）；
  ///  - 畫面本來就忽高忽低的遊戲，基準的標準差大，門檻自己放寬；
  ///  - 間隔還沒到時先記著（基準停止更新、仍然只看最近幾個）：間隔到了還是低才回報，中途回到原來的水準就取消。
  struct consist_drift_t {
    static constexpr int kBase = 15;     ///< 基準最多幾個樣本（2 秒一個＝30 秒）
    static constexpr int kBaseMin = 8;   ///< 基準至少幾個才開始比
    static constexpr int kRecent = 5;    ///< 最近幾個樣本（10 秒）
    static constexpr double kSigma = 3.0;
    static constexpr double kCorrStdFloor = 0.02;  ///< corr 至少掉 0.06 才算
    static constexpr double kGradStdFloor = 0.04;  ///< grad 至少掉 0.12 才算
    static constexpr int64_t kGapMs = 60000;       ///< 兩次回報的最小間隔（第一次回報不受限）
    static constexpr int64_t kGapMaxMs = 600000;

    struct fire_t {
      bool fired = false;
      double base_corr = 0.0, now_corr = 0.0, lim_corr = 0.0;  ///< 基準平均、最近的中位數、要掉多少才算
      double base_grad = 0.0, now_grad = 0.0, lim_grad = 0.0;
      int base_n = 0;
    };

    std::array<double, kBase> base_corr {};
    std::array<double, kBase> base_grad {};
    int base_n = 0;     ///< 基準已有幾個
    int base_head = 0;  ///< 基準下一個要寫的位置（滿了之後蓋掉最舊的）
    std::array<double, kRecent> rec_corr {};
    std::array<double, kRecent> rec_grad {};
    int rec_n = 0;
    int rec_head = 0;
    bool held = false;          ///< 掉下來了但間隔還沒到：基準停止更新
    int64_t last_fire_ms = 0;   ///< fires > 0 才有意義
    int64_t gap_ms = kGapMs;    ///< 下一次回報離上一次至少這麼久
    uint32_t fires = 0;

    /// 這個樣本的 corr／grad 有沒有意義（判定時真的看過結構）
    static bool usable(const consist_sample_t &s, const consist_limits_t &lim) {
      if (!s.ok || s.unsure || !s.grad_valid) {
        return false;
      }
      const bool dark = s.mean_l <= lim.dark_mean && s.mean_r <= lim.dark_mean;  // 含兩眼全黑
      const bool flat = s.std_l < lim.flat_std && s.std_r < lim.flat_std;        // 含兩眼單色
      return !dark && !flat;
    }

    fire_t push(const consist_sample_t &s, const consist_limits_t &lim = {}) {
      fire_t f;
      if (!usable(s, lim)) {
        return f;
      }
      // 被擠出最近視窗的樣本進基準；held 時丟掉（基準要留在掉下來之前的水準）
      if (rec_n == kRecent && !held) {
        const std::size_t h = static_cast<std::size_t>(base_head);
        base_corr[h] = rec_corr[static_cast<std::size_t>(rec_head)];
        base_grad[h] = rec_grad[static_cast<std::size_t>(rec_head)];
        base_head = (base_head + 1) % kBase;
        base_n = std::min(base_n + 1, kBase);
      }
      rec_corr[static_cast<std::size_t>(rec_head)] = s.corr;
      rec_grad[static_cast<std::size_t>(rec_head)] = s.grad_corr;
      rec_head = (rec_head + 1) % kRecent;
      rec_n = std::min(rec_n + 1, kRecent);
      if (rec_n < kRecent || base_n < kBaseMin) {
        return f;
      }
      auto mean_std = [this](const std::array<double, kBase> &a, double &mean, double &sd) {
        double sum = 0.0;
        for (int i = 0; i < base_n; ++i) {
          sum += a[static_cast<std::size_t>(i)];
        }
        mean = sum / base_n;
        double var = 0.0;
        for (int i = 0; i < base_n; ++i) {
          const double d = a[static_cast<std::size_t>(i)] - mean;
          var += d * d;
        }
        sd = std::sqrt(var / (base_n - 1));
      };
      auto median = [](std::array<double, kRecent> a) {
        std::sort(a.begin(), a.end());
        return a[kRecent / 2];
      };
      double sd_corr = 0.0, sd_grad = 0.0;
      mean_std(base_corr, f.base_corr, sd_corr);
      mean_std(base_grad, f.base_grad, sd_grad);
      f.now_corr = median(rec_corr);
      f.now_grad = median(rec_grad);
      f.lim_corr = kSigma * std::max(sd_corr, kCorrStdFloor);
      f.lim_grad = kSigma * std::max(sd_grad, kGradStdFloor);
      f.base_n = base_n;
      const bool dropped = f.base_corr - f.now_corr >= f.lim_corr || f.base_grad - f.now_grad >= f.lim_grad;
      if (!dropped) {
        held = false;  // 回到原來的水準（或從來沒掉）
        return f;
      }
      if (fires > 0 && s.now_ms - last_fire_ms < gap_ms) {
        held = true;
        return f;
      }
      f.fired = true;
      if (fires > 0) {
        gap_ms = std::min(gap_ms * 2, kGapMaxMs);
      }
      fires++;
      last_fire_ms = s.now_ms;
      // 新的水準重新收：核對說相同的話這就是新的正常；說畫錯的話驅動層自己會再核對一輪
      held = false;
      base_n = base_head = rec_n = rec_head = 0;
      return f;
    }
  };

  struct consist_window_t {
    uint32_t samples = 0;
    uint32_t ok = 0;      ///< 含 unsure
    uint32_t bad = 0;
    uint32_t unsure = 0;  ///< §DUAL-CONSIST-FOV：ok 之中記成 unsure 的
    double ratio_min = 0.0, ratio_max = 0.0, ratio_sum = 0.0;
    double corr_min = 0.0, corr_max = 0.0, corr_sum = 0.0;
    double block_min = 0.0, block_max = 0.0, block_sum = 0.0;
    uint32_t block_count = 0;
    double grad_min = 0.0, grad_max = 0.0, grad_sum = 0.0;
    uint32_t grad_count = 0;
    int shift_min = 0, shift_max = 0;
    double thumb_ms_max = 0.0, thumb_ms_sum = 0.0;
    bool has = false;
  };

  struct consist_tick_t {
    bool log_sample = false;
    bool log_warning = false;
    bool log_summary = false;
    bool first_bad = false;
    bool log_drift = false;  ///< §DUAL-CONSIST-DRIFT：這個樣本讓「比先前明顯變差」成立（drift 是當時的數字）
    consist_drift_t::fire_t drift;
    consist_sample_t sample;
    consist_window_t window;
    uint32_t bad_streak = 0;
  };

  /// 兩眼一致性的狀態機：連續 warn_after 次不一致印一行警告（每次連續只印一次），每 10 秒一行摘要。
  struct consist_tracker_t {
    consist_window_t win;
    int64_t window_start_ms = -1;
    uint32_t samples = 0;
    uint32_t bad_samples = 0;
    uint32_t unsure_samples = 0;  ///< §DUAL-CONSIST-FOV：記成 unsure 的樣本（不算 bad）
    uint32_t bad_streak = 0;
    bool streak_warned = false;
    uint32_t warnings = 0;
    bool any_warning = false;  ///< 這一場至少一次警告（給相容結果的 consist=bad）
    bool any_bad = false;      ///< 這一場至少一次不一致（consist=warn）
    consist_drift_t drift;     ///< §DUAL-CONSIST-DRIFT：跟這一場先前的水準比（drift.fires＝回報過幾次）

    void reset() {
      *this = consist_tracker_t {};
    }

    void note_window(const consist_sample_t &s) {
      consist_window_t &w = win;
      if (!w.has) {
        w.has = true;
        w.ratio_min = w.ratio_max = s.ratio;
        w.corr_min = w.corr_max = s.corr;
        w.block_min = w.block_max = s.block_corr;
        w.grad_min = w.grad_max = s.grad_corr;
        w.shift_min = w.shift_max = s.shift;
        w.thumb_ms_max = s.thumb_ms;
        w.ratio_sum = 0.0;
        w.corr_sum = 0.0;
        w.block_sum = 0.0;
        w.grad_sum = 0.0;
        w.thumb_ms_sum = 0.0;
      }
      w.samples++;
      if (s.ok) {
        w.ok++;
      } else {
        w.bad++;
      }
      if (s.ok && s.unsure) {
        w.unsure++;
      }
      w.ratio_min = std::min(w.ratio_min, s.ratio);
      w.ratio_max = std::max(w.ratio_max, s.ratio);
      w.corr_min = std::min(w.corr_min, s.corr);
      w.corr_max = std::max(w.corr_max, s.corr);
      w.block_min = std::min(w.block_min, s.block_corr);
      w.block_max = std::max(w.block_max, s.block_corr);
      w.grad_min = std::min(w.grad_min, s.grad_corr);
      w.grad_max = std::max(w.grad_max, s.grad_corr);
      w.shift_min = std::min(w.shift_min, s.shift);
      w.shift_max = std::max(w.shift_max, s.shift);
      w.ratio_sum += s.ratio;
      w.corr_sum += s.corr;
      if (s.block_valid) {
        w.block_sum += s.block_corr;
        w.block_count++;
      }
      if (s.grad_valid) {
        w.grad_sum += s.grad_corr;
        w.grad_count++;
      }
      w.thumb_ms_sum += s.thumb_ms;
      w.thumb_ms_max = std::max(w.thumb_ms_max, s.thumb_ms);
    }

    consist_tick_t on_sample(const consist_sample_t &s, const consist_limits_t &lim = {}) {
      consist_tick_t r;
      r.sample = s;
      samples++;
      if (!s.ok) {
        bad_samples++;
        any_bad = true;
        if (bad_streak == 0) {
          r.first_bad = true;
        }
        bad_streak++;
        if (bad_streak >= static_cast<uint32_t>(std::max(1, lim.warn_after)) && !streak_warned) {
          streak_warned = true;
          warnings++;
          any_warning = true;
          r.log_warning = true;
        }
      } else if (s.unsure) {
        unsure_samples++;  // §DUAL-CONSIST-FOV：不確定的樣本不加也不清連續計數
      } else {
        bad_streak = 0;
        streak_warned = false;
      }
      note_window(s);
      r.bad_streak = bad_streak;
      r.drift = drift.push(s, lim);
      r.log_drift = r.drift.fired;
      if (window_start_ms < 0) {
        window_start_ms = s.now_ms;
      }
      if (s.now_ms - window_start_ms >= lim.summary_ms && win.samples > 0) {
        r.log_summary = true;
        r.window = win;
        win = consist_window_t {};
        window_start_ms = s.now_ms;
      }
      return r;
    }
  };

  /// 10 秒摘要（一行）：樣本數、不一致次數、亮度比與相關係數的範圍、最佳位移、取樣成本。
  inline std::string format_consist_summary(const consist_window_t &w, uint32_t warnings) {
    char buf[480];
    const double ratio_avg = w.samples > 0 ? w.ratio_sum / w.samples : 0.0;
    const double corr_avg = w.samples > 0 ? w.corr_sum / w.samples : 0.0;
    const double block_avg = w.block_count > 0 ? w.block_sum / w.block_count : 0.0;
    const double grad_avg = w.grad_count > 0 ? w.grad_sum / w.grad_count : 0.0;
    std::snprintf(buf, sizeof(buf),
      "[VIPLE-DUAL-CONSIST] 10s: samples=%u ok=%u bad=%u ratio=%.2f~%.2f(avg %.2f) corr=%.2f~%.2f(avg %.2f) grad=%.2f~%.2f(avg %.2f) blk=%.2f~%.2f(avg %.2f) shift=%d..%d thumb=%.2f/%.2fms warnings=%u unsure=%u",
      w.samples, w.ok, w.bad, w.ratio_min, w.ratio_max, ratio_avg, w.corr_min, w.corr_max, corr_avg, w.grad_min, w.grad_max, grad_avg, w.block_min, w.block_max,
      block_avg, w.shift_min, w.shift_max, w.samples > 0 ? w.thumb_ms_sum / w.samples : 0.0, w.thumb_ms_max, warnings, w.unsure);
    return buf;
  }

  /// 連續不一致的警告（一行）
  inline std::string format_consist_warning(const consist_sample_t &s, uint32_t streak, uint32_t warnings) {
    char buf[420];
    std::snprintf(buf, sizeof(buf),
      "[VIPLE-DUAL-CONSIST] warning: the eyes disagree for %u samples in a row (reason=%s ratio=%.2f corr=%.2f grad=%.2f blk=%.2f shift=%d mean=%d/%d warnings=%u; recording only, not falling back)",
      streak, consist_status_name(s.status), s.ratio, s.corr, s.grad_corr, s.block_corr, s.shift, s.mean_l, s.mean_r, warnings);
    return buf;
  }

  /// §DUAL-CONSIST-DRIFT：比先前明顯變差的那一行。fires＝這一場第幾次，next_gap_ms＝下一次最快多久之後
  inline std::string format_consist_drift(const consist_drift_t::fire_t &f, uint32_t fires, int64_t next_gap_ms) {
    char buf[420];
    std::snprintf(buf, sizeof(buf),
      "[VIPLE-DUAL-CONSIST] drift: the eyes look less alike than earlier in this session (corr %.2f -> %.2f, needs -%.2f; grad %.2f -> %.2f, needs -%.2f; median of the last %d samples against the %d before) - asking the driver layer to check the second GPU (%u this session, next no sooner than %lld s)",
      f.base_corr, f.now_corr, f.lim_corr, f.base_grad, f.now_grad, f.lim_grad, consist_drift_t::kRecent, f.base_n, fires, static_cast<long long>(next_gap_ms / 1000));
    return buf;
  }

  /// log 用：最佳位移貼哪一端的邊界
  inline const char *consist_edge_name(int edge) {
    return edge < 0 ? "near" : (edge > 0 ? "far" : "-");
  }

  /// 每個樣本的細節（開發／調門檻用）。§DUAL-CONSIST-FOV 的欄位（std 之後）一律加在行尾，舊的解析腳本不受影響。
  inline std::string format_consist_sample(const consist_sample_t &s, uint32_t streak) {
    char buf[480];
    std::snprintf(buf, sizeof(buf),
      "[VIPLE-DUAL-CONSIST] sample: %s ratio=%.2f corr=%.2f grad=%.2f shift=%d mean=%d/%d blk=%.2f blk50=%.2f streak=%u thumb=%.2fms std=%.1f/%.1f edge=%s win=%d..%d gblk=%d frozen=%s",
      consist_status_name(s.status), s.ratio, s.corr, s.grad_corr, s.shift, s.mean_l, s.mean_r, s.block_corr, s.block_corr_p50, streak, s.thumb_ms,
      s.std_l, s.std_r, consist_edge_name(s.edge), s.shift_lo, s.shift_hi, s.grad_blocks, s.frozen_eye == 0 ? "L" : (s.frozen_eye == 1 ? "R" : "-"));
    return buf;
  }

  /// §DUAL-CONSIST-BURST：開場逐幀抽樣的統計（每個場次一份；窗口結束時印一行）
  struct consist_burst_stats_t {
    static constexpr std::size_t kMaxTicks = 48;
    uint32_t samples = 0;
    uint32_t bad = 0;
    uint32_t skipped = 0;  ///< 比對工作排不進去（佇列滿）而跳過的對數
    uint32_t by_status[5] {};
    uint64_t first_tick = 0, last_tick = 0;
    std::array<uint64_t, kMaxTicks> bad_ticks {};
    std::size_t n_bad_ticks = 0;
    bool reported = false;
    uint32_t jumps = 0;  ///< §DUAL-CONSIST-JUMP：單眼離群的幀數
    std::array<uint64_t, 16> jump_ticks {};
    std::size_t n_jump_ticks = 0;

    void note_jump(uint64_t tick) {
      jumps++;
      if (n_jump_ticks < jump_ticks.size()) {
        jump_ticks[n_jump_ticks++] = tick;
      }
    }

    void note(const consist_sample_t &s, uint64_t tick) {
      if (samples == 0) {
        first_tick = tick;
      }
      samples++;
      last_tick = std::max(last_tick, tick);
      const auto k = static_cast<std::size_t>(s.status);
      if (k < 5) {
        by_status[k]++;
      }
      if (!s.ok) {
        bad++;
        if (n_bad_ticks < kMaxTicks) {
          bad_ticks[n_bad_ticks++] = tick;
        }
      }
    }
  };

  /// §DUAL-CONSIST-JUMP（2026-12-14）：時間上的單眼離群。左右比（compare_thumbs）在近乎單色的載入畫面分不出真錯位，
  /// 所以另外每隻眼跟自己的前後幀比：連續三個 tick（t-1、t、t+1）裡，某隻眼的 t 跟前後兩幀都差很多、前後兩幀卻彼此相近，
  /// 另一隻眼同一段又是連續的——就是「只有一隻眼換了一幀不對的內容」。差異用 64×64 縮圖的平均絕對差（不怕低紋理）。
  inline double thumb_mad(const thumb_t &a, const thumb_t &b) {
    uint64_t sum = 0;
    for (std::size_t i = 0; i < kThumbSamples; i++) {
      sum += static_cast<uint64_t>(a[i] > b[i] ? a[i] - b[i] : b[i] - a[i]);
    }
    return static_cast<double>(sum) / static_cast<double>(kThumbSamples);
  }

  struct eye_jump_t {
    bool found = false;
    int eye = -1;          ///< 0＝左、1＝右
    uint64_t tick = 0;     ///< 離群的那一幀（中間那個）
    double mad_prev = 0, mad_next = 0, mad_skip = 0;  ///< 離群眼：中間對前、中間對後、前對後
    double other_prev = 0, other_next = 0;            ///< 另一隻眼：中間對前、中間對後
  };

  struct eye_jump_tracker_t {
    static constexpr double kJumpMin = 10.0;   ///< 中間那幀對前後都至少差這麼多（0..255 的平均絕對差）
    static constexpr double kJumpRatio = 3.0;  ///< 而且是「前對後」差異的這麼多倍
    static constexpr double kOtherMax = 0.5;   ///< 另一隻眼同一段的差異要小於離群眼的這個比例（兩眼一起換場景不算）
    thumb_t l[2] {}, r[2] {};                  ///< [0]＝t-1、[1]＝t
    uint64_t tick[2] {};
    int have = 0;

    void reset() {
      have = 0;
    }

    /// 餵新的一對（tick 要連續才算；不連續就從這一對重新開始）。回傳中間那一幀（上一對）是不是單眼離群。
    eye_jump_t push(const thumb_t &nl, const thumb_t &nr, uint64_t t) {
      eye_jump_t out;
      if (have > 0 && t != tick[have - 1] + 1) {
        have = 0;
      }
      if (have == 2) {
        const thumb_t *eyes[2][3] = {{&l[0], &l[1], &nl}, {&r[0], &r[1], &nr}};
        double mp[2], mn[2], ms[2];
        for (int e = 0; e < 2; e++) {
          mp[e] = thumb_mad(*eyes[e][1], *eyes[e][0]);
          mn[e] = thumb_mad(*eyes[e][1], *eyes[e][2]);
          ms[e] = thumb_mad(*eyes[e][0], *eyes[e][2]);
        }
        for (int e = 0; e < 2 && !out.found; e++) {
          const int o = 1 - e;
          const double lo = std::min(mp[e], mn[e]);
          if (lo >= kJumpMin && lo >= kJumpRatio * ms[e] && std::max(mp[o], mn[o]) <= kOtherMax * lo) {
            out.found = true;
            out.eye = e;
            out.tick = tick[1];
            out.mad_prev = mp[e];
            out.mad_next = mn[e];
            out.mad_skip = ms[e];
            out.other_prev = mp[o];
            out.other_next = mn[o];
          }
        }
        l[0] = l[1];
        r[0] = r[1];
        tick[0] = tick[1];
        have = 1;
      }
      l[have] = nl;
      r[have] = nr;
      tick[have] = t;
      have++;
      return out;
    }
  };

  inline std::string format_eye_jump(const eye_jump_t &j, int64_t rel_ms) {
    char buf[260];
    std::snprintf(buf, sizeof(buf), "[VIPLE-DUAL-CONSIST] opening one-eye jump: tick=%llu t=+%lldms eye=%s mad prev/next/skip=%.1f/%.1f/%.1f other eye prev/next=%.1f/%.1f",
      static_cast<unsigned long long>(j.tick), static_cast<long long>(rel_ms), j.eye == 0 ? "L" : "R", j.mad_prev, j.mad_next, j.mad_skip, j.other_prev, j.other_next);
    return buf;
  }

  /// §DUAL-CONSIST-FOV（2026-12-16）：一眼停格。只餵 2 秒一次的樣本（逐幀的開場窗口不餵：一眼偶爾重複一幀是正常的）。
  /// 「停格」＝某一眼連續 3 個樣本的縮圖逐位元組相同（也就是連續兩次樣本間差異為 0），
  /// 同一段時間另一眼兩次樣本間的平均絕對差都 ≥kOtherMin。兩眼都沒變（靜止畫面、選單）不算。
  struct eye_freeze_t {
    bool found = false;
    int eye = -1;                  ///< 0＝左、1＝右
    double other_prev = 0.0;       ///< 另一眼：前兩個樣本之間的平均絕對差
    double other_next = 0.0;       ///< 另一眼：後兩個樣本之間的平均絕對差
  };

  struct eye_freeze_tracker_t {
    static constexpr double kOtherMin = 2.0;  ///< 另一眼要有這麼多變化（0..255 的平均絕對差）才算「有明顯變化」
    thumb_t l[2] {}, r[2] {};                 ///< [0]＝前兩個樣本、[1]＝上一個樣本
    int have = 0;

    void reset() {
      have = 0;
    }

    eye_freeze_t push(const thumb_t &nl, const thumb_t &nr) {
      eye_freeze_t out;
      if (have < 2) {
        l[have] = nl;
        r[have] = nr;
        have++;
        return out;
      }
      const bool same_l = l[0] == l[1] && l[1] == nl;
      const bool same_r = r[0] == r[1] && r[1] == nr;
      if (same_l != same_r) {
        const thumb_t *o0 = same_l ? &r[0] : &l[0];
        const thumb_t *o1 = same_l ? &r[1] : &l[1];
        const thumb_t *o2 = same_l ? &nr : &nl;
        const double a = thumb_mad(*o0, *o1);
        const double b = thumb_mad(*o1, *o2);
        if (std::min(a, b) >= kOtherMin) {
          out.found = true;
          out.eye = same_l ? 0 : 1;
          out.other_prev = a;
          out.other_next = b;
        }
      }
      l[0] = l[1];
      r[0] = r[1];
      l[1] = nl;
      r[1] = nr;
      return out;
    }
  };

  /// 停格的結果套到樣本上：原本沒有別的不一致原因時，狀態改成 one_eye_frozen（算不一致）
  inline void consist_apply_freeze(consist_sample_t &s, const eye_freeze_t &fz) {
    if (!fz.found) {
      return;
    }
    s.frozen_eye = fz.eye;
    if (s.ok) {
      s.status = consist_status_e::one_eye_frozen;
      s.ok = false;
      s.unsure = false;
    }
  }

  /// 開場逐幀抽樣的一個不一致樣本（帶擷取 tick，跟 layer 的 [VIPLE-DUAL-TAINT] tick 對得起來）
  inline std::string format_burst_sample(const consist_sample_t &s, uint64_t tick, int64_t rel_ms) {
    char buf[360];
    std::snprintf(buf, sizeof(buf), "[VIPLE-DUAL-CONSIST] opening: tick=%llu t=+%lldms %s ratio=%.2f corr=%.2f grad=%.2f shift=%d mean=%d/%d std=%.1f/%.1f edge=%s",
      static_cast<unsigned long long>(tick), static_cast<long long>(rel_ms), consist_status_name(s.status), s.ratio, s.corr, s.grad_corr, s.shift, s.mean_l, s.mean_r,
      s.std_l, s.std_r, consist_edge_name(s.edge));
    return buf;
  }

  /// 開場窗口的摘要（一行）
  inline std::string format_burst_summary(const consist_burst_stats_t &b, double window_s) {
    std::string o;
    char buf[320];
    std::snprintf(buf, sizeof(buf),
      "[VIPLE-DUAL-CONSIST] opening summary: %.0fs pairs=%u bad=%u (black=%u uniform=%u ratio=%u structure=%u) skipped=%u ticks=%llu..%llu bad_ticks=",
      window_s, b.samples, b.bad, b.by_status[1], b.by_status[2], b.by_status[3], b.by_status[4], b.skipped,
      static_cast<unsigned long long>(b.first_tick), static_cast<unsigned long long>(b.last_tick));
    o = buf;
    for (std::size_t i = 0; i < b.n_bad_ticks; i++) {
      std::snprintf(buf, sizeof(buf), "%s%llu", i ? "," : "", static_cast<unsigned long long>(b.bad_ticks[i]));
      o += buf;
    }
    if (b.n_bad_ticks == 0) {
      o += "-";
    } else if (b.bad > b.n_bad_ticks) {
      o += ",...";
    }
    std::snprintf(buf, sizeof(buf), " one_eye_jumps=%u jump_ticks=", b.jumps);
    o += buf;
    for (std::size_t i = 0; i < b.n_jump_ticks; i++) {
      std::snprintf(buf, sizeof(buf), "%s%llu", i ? "," : "", static_cast<unsigned long long>(b.jump_ticks[i]));
      o += buf;
    }
    if (b.n_jump_ticks == 0) {
      o += "-";
    } else if (b.jumps > b.n_jump_ticks) {
      o += ",...";
    }
    return o;
  }

  /// §DUAL-CONSIST-CLEARED：縮圖比對說「連續不一致」時會請驅動層用第一張卡重畫右眼核對。細紋理加近物會讓縮圖比對誤判，
  /// 核對的結論才是準的：最後一次警告之後核對為相同＝排除。核對過「第二張卡畫錯」的場次不再排除；沒有結論（Unsure、沒回應）也不排除。
  struct consist_clear_t {
    uint32_t cleared_warnings = 0;  ///< 核對為相同的那一刻，警告累計到第幾次
    bool wrong_seen = false;
    int wrong_streak = 0;
    bool verified_wrong = false;  ///< 連續兩次核對都確認第二張卡畫錯（與狀態面板 EYES-DIFFER 同條件）

    /// same＝核對結論是相同；wrong＝第二張卡畫錯；warnings＝此刻的警告累計
    void on_verify(bool same, bool wrong, uint32_t warnings) {
      if (wrong) {
        wrong_seen = true;
        if (++wrong_streak >= 2) {
          verified_wrong = true;
        }
      } else if (same) {
        wrong_streak = 0;
        cleared_warnings = warnings;
      }
    }

    bool cleared(uint32_t warnings) const {
      return !wrong_seen && warnings > 0 && cleared_warnings >= warnings;
    }
  };

  /// 給 [VIPLE-VR-COMPAT] outcome 的 consist= 欄位：bad＝至少有連續 N 次不一致、或連續兩次驅動層核對確認第二張卡畫錯；
  /// cleared＝縮圖警告之後驅動層核對為相同（未曾連續兩次畫錯）；warn＝零星不一致；ok＝全部一致
  inline const char *consist_outcome_name(bool any_warning, bool any_bad, bool cleared = false, bool verified_wrong = false) {
    if (verified_wrong) {
      return "bad";
    }
    if (any_warning) {
      return cleared ? "cleared" : "bad";
    }
    return any_bad ? "warn" : "ok";
  }

}  // namespace vr::compat
