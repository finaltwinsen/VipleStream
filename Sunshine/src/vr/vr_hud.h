/**
 * @file src/vr/vr_hud.h
 * @brief §VR-HUD（2026-12-18，server 端）：頭盔「串流狀態」面板要的主機端數字，也就是 STATS（VipleVr.h 的 VIPLE_VR_TLV_STATS）
 *        2.1.28 加在後面的 16 bytes 怎麼填。
 *
 * 規則（client 依這些規則判斷「不知道」，面板就不顯示那一項，不猜）：
 *   - 0 一律是「不知道」；splitPermille 例外：0 是「分工 0%」，不知道寫 0xFFFF。
 *   - 渲染解析度只有量到的才設 VIPLE_VR_STATUS_F_RENDER_MEASURED；只知道給遊戲的建議值時填建議值、不設旗標；兩者都沒有填 0。
 *     建議值不等於實際值（12-14《The Light Brigade》建議每眼 2160、遊戲多數時間只用約 1513），所以不可以拿建議值冒充量到的。
 *   - gpuState＝ONE 時一定帶原因（VIPLE_VR_DUAL_UNAVAIL_*，0＝其他原因）；中途改成一張卡是 DUAL_STOPPED，原因是 NOTICE 6 的 reason。
 *   - foveaState：client 要求了卻沒做時一定說得出是哪一種（4／5／6），否則面板只能寫「主機沒有說明原因」。
 *
 * 這個檔只有純邏輯（可離線測試，tests/unit/test_vr_hud.cpp）與幾個跨執行緒的現況值（live）。現況值由各自的來源寫：
 *   - 擷取端（display_linux_vr.cpp，Linux 與 Windows runtime 路徑）收到擷取環時寫每眼的寬高；
 *   - Windows 的 SteamVR 路徑由 bridge 從 driver_status 的 scene_render_w／h 寫（driver 量到場景層用到的範圍）；
 *   - 編排器（vr_orchestrator.cpp）寫 layer 回報的分工比例與「第二張卡畫的右眼不對」。
 * stream.cpp 每秒讀一次、組成 STATS。編排器每次 start() 清掉，上一場的值不會帶到下一場。
 */
#pragma once

// standard includes
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

// local includes
#include <moonlight-common-c/src/VipleVr.h>

namespace vr::hud {

  /// STATS 2.1.28 加的欄位（意義見 VipleVr.h）。預設值就是「全部不知道」
  struct fields_t {
    uint16_t render_w = 0;
    uint16_t render_h = 0;
    uint32_t target_kbps = 0;
    uint16_t qp_x10 = 0;
    uint16_t split_permille = 0xFFFF;
    uint8_t gpu_state = VIPLE_VR_GPU_UNKNOWN;
    uint8_t gpu_reason = 0;
    uint8_t fovea_state = VIPLE_VR_FOVEA_UNKNOWN;
    uint8_t status_flags = 0;
  };

  inline void apply(VIPLE_VR_TLV_STATS &st, const fields_t &f) {
    st.renderW = f.render_w;
    st.renderH = f.render_h;
    st.targetKbps = f.target_kbps;
    st.qpX10 = f.qp_x10;
    st.splitPermille = f.split_permille;
    st.gpuState = f.gpu_state;
    st.gpuReason = f.gpu_reason;
    st.foveaState = f.fovea_state;
    st.statusFlags = f.status_flags;
  }

  // ── 注視點：協商全部結束之後，從結果推出 foveaState ─────────────────────────

