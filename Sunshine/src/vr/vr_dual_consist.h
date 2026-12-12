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

  /// 從「已拷回 CPU 的 rows 列 Y 平面」（每列 width bytes、pitch 可大於 width）取 64×64。
  /// rows_copied 少於 64 時垂直方向重複使用（省 D2H 的量）。
  inline bool thumb_from_y_rows(const uint8_t *rows, std::size_t row_pitch, int width, int height, int rows_copied, thumb_t &out) {
    if (rows == nullptr || width < kThumbEdge || height < kThumbEdge || rows_copied <= 0) {
      return false;
    }
    for (int j = 0; j < kThumbEdge; ++j) {
      const int src_j = rows_copied >= kThumbEdge ? (2 * j + 1) * rows_copied / (2 * kThumbEdge) : j * rows_copied / kThumbEdge;
      const uint8_t *row = rows + static_cast<std::size_t>(src_j) * row_pitch;
      for (int i = 0; i < kThumbEdge; ++i) {
        const int x = (2 * i + 1) * width / (2 * kThumbEdge);
        const int x2 = std::min(x + 1, width - 1);
        out[static_cast<std::size_t>(j) * kThumbEdge + i] = static_cast<uint8_t>((static_cast<int>(row[x]) + row[x2] + 1) / 2);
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
  };

  enum class consist_status_e : uint8_t {
    ok,
    one_eye_black,     ///< 一眼全黑、另一眼不是
    one_eye_uniform,   ///< 一眼全單色、另一眼有內容
    ratio,             ///< 平均亮度比超出範圍
    structure,         ///< 相關係數或區塊相關太低（畫錯、不是視差）
  };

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
    consist_status_e status = consist_status_e::ok;
  };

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
    const bool lowpass_usable = consist_detail::stats_of(low_l).stddev >= 2.0 && consist_detail::stats_of(low_r).stddev >= 2.0;
    const thumb_t &cmp_l = lowpass_usable ? low_l : l;
    const thumb_t &cmp_r = lowpass_usable ? low_r : r;

    auto best_corr = [&](const thumb_t &a, const thumb_t &b, int &best_shift) {
      double best = -2.0;
      best_shift = 0;
      const int range = std::max(0, lim.shift_range);
      for (int s = -range; s <= range; ++s) {
        const double v = consist_detail::shifted_corr(a, b, s);
        if (v > best) {
          best = v;
          best_shift = s;
        }
      }
      return best <= -1.5 ? 0.0 : best;
    };
    int raw_shift = 0;
    c.corr_raw = best_corr(l, r, raw_shift);
    int best_shift = 0;
    c.corr = best_corr(cmp_l, cmp_r, best_shift);
    c.shift = best_shift;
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
      c.grad_valid = valid_grad >= 4;
    }

    if (c.black_l && c.black_r) {
      c.status = consist_status_e::ok;  // 兩眼都黑＝載入畫面
      return c;
    }
    if (c.black_l != c.black_r) {
      c.status = consist_status_e::one_eye_black;
      return c;
    }
    if (c.uniform_l != c.uniform_r) {
      c.status = consist_status_e::one_eye_uniform;
      return c;
    }
    if (c.uniform_l && c.uniform_r) {
      c.status = consist_status_e::ok;  // 兩眼都是單色（例如整片天空）
      return c;
    }
    if (c.ratio < lim.min_ratio || c.ratio > 1.0 / lim.min_ratio) {
      c.status = consist_status_e::ratio;
      return c;
    }
    // 整體相關太低＝結構不同。整體還像、但梯度區塊對不齊＝局部結構被縮放／換掉。
    // 舊的強度區塊 p25（c.block_corr）只記錄：正常一卡一眼的深度視差會讓它掉到 0.01，不能單獨判定。
    if (c.corr < lim.min_corr || (c.grad_valid && c.grad_corr < lim.min_grad_corr)) {
      c.status = consist_status_e::structure;
      return c;
    }
    c.status = consist_status_e::ok;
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
  };

  struct consist_window_t {
    uint32_t samples = 0;
    uint32_t ok = 0;
    uint32_t bad = 0;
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
    uint32_t bad_streak = 0;
    bool streak_warned = false;
    uint32_t warnings = 0;
    bool any_warning = false;  ///< 這一場至少一次警告（給相容結果的 consist=bad）
    bool any_bad = false;      ///< 這一場至少一次不一致（consist=warn）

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
      } else {
        bad_streak = 0;
        streak_warned = false;
      }
      note_window(s);
      r.bad_streak = bad_streak;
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
    char buf[420];
    const double ratio_avg = w.samples > 0 ? w.ratio_sum / w.samples : 0.0;
    const double corr_avg = w.samples > 0 ? w.corr_sum / w.samples : 0.0;
    const double block_avg = w.block_count > 0 ? w.block_sum / w.block_count : 0.0;
    const double grad_avg = w.grad_count > 0 ? w.grad_sum / w.grad_count : 0.0;
    std::snprintf(buf, sizeof(buf),
      "[VIPLE-DUAL-CONSIST] 10s: samples=%u ok=%u bad=%u ratio=%.2f~%.2f(avg %.2f) corr=%.2f~%.2f(avg %.2f) grad=%.2f~%.2f(avg %.2f) blk=%.2f~%.2f(avg %.2f) shift=%d..%d thumb=%.2f/%.2fms warnings=%u",
      w.samples, w.ok, w.bad, w.ratio_min, w.ratio_max, ratio_avg, w.corr_min, w.corr_max, corr_avg, w.grad_min, w.grad_max, grad_avg, w.block_min, w.block_max,
      block_avg, w.shift_min, w.shift_max, w.samples > 0 ? w.thumb_ms_sum / w.samples : 0.0, w.thumb_ms_max, warnings);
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

  /// 每個樣本的細節（開發／調門檻用）
  inline std::string format_consist_sample(const consist_sample_t &s, uint32_t streak) {
    char buf[380];
    std::snprintf(buf, sizeof(buf), "[VIPLE-DUAL-CONSIST] sample: %s ratio=%.2f corr=%.2f grad=%.2f shift=%d mean=%d/%d blk=%.2f blk50=%.2f streak=%u thumb=%.2fms",
      consist_status_name(s.status), s.ratio, s.corr, s.grad_corr, s.shift, s.mean_l, s.mean_r, s.block_corr, s.block_corr_p50, streak, s.thumb_ms);
    return buf;
  }

  /// 給 [VIPLE-VR-COMPAT] outcome 的 consist= 欄位：bad＝至少有連續 N 次不一致；warn＝零星不一致；ok＝全部一致
  inline const char *consist_outcome_name(bool any_warning, bool any_bad) {
    if (any_warning) {
      return "bad";
    }
    return any_bad ? "warn" : "ok";
  }

}  // namespace vr::compat
