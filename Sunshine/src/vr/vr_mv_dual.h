/**
 * @file src/vr/vr_mv_dual.h
 * @brief §VR-DUAL-MV（HS4，2026-12-20）：雙顯卡（一幀兩張影像）的主機協力向量——協商、格子、合併、配對與預算的純邏輯。
 *
 * 背景：SteamVR 那條路（Windows）的向量由 D3D11 擷取從一張並排影像估出來。雙顯卡沒有這張影像——
 * 左右眼各在自己的卡上——所以每張卡在自己剛轉好的 NV12 上估自己那一眼（vr_mv_est_core.h 的 CUDA kernel），這裡再把
 * 兩眼的格子左右排成一張。線上格式、旗標、頭盔端的用法都和單顯卡完全相同（vr_mv_codec.h）。
 *
 * 規則：
 * - 兩眼同進退：任一眼沒算出來，這一張就不送。不會一隻眼有位移、另一隻眼是零。
 * - 「上一張」永遠是上一張真的編出去的影像，不看 tick 差（半速時相鄰兩張串流影像差好幾個 tick）。
 * - 沒有上一張可比、頭轉太快、信心低：照單顯卡送歸零＋reset 標頭，頭盔那一格不補。
 *
 * §VR-SINGLE-MV（HS14；Linux 2.1.196 起）：Linux 主機、與 Windows 走我們自己的 runtime 的單顯卡場次也用這一套。一個編碼器編兩眼，
 * 所以在同一張 NV12 上分兩個範圍（view_rect）各估一次，其餘（配對、合併、預算、停用）完全相同。
 *
 * 只有純函式與小狀態，不依賴 CUDA 與平台；單元測試 tests/unit/test_vr_mv_dual.cpp。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "src/fruc_srv_auto_off.h"

namespace vr::mv_dual {

  // ── 協商 ───────────────────────────────────────────────

  struct negotiate_in_t {
    bool wanted = false;  ///< client 要向量（vrSrvFruc 或 vrMvHalf，vr_mv_half.h 的 wants_vectors）
    bool enabled = false;  ///< vr_fruc_srv 沒有關
    bool pcvr = false;
    bool multilink = false;  ///< T_MV 走多連線的資料報
    bool pyrowave = false;
    bool dual = false;  ///< 這一場一幀兩張影像
    bool client_dual_mv = false;  ///< client 宣告 VIPLE_VR_CLIENT_CAP_DUAL_MV
    bool cuda_runtime = false;  ///< 兩眼走 CUDA 編碼器的那條路（Linux 主機，或 Windows 的 runtime 路徑）
    bool single_path = false;  ///< 單顯卡的估計器能不能用（Windows：D3D11 擷取或 runtime 路徑的 CUDA；Linux：CUDA 編碼器）
  };

  /// 這一場主機送不送協力向量。dual＝false 時和原本的條件完全相同；雙顯卡多看 client 的能力位元，
  /// 舊 client（沒有那個位元）照舊得不到 vrSrvFruc=1、由頭盔自己估
  constexpr bool negotiate(const negotiate_in_t &in) {
    if (!in.wanted || !in.enabled || !in.pcvr || !in.multilink || in.pyrowave) {
      return false;
    }
    return in.dual ? (in.client_dual_mv && in.cuda_runtime) : in.single_path;
  }

  // ── 格子 ───────────────────────────────────────────────

  struct eye_grid_t {
    bool ok = false;
    int l3_w = 0, l3_h = 0;  ///< 1/8 亮度（這一隻眼）
    int l4_w = 0, l4_h = 0;  ///< 1/16
    int out_w = 0, out_h = 0;  ///< 這一隻眼輸出的格數；合併後寬是兩倍
  };

  /**
   * 這一隻眼的格子。img_w×roi_h＝拿來估的範圍（分塊時只有上半的全視野）；max_w／max_h＝合併之後的格數上限
   * （頭盔解碼端的上限，VRMV_MAX_GRID_W／H）。1/8 超過就退 1/16，再超過就不做。兩眼尺寸相同，所以一定同一級。
   */
  constexpr eye_grid_t eye_grid(int img_w, int roi_h, int max_w, int max_h) {
    eye_grid_t g;
    if (img_w < 64 || roi_h < 64) {
      return g;
    }
    g.l4_w = img_w / 16;
    g.l4_h = roi_h / 16;
    g.l3_w = g.l4_w * 2;
    g.l3_h = g.l4_h * 2;
    if (g.l3_w * 2 <= max_w && g.l3_h <= max_h) {
      g.out_w = g.l3_w;
      g.out_h = g.l3_h;
    } else if (g.l4_w * 2 <= max_w && g.l4_h <= max_h) {
      g.out_w = g.l4_w;
      g.out_h = g.l4_h;
    } else {
      return g;
    }
    g.ok = true;
    return g;
  }

  /// 編碼影像（NV12 的 Y）裡拿來估一隻眼的範圍
  struct view_rect_t {
    bool ok = false;
    int x = 0;  ///< 左緣（上緣永遠是 0）
    int w = 0;
    int h = 0;
  };

  /**
   * @param side  -1＝這張編碼影像只有一隻眼（雙顯卡）；0／1＝兩眼左右並排（單顯卡），取左／右半
   * @param tile_h 分塊時每塊的高（全視野在上排），0＝不分塊
   */
  constexpr view_rect_t view_rect(int enc_w, int enc_h, int tile_h, int side) {
    view_rect_t r;
    if (enc_w <= 0 || enc_h <= 0 || tile_h < 0 || tile_h > enc_h || side < -1 || side > 1 || (side >= 0 && enc_w % 2 != 0)) {
      return r;
    }
    r.w = side >= 0 ? enc_w / 2 : enc_w;
    r.x = side == 1 ? r.w : 0;
    r.h = tile_h > 0 ? tile_h : enc_h;
    r.ok = true;
    return r;
  }

  // ── 合併 ───────────────────────────────────────────────

  struct stats_t {
    uint32_t active = 0;  ///< 有位移的格
    uint32_t low_conf = 0;  ///< 其中殘差大的
    uint64_t resid_q8 = 0;
    uint64_t speed_q8 = 0;
  };

  /// 把一隻眼的格子寫進並排那張的左半（eye＝0）或右半（eye＝1），統計累加。
  /// Cell 要有 qx、qy（並排 UV×4096）、resid_q8、speed_q8（vr_mv_est_core.h 的 viple_mv_cell_t）
  template<class Cell>
  inline void merge_eye(const Cell *cells, int eye, int eye_w, int eye_h, int16_t *vx, int16_t *vy, stats_t &stats) {
    const int full_w = eye_w * 2;
    for (int y = 0; y < eye_h; ++y) {
      const Cell *src = cells + static_cast<size_t>(y) * eye_w;
      int16_t *dx = vx + static_cast<size_t>(y) * full_w + (eye != 0 ? eye_w : 0);
      int16_t *dy = vy + static_cast<size_t>(y) * full_w + (eye != 0 ? eye_w : 0);
      for (int x = 0; x < eye_w; ++x) {
        dx[x] = src[x].qx;
        dy[x] = src[x].qy;
        if (src[x].qx != 0 || src[x].qy != 0) {
          ++stats.active;
          stats.low_conf += src[x].resid_q8 > 25 ? 1u : 0u;  // 0.10
          stats.resid_q8 += src[x].resid_q8;
          stats.speed_q8 += src[x].speed_q8;
        }
      }
    }
  }

  /// 信心低＝整張不可信（切鏡頭、閃光）。門檻同單顯卡的 is_low_confidence_frame
  constexpr bool low_confidence(uint32_t total_cells, const stats_t &s) {
    if (s.active < std::max<uint32_t>(24u, total_cells / 675u)) {
      return false;
    }
    const double n = static_cast<double>(s.active);
    const double resid = static_cast<double>(s.resid_q8) / (256.0 * n);
    const double speed = static_cast<double>(s.speed_q8) / (256.0 * n);
    return static_cast<double>(s.low_conf) / n >= 0.35 || (resid >= 0.06 && speed >= 3.0);
  }

  // ── 跟上一張串流影像的配對 ───────────────────────────

  struct pair_t {
    bool ok = false;  ///< 有上一張可比，而且頭沒有轉太快（約 10 度以內）
    bool too_fast = false;
    float wvec[3] {0.0f, 0.0f, 0.0f};  ///< 2·(q_prev⁻¹·q_cur).xyz
    float move[3] {0.0f, 0.0f, 0.0f};  ///< 頭移動了多少（公尺，上一張的頭部座標）
    bool moved_ok = false;  ///< move 可信；false＝位置不知道或跳了一下（重新置中），只用轉動

    /// §VR-MV-PARALLAX：離頭中心 eye_x 公尺（右為正）的那隻眼移動了多少。頭轉動時眼睛也會跟著移
    void eye_move(float eye_x, float out[3]) const {
      out[0] = out[1] = out[2] = 0.0f;
      if (!ok || !moved_ok) {
        return;
      }
      const float x = 0.5f * wvec[0], y = 0.5f * wvec[1], z = 0.5f * wvec[2];
      const float w = std::sqrt(std::max(0.0f, 1.0f - x * x - y * y - z * z));
      out[0] = move[0] - 2.0f * (y * y + z * z) * eye_x;
      out[1] = move[1] + 2.0f * (x * y + w * z) * eye_x;
      out[2] = move[2] + 2.0f * (x * z - w * y) * eye_x;
    }
  };

  /// 上一張「真的編出去」的影像的頭部姿態。估計器的亮度緩衝跟著它走：have＝false 時緩衝裡的內容不可以拿來比
  struct ref_t {
    bool have = false;
    float rot[4] {0.0f, 0.0f, 0.0f, 1.0f};
    float pos[3] {0.0f, 0.0f, 0.0f};
    bool have_pos = false;

    void drop() {
      have = false;
    }

    /// 兩張卡上都真的留著上一張的亮度才算數；任一眼沒有（編碼器剛重開）就兩眼一起重新開始
    void require(bool left_has_luma, bool right_has_luma) {
      if (!left_has_luma || !right_has_luma) {
        have = false;
      }
    }

    /// at＝頭的位置（公尺；nullptr＝不知道）
    void set(bool pose_valid, const float q[4], const float *at = nullptr) {
      have = pose_valid;
      have_pos = at != nullptr;
      if (have_pos) {
        std::memcpy(pos, at, sizeof(pos));
      }
      std::memcpy(rot, q, sizeof(rot));
    }

    pair_t pair(bool pose_valid, const float b[4], const float *at = nullptr) const {
      pair_t r;
      if (!have || !pose_valid) {
        return r;
      }
      const float ax = -rot[0], ay = -rot[1], az = -rot[2], aw = rot[3];
      float d[4] = {
        aw * b[0] + ax * b[3] + ay * b[2] - az * b[1],
        aw * b[1] - ax * b[2] + ay * b[3] + az * b[0],
        aw * b[2] + ax * b[1] - ay * b[0] + az * b[3],
        aw * b[3] - ax * b[0] - ay * b[1] - az * b[2],
      };
      const float sign = d[3] < 0.0f ? -1.0f : 1.0f;
      if (!(d[3] * sign > 0.9962f)) {
        r.too_fast = true;
        return r;
      }
      for (int i = 0; i < 3; ++i) {
        r.wvec[i] = 2.0f * sign * d[i];
      }
      r.ok = true;
      if (have_pos && at != nullptr) {
        // 兩張之間走超過 20 cm 不是頭在動，是座標換了
        const float m[3] = {at[0] - pos[0], at[1] - pos[1], at[2] - pos[2]};
        const float d2 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
        if (d2 < 0.2f * 0.2f) {
          // 換到上一張的頭部座標：q⁻¹ · m
          const float tx = 2.0f * (ay * m[2] - az * m[1]);
          const float ty = 2.0f * (az * m[0] - ax * m[2]);
          const float tz = 2.0f * (ax * m[1] - ay * m[0]);
          r.move[0] = m[0] + aw * tx + (ay * tz - az * ty);
          r.move[1] = m[1] + aw * ty + (az * tx - ax * tz);
          r.move[2] = m[2] + aw * tz + (ax * ty - ay * tx);
          r.moved_ok = true;
        }
      }
      return r;
    }
  };

  // ── 預算 ───────────────────────────────────────────────

  /// 影像送出之後幾 ms 內向量要好。送出端最多等 2 ms（Windows；Linux 4 ms，stream.cpp 的 wait_state），
  /// 影像封包送完本身還要一點時間；比這個晚的向量多半沒上車，頭盔那一格就不補。
  /// Linux 等得比較久（3～4 ms 的向量仍會送出），門檻跟著放到 4 ms；Windows 維持 2 ms／3 ms 不變。