  struct fovea_in_t {
    bool pcvr = false;  ///< 不是 PCVR（M1a stub）就沒有注視點可言：不知道
    int asked_pct = 100;  ///< client 要求的中央密度（vrFovea，協商前的值；≤ 100＝沒要求）
    bool direct_app = false;  ///< §PALVR-DIRECT：直接提交的遊戲，主機一律關注視點
    bool plan_fovea_allowed = true;  ///< vr::dual_tiles::plan_t::fovea_allowed
    bool plan_tiles_only = false;  ///< plan_t::tiles_only（我們自己的編碼器只會分塊）
    bool plan_client_cannot_show = false;  ///< plan_t::client_cannot_show（client 畫不出這一場需要的分塊排法）
    bool host_tiles_off = false;  ///< 主機的 vr_fovea_tiles＝disabled（分塊的檔位是 0）
    bool client_tiles_off = false;  ///< client 帶 vrFoveaTiles=0（使用者把分塊的大小選成關）
    bool tiles_on = false;  ///< 最後有分塊（negotiated_t::tiles()）
    int final_pct = 100;  ///< 最後的 params.fovea（> 100＝有做曲線或分段曲線）
  };

  inline uint8_t fovea_state_of(const fovea_in_t &in) {
    if (!in.pcvr) {
      return VIPLE_VR_FOVEA_UNKNOWN;
    }
    if (in.asked_pct <= 100) {
      return VIPLE_VR_FOVEA_OFF_BY_CLIENT;
    }
    if (in.direct_app) {
      return VIPLE_VR_FOVEA_OFF_HOST;
    }
    if (in.tiles_on) {
      return VIPLE_VR_FOVEA_TILES;
    }
    if (in.final_pct > 100) {
      return VIPLE_VR_FOVEA_CURVE;
    }
    // 要求了卻沒做：說出是哪一種
    if (!in.plan_fovea_allowed) {
      // client 畫不出需要的排法（舊版不懂分塊、或不懂一卡一眼的每眼一段）；其餘（Windows 開發用雙影像、這條路只會編整張）是主機還不支援
      return in.plan_client_cannot_show ? VIPLE_VR_FOVEA_OFF_CLIENT_OLD : VIPLE_VR_FOVEA_OFF_HOST;
    }
    if (in.plan_tiles_only && in.host_tiles_off) {
      return VIPLE_VR_FOVEA_OFF_HOST;  // 這條路只會分塊，而主機把分塊關了
    }
    if (in.plan_tiles_only && in.client_tiles_off) {
      return VIPLE_VR_FOVEA_OFF_BY_CLIENT;  // 這條路只會分塊，而使用者在頭盔上把分塊關了：是自己的選擇，不是「沒生效」
    }
    // 只剩一種：渲染解析度沒有比串流大（分塊要至少 1.25 倍；曲線算圖不大於串流就沒有細節可放大，§VR-FOVEA-SANE-1214）
    return VIPLE_VR_FOVEA_OFF_RENDER;
  }

  // ── 顯示卡 ────────────────────────────────────────────────────────────────

  struct gpu_in_t {
    bool pcvr = false;
    bool two_gpus = false;  ///< 這一場協商成兩張卡各畫一眼（dual_eye，而且是 Linux 或 Windows runtime 路徑；Windows SteamVR 的開發用雙影像是同一張卡）
    uint8_t gpu_reason = 0;  ///< negotiated_t::gpu_reason（一張卡的原因）
    bool stopped = false;  ///< 這一場中途改成一張卡（編排器的 NOTICE 6）
    uint8_t stop_reason = 0;  ///< NOTICE 6 的 reason
  };

  struct gpu_out_t {
    uint8_t state = VIPLE_VR_GPU_UNKNOWN;
    uint8_t reason = 0;
  };

  inline gpu_out_t gpu_state_of(const gpu_in_t &in) {
    gpu_out_t o;
    if (!in.pcvr) {
      return o;
    }
    if (in.two_gpus && in.stopped) {
      o.state = VIPLE_VR_GPU_DUAL_STOPPED;
      o.reason = in.stop_reason;
    } else if (in.two_gpus) {
      o.state = VIPLE_VR_GPU_DUAL;
    } else {
      o.state = VIPLE_VR_GPU_ONE;
      o.reason = in.gpu_reason;
    }
    return o;
  }

  // ── 渲染解析度 ────────────────────────────────────────────────────────────

  struct render_t {
    uint16_t w = 0;
    uint16_t h = 0;
    bool measured = false;
  };

  /// 量到的尺寸合不合理（driver 寫的值同使用者可控，只當參考，夾在這個範圍內才採用）
  inline bool render_size_ok(uint32_t w, uint32_t h) {
    return w >= 16 && h >= 16 && w <= 8192 && h <= 8192;
  }

  /**
   * @param cap_w,cap_h   擷取端收到的每眼寬高（我們的 runtime 路徑；0＝沒有）
   * @param drv_w,drv_h   SteamVR driver 量到的場景層每眼用到的大小（0＝舊 driver 或還沒有）
   * @param sugg_w,sugg_h 給遊戲的建議值（0＝不知道）
   */
  inline render_t pick_render(uint32_t cap_w, uint32_t cap_h, uint32_t drv_w, uint32_t drv_h, uint32_t sugg_w, uint32_t sugg_h) {
    render_t r;
    if (render_size_ok(cap_w, cap_h)) {
      r = {(uint16_t) cap_w, (uint16_t) cap_h, true};
    } else if (render_size_ok(drv_w, drv_h)) {
      r = {(uint16_t) drv_w, (uint16_t) drv_h, true};
    } else if (render_size_ok(sugg_w, sugg_h)) {
      r = {(uint16_t) sugg_w, (uint16_t) sugg_h, false};
    }
    return r;
  }

  /// 遊戲用動態解析度時量到的值會一直跳：和目前顯示的差不到 5% 就不換（每秒取一次，所以是最近 1 秒的值）。
  /// 來源種類（量到／建議）變了、或變成不知道，立刻換
  struct render_hold_t {
    render_t shown;

    // 不叫 near：windows.h 把 near／far 定義成空的巨集
    static bool within_5pct(uint16_t a, uint16_t b) {
      const int d = a > b ? a - b : b - a;
      return d * 20 < std::max<int>(a, b);  // < 5%
    }

    render_t update(const render_t &next) {
      const bool same_kind = next.measured == shown.measured && next.w != 0 && shown.w != 0;
      if (!(same_kind && within_5pct(next.w, shown.w) && within_5pct(next.h, shown.h))) {
        shown = next;
      }
      return shown;
    }
  };

  // ── §DUAL-VERIFY：第二張卡畫的右眼不對（只提示，不改回一張卡）──────────────

  /// VerifyResult 的結論（viple_vr_ipc::VerifyOutcome 的值；測試用 static_assert 對過）
  inline constexpr uint32_t kVerifySame = 1;
  inline constexpr uint32_t kVerifyConverged = 2;
  inline constexpr uint32_t kVerifySecondWrong = 3;

  /// 連續兩次「第二張卡畫錯」才設 VIPLE_VR_STATUS_F_EYES_DIFFER（一次可能是剛好遇到換場景）；收到 Same／Converged 就清掉。
  /// 其他結論（第一張卡缺內容、分不出、做不到）不動
  struct eyes_differ_t {
    int wrong_streak = 0;
    bool flag = false;

    /// 回傳 flag 有沒有改變
    bool on_result(uint32_t outcome) {
      const bool before = flag;
      if (outcome == kVerifySecondWrong) {
        if (++wrong_streak >= 2) {
          flag = true;
        }
      } else if (outcome == kVerifySame || outcome == kVerifyConverged) {
        wrong_streak = 0;
        flag = false;
      }
      return flag != before;
    }
  };