#ifdef _WIN32
  constexpr double k_late_ms = 3.0;
#else
  constexpr double k_late_ms = 4.0;
#endif

  /// 編碼執行緒在影像送出之後最多等兩張卡幾 ms（兩眼合計）。下一張的編碼排在這後面：GPU 被遊戲佔住時寧可放棄這一張的
  /// 向量，也不讓影像變慢。不低於 k_late_ms：Windows 是 4 > 3；Linux 同為 4，內部等滿期限時 slow 已經算 late
  constexpr double k_wait_max_ms = 4.0;
  static_assert(k_wait_max_ms >= k_late_ms);

  /// 一張的成本（ms）。編碼執行緒在影像送出之後才等 GPU 做完、合併、壓縮；gpu_ms＝both_eyes_gpu_ms()
  constexpr double picture_cost_ms(double gpu_ms, double wait_ms, double pack_ms) {
    return std::max(pack_ms, 0.0) + std::max(std::max(wait_ms, 0.0), gpu_ms);
  }

  /// 兩眼合起來的 GPU 時間。兩張卡同時做：取較慢的；同一張卡照順序做（同一條 stream）：相加。負的＝量不到，當 0
  constexpr double both_eyes_gpu_ms(double left_ms, double right_ms, bool one_gpu) {
    const double l = std::max(left_ms, 0.0);
    const double r = std::max(right_ms, 0.0);
    return one_gpu ? l + r : std::max(l, r);
  }

  /// §VR-GAME-MV-LATE：送出端等不到的向量會由背景執行緒補送，單顯卡這條路「來不及」的界線因此不再是送出端等的那 2 ms。
  /// 補送的期限是一整個串流幀，頭盔要到中間那一格非畫不可才用它；留四成給網路與頭盔，晚過六成間隔才算來不及。
  /// 沿用 3 ms 的話，3～5 ms 就好、都有補送到的向量會被當成白算，約 20 秒後整條停用 60～300 秒
  constexpr double single_late_limit_ms(double interval_ms) {
    return std::max(k_late_ms, 0.60 * interval_ms);
  }

  /**
   * §VR-MV-AFTER-SEND：SteamVR 那條路（Windows 的 vr_fruc_mv.cpp）用的「來不及」窗口。
   * 向量的收尾在影像送出之後才做，送出端最多等 2 ms（Windows；Linux 4 ms，k_late_ms 分別是 3／4 ms）：比 k_late_ms 晚好的向量算完也沒人送，頭盔那一格不補，
   * 下一格沒有參考也不補。一秒一個窗口，超過四分之一來不及就把這一秒當成成本超標；呼叫端接在原本
   * 「連續超標 15 秒就停用」的規則上（跟 budget_monitor_t 同一個比例）。時間由呼叫端給（秒，單調遞增）。
   */
  struct late_window_t {
    /// 兩張之間隔超過這麼久＝中斷過（遊戲自己的向量接手、逾時重編的重複張、換擷取環都不經過這裡）
    static constexpr double k_gap_s = 0.5;

    double window_start_s = -1.0;
    double last_s = -1.0;
    int n = 0;
    int late = 0;
    bool slow = false;  ///< 上一個完整窗口的結論；下一個窗口滿一秒之前沿用
    /// 最近一次 on_picture 是從頭算的（第一張，或中斷過）。呼叫端看到要把自己累積的「已經連續慢了幾秒」一起歸零：
    /// 中斷的那一段沒有量到任何東西，不能算成連續。逐張交錯略過（間隔不到 k_gap_s）不算中斷，累積照舊
    bool restarted = false;

    void reset() {
      *this = {};
    }

    /// 一張收尾完。lag_ms＝影像送出到向量好的時間。回傳 true＝目前算來不及
    bool on_picture(double now_s, double lag_ms, double limit_ms = k_late_ms) {
      // 中斷之後從頭算：中斷前那半個窗口的張數與結論都是舊的，沿用的話恢復後第一秒不管多快都算超標
      restarted = window_start_s < 0.0 || now_s - last_s > k_gap_s;
      if (restarted) {
        *this = {};
        restarted = true;
        window_start_s = now_s;
      }
      last_s = now_s;
      ++n;
      late += lag_ms > limit_ms ? 1 : 0;
      if (now_s - window_start_s >= 1.0) {
        slow = late * 4 > n;
        window_start_s = now_s;
        n = late = 0;
      }
      return slow;
    }
  };

  /**
   * 一秒一個窗口的自動停用（規則與退避都用 fruc_srv_auto 的 flat_monitor_t：成本超過一張間隔的四成連續 15 秒、
   * 或超過整個間隔連續 3 秒就停；60／180／300 秒後重試，嚴重的 300／900／1800 秒）。
   * 多一條：超過四分之一的向量來不及跟上影像（k_late_ms）也算成本超標。少一份向量頭盔至少兩格不補（這一張，和拿它當
   * 核對參考的下一張），而頭盔自己估每一張都補得出來：到這個程度就該停、讓它自己估，不必等到過半。
   * 時間由呼叫端給（秒，單調遞增），測試不必等。
   */
  struct budget_monitor_t {
    fruc_srv_auto::flat_monitor_t mon;
    bool off = false;
    double off_until_s = 0.0;
    double cooldown_s = 0.0;
    double window_start_s = -1.0;
    double sum_ms = 0.0;
    double last_avg_ms = 0.0;
    double last_budget_ms = 0.0;
    int n = 0;
    int late = 0;

    /// 停用中而且還沒到重試時間。到了就解除並回報 retried（呼叫端印一行）
    bool blocked(double now_s, bool *retried) {
      if (!off) {
        return false;
      }
      if (now_s < off_until_s) {
        return true;
      }
      off = false;
      mon.on_reenable();
      idle();
      if (retried != nullptr) {
        *retried = true;
      }
      return false;
    }

    /// 這段時間沒有在估（全速、等待畫面）：窗口重來，不拿空檔當一秒
    void idle() {
      window_start_s = -1.0;
      sum_ms = 0.0;
      n = late = 0;
    }

    /// 一張做完。回傳 true＝從現在起停用（cooldown_s 秒）
    bool on_picture(double now_s, double cost_ms, bool is_late, double interval_ms) {
      if (window_start_s < 0.0) {
        window_start_s = now_s;
      }
      sum_ms += cost_ms;
      ++n;
      late += is_late ? 1 : 0;
      if (now_s - window_start_s < 1.0) {
        return false;
      }
      fruc_srv_auto::window_t w;
      w.budget_ms = interval_ms > 0.0 ? interval_ms : fruc_srv_auto::budget_ms(0);
      w.avg_cost_ms = sum_ms / static_cast<double>(n);
      if (late * 4 > n) {
        w.avg_cost_ms = std::max(w.avg_cost_ms, w.budget_ms * fruc_srv_auto::k_cost_ratio * 1.01);
      }
      last_avg_ms = w.avg_cost_ms;
      last_budget_ms = w.budget_ms;
      idle();
      window_start_s = now_s;
      if (mon.on_window(w, false).action != fruc_srv_auto::action_e::disable) {
        return false;
      }
      cooldown_s = mon.on_disable();
      off = true;
      off_until_s = now_s + cooldown_s;
      idle();
      return true;
    }
  };

}  // namespace vr::mv_dual