  /// §VR-DUAL-CONSIST：兩眼一致性「連續不一致」的次數（consist_state_t::warnings，每一段只加一次）增加時才要 layer 核對一次。
  /// 不可以每個樣本都送（layer 自己也有節流，但 server 這邊只在狀態變成 bad 的那一刻送）
  struct consist_verify_t {
    uint32_t seen = 0;
    // §DUAL-VERIFY-MIXED（2026-12-18）：「連續 5 個樣本不一致」才算 warning，但第二張卡畫錯的地方若只在部分
    // 畫面（badeye 注入：每 3 筆 draw 少 1 筆），兩眼比對是好壞交錯（每 10 秒 2～3 個 bad），warning 永遠不會出現。
    // 所以另外看最近 10 個樣本裡 bad 的比例：≥ 30% 也請 layer 核對，兩次請求至少隔 60 秒（layer 自己另有節流）。
    static constexpr uint32_t kWindowSamples = 10;
    static constexpr uint32_t kWindowBadMin = 3;
    static constexpr double kMinGapSec = 60.0;
    uint32_t win_samples0 = 0;
    uint32_t win_bad0 = 0;
    // §DUAL-CONSIST-DRIFT（2026-12-20）：樣本都還判 ok、但兩眼比這一場先前明顯不像（consist_drift_t，自己有 60 秒起跳、
    // 每次加倍的間隔）。次數增加就請 layer 核對；離上一次請求不到 60 秒就略過這一次（layer 剛核對過）。
    uint32_t drift_seen = 0;
    double last_sent_sec = -1e9;
    const char *why = "";  ///< 最近一次回 true 的原因（給 log）

    /// samples／bad_samples＝這一場累計的樣本數與 bad 數；now_sec＝單調時間（秒）；drifts＝consist_state_t::drifts
    bool want_verify(uint32_t warnings, uint32_t samples = 0, uint32_t bad_samples = 0, double now_sec = 0.0, uint32_t drifts = 0) {
      if (warnings < seen || samples < win_samples0 || bad_samples < win_bad0 || drifts < drift_seen) {
        seen = warnings;  // 換了一場（重新計數）
        win_samples0 = samples;
        win_bad0 = bad_samples;
        drift_seen = drifts;
        last_sent_sec = -1e9;
      }
      if (drifts > drift_seen) {
        drift_seen = drifts;
        if (warnings == seen && now_sec - last_sent_sec >= kMinGapSec) {
          last_sent_sec = now_sec;
          why = "the eyes look less alike than earlier in this session";
          return true;
        }
      }
      if (warnings > seen) {
        seen = warnings;
        last_sent_sec = now_sec;
        why = "several bad samples in a row";
        return true;
      }
      if (samples - win_samples0 >= kWindowSamples) {
        const uint32_t bad = bad_samples - win_bad0;
        win_samples0 = samples;
        win_bad0 = bad_samples;
        if (bad >= kWindowBadMin && now_sec - last_sent_sec >= kMinGapSec) {
          last_sent_sec = now_sec;
          why = "many bad samples mixed with good ones";
          return true;
        }
      }
      return false;
    }
  };

  // ── 組成 STATS 的欄位 ──────────────────────────────────────────────────────

  struct stats_in_t {
    gpu_in_t gpu;
    int split_permille = -1;  ///< layer 回報的有效分工比例（effective_split_permille；-1＝沒有）
    int target_kbps = 0;  ///< 碼率控制器現在的目標（≤ 0＝不知道）
    int avg_qp_x100 = -1;  ///< 編碼器平均 QP ×100（abr_signals；< 0＝不知道）
    uint8_t fovea_state = VIPLE_VR_FOVEA_UNKNOWN;
    render_t render;
    bool eyes_differ = false;
  };

  inline fields_t compose(const stats_in_t &in) {
    fields_t f;
    const gpu_out_t g = gpu_state_of(in.gpu);
    f.gpu_state = g.state;
    f.gpu_reason = g.reason;
    if (g.state == VIPLE_VR_GPU_DUAL) {
      if (in.split_permille >= 0) {
        f.split_permille = (uint16_t) std::min(in.split_permille, 1000);
      }
      if (in.eyes_differ) {
        f.status_flags |= VIPLE_VR_STATUS_F_EYES_DIFFER;
      }
    }
    if (in.target_kbps > 0) {
      f.target_kbps = (uint32_t) in.target_kbps;
    }
    if (in.avg_qp_x100 > 0) {
      f.qp_x10 = (uint16_t) std::min((in.avg_qp_x100 + 5) / 10, 65535);
    }
    f.fovea_state = in.fovea_state;
    f.render_w = in.render.w;
    f.render_h = in.render.h;
    if (in.render.measured && in.render.w != 0) {
      f.status_flags |= VIPLE_VR_STATUS_F_RENDER_MEASURED;
    }
    return f;
  }

  inline const char *gpu_state_name(uint8_t s) {
    switch (s) {
      case VIPLE_VR_GPU_ONE: return "one";
      case VIPLE_VR_GPU_DUAL: return "two";
      case VIPLE_VR_GPU_DUAL_STOPPED: return "changed-to-one";
      default: return "?";
    }
  }

  inline const char *fovea_state_name(uint8_t s) {
    switch (s) {
      case VIPLE_VR_FOVEA_OFF_BY_CLIENT: return "off";
      case VIPLE_VR_FOVEA_TILES: return "tiles";
      case VIPLE_VR_FOVEA_CURVE: return "curve";
      case VIPLE_VR_FOVEA_OFF_RENDER: return "not-active(render-not-above-stream)";
      case VIPLE_VR_FOVEA_OFF_HOST: return "not-active(host)";
      case VIPLE_VR_FOVEA_OFF_CLIENT_OLD: return "not-active(client-too-old)";
      default: return "?";
    }
  }

  /// server 每 10 秒一行 [VIPLE-VR-HUD]（和送給頭盔的 STATS 相同，對 log 用）。? ＝不知道
  inline std::string format_log(const fields_t &f) {
    char render[48] = "?";
    if (f.render_w != 0) {
      std::snprintf(render, sizeof render, "%ux%u(%s)", (unsigned) f.render_w, (unsigned) f.render_h,
                    (f.status_flags & VIPLE_VR_STATUS_F_RENDER_MEASURED) ? "measured" : "suggested");
    }
    char split[16] = "?";
    if (f.split_permille != 0xFFFF) {
      std::snprintf(split, sizeof split, "%u.%u%%", (unsigned) f.split_permille / 10, (unsigned) f.split_permille % 10);
    }
    char target[16] = "?";
    if (f.target_kbps != 0) {
      std::snprintf(target, sizeof target, "%u", (unsigned) f.target_kbps);
    }
    char qp[16] = "?";
    if (f.qp_x10 != 0) {
      std::snprintf(qp, sizeof qp, "%u.%u", (unsigned) f.qp_x10 / 10, (unsigned) f.qp_x10 % 10);
    }
    char buf[256];
    std::snprintf(buf, sizeof buf, "render=%s | fovea=%s | gpu=%s reason=%u split=%s%s | target=%s kbps qp=%s", render, fovea_state_name(f.fovea_state),
                  gpu_state_name(f.gpu_state), (unsigned) f.gpu_reason, split, (f.status_flags & VIPLE_VR_STATUS_F_EYES_DIFFER) ? " EYES-DIFFER" : "", target, qp);
    return buf;
  }

  // ── 跨執行緒的現況值（寬高打包成 w<<16|h；0＝沒有）─────────────────────────
  namespace live {
    inline std::atomic<uint32_t> capture_eye_wh {0};  ///< 擷取端收到的每眼寬高
    inline std::atomic<uint32_t> driver_render_wh {0};  ///< SteamVR driver 量到的場景層每眼大小（已檢查範圍）
    inline std::atomic<int32_t> split_permille {-1};  ///< layer 最近一次回報的有效分工比例（-1＝沒有）
    inline std::atomic<bool> eyes_differ {false};

    inline uint32_t pack(uint32_t w, uint32_t h) {
      return render_size_ok(w, h) ? (w << 16) | (h & 0xFFFFu) : 0u;
    }

    inline uint32_t unpack_w(uint32_t v) {
      return v >> 16;
    }

    inline uint32_t unpack_h(uint32_t v) {
      return v & 0xFFFFu;
    }

    /// 新的一場（編排器 start()）：上一場的值不可帶過來
    inline void reset() {
      capture_eye_wh.store(0, std::memory_order_relaxed);
      driver_render_wh.store(0, std::memory_order_relaxed);
      split_permille.store(-1, std::memory_order_relaxed);
      eyes_differ.store(false, std::memory_order_relaxed);
    }
  }  // namespace live
}  // namespace vr::hud
