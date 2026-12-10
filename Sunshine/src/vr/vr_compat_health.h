/**
 * @file src/vr/vr_compat_health.h
 * @brief §VR-COMPAT（2026-12-09）相容性階梯的健康檢查：純函式——等 runtime 失敗算不算這一步的錯、接上之後的判斷
 *        （第一張擷取的幀、全黑、一卡一眼有沒有真的分眼、第二張卡出錯）、OpenVR→OpenXR 轉換層的 log、開場前的介面掃描。
 *        不依賴 Boost、nlohmann 與 server 全域狀態（tests/unit/test_vr_compat.cpp）。log 標籤 [VIPLE-VR-COMPAT]。
 *
 * 轉換層（2026-12-09 查原始碼）：
 *   xrizer v0.6（Linux）：log 寫 $XDG_STATE_HOME/xrizer/xrizer.txt（沒設時 ~/.local/state/xrizer/xrizer.txt），同時印 stderr；
 *     遊戲要它沒有的介面版本時記 `app requested unknown interface "IVRxxx_nnn"`（回 NULL，不當掉）、
 *     IsInterfaceVersionValid 記 `app asked about unknown interface "..."`、ClientCore 版本不認得記
 *     `Application requested unknown ClientCore version`；panic 會記 log、跳對話框、abort。
 *   OpenComposite（Windows）：log 寫 %LOCALAPPDATA%\OpenComposite\logs\opencomposite.log。不認得的介面版本由產生的
 *     CreateInterfaceByName 直接回 NULL、不記 log（README：「會跳出對話框然後當掉」）；OOVR_ABORT 記 "Abort!" 與訊息、
 *     跳 "OpenComposite Error" 對話框後 abort；STUBBED() 的訊息是 "Hit stubbed file at ..."；OpenXR 初始化失敗可能只記
 *     "Failed to enumerate XR extensions: ..." 或 xrCreateInstance 失敗而沒印 Abort!。
 *   所以 Windows 主要靠開場前的介面掃描，log 只認上面這幾行確定會出現的字。
 *
 * 介面掃描（跟 tools/third_party/openvr_iface_check.py 同一套規則）：在二進位檔裡找 ASCII 與 UTF-16LE 的
 * "IVR<名稱>_<三位數>"（可帶 "FnTable:" 前綴）。Valve 的 openvr_api.dll 只有載入器自己的介面（IVRClientCore_*），
 * 遊戲用的版本在遊戲本體、Unity 的 XR 外掛（XRSDKOpenVR.dll）、IL2CPP 的 global-metadata.dat、C# 組件裡。
 * 只有核心介面（IVRSystem、IVRCompositor）的版本轉換層一個都沒有時才判 unsupported；其他介面（綁定表會列出 SDK 的
 * 全部介面，用不用都在）只記下來。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace vr::compat {

  // ── 等 runtime 的失敗算不算這一步的錯 ───────────────────────────────────

  /// game_seen＝等待期間看過遊戲行程；pre_running＝開場前遊戲就開著；guarded＝設定有切到我們的 runtime。
  /// 遊戲從沒出現（Steam 在主機等使用者）、開場前就開著、設定沒切換：都是環境，不是這一步的錯
  inline bool wait_failure_attributable(bool game_seen, bool pre_running, bool guarded) {
    return game_seen && !pre_running && guarded;
  }

  // ── 接上之後（ACTIVE）的判斷 ────────────────────────────────────────────

  struct limits_t {
    int64_t first_frame_ms = 120000;  ///< runtime 接上之後這麼久都沒有擷取的幀（Proton 第一次編著色器、大遊戲載入要很久）
    int64_t frames_stalled_ms = 10000;  ///< ACTIVE 且已有幀之後，任一眼連續這麼久沒有新幀（毫秒）
    int64_t healthy_ms = 20000;  ///< 幀連續送了這麼久＝這一步可用（記 ok）
    int64_t black_ms = 120000;  ///< 送幀之後全黑這麼久（載入畫面常是黑的，要夠長）
    double black_min_fps = 15.0;  ///< 幀率低於這個（慢的載入畫面）不累計全黑時間
    int64_t dual_split_ms = 30000;  ///< 幀送了這麼久，第二張卡那一眼還沒有配對過的幀＝layer 沒分眼
    int dark_luma_limited = 32;  ///< 最大取樣亮度（limited range，黑=16）不超過這個算全黑
    int dark_luma_full = 16;  ///< 最大取樣亮度（full range，黑=0）不超過這個算全黑
    int dual_overheat_default_c = 90;  ///< NVML 沒給 max_op 與 slowdown 時的預設觸發溫度（°C）
    int dual_overheat_min_c = 80;  ///< 觸發溫度下限（°C）
    int dual_overheat_max_c = 95;  ///< 觸發溫度上限（°C）
    int64_t dual_overheat_sustain_ms = 10000;  ///< 過熱或硬體降頻須連續維持這麼久才觸發（毫秒）
    // §VR-COMPAT 分眼統計（layer 的 SplitStats，約 5 秒一則）：名義上一卡一眼、其實兩張卡都畫兩眼
    int64_t split_warmup_ms = 10000;  ///< 進 ACTIVE 之後這段時間的統計不算（剛開始的載入）
    int64_t split_sustain_ms = 10000;  ///< 連續「沒分眼」這麼久才判（第一則壞的到最近一則壞的）
    uint32_t split_min_permille = 200;  ///< 分到單眼的 draw、因逐眼路由只送一張卡的 draw 都低於 20%＝沒分眼
    uint32_t split_min_draws = 20;  ///< 每幀 draw 少於這個的視窗不算（載入畫面、黑畫面）
    uint32_t split_good_windows = 3;  ///< 記 works step=dual 前，至少要連續幾則「有分眼」且 draw 夠高的視窗
    uint32_t split_good_min_draws = 20;  ///< 確認分眼統計的每幀 draw 下限（與 split_min_draws 一致；低於 20 的載入畫面不算）
    int64_t split_legacy_ms = 30000;  ///< 舊 layer 不送統計：這麼久都沒收到就照以前（只看第二張卡有沒有幀）
    // §VR-COMPAT 雙卡效能比較（dual_slower）：分眼確認後量一段持續平均幀率，與同 build 單卡基準比較
    int64_t dual_slower_window_ms = 20000;  ///< 確認分眼後量測的窗口長度（毫秒）
    double dual_slower_min_ratio = 0.95;  ///< dual_fps < single_fps * 0.95 視為較慢
    double dual_slower_cap_ratio = 0.97;  ///< 達目標更新率 * 0.97（差距 <= 3%）視為頂到更新率上限
    bool perf_fallback = false;  ///< 是否啟用依效能自動退回單卡（vr_compat_perf_fallback；預設關：只測只記 log，不退回也不擋 works step=dual）
  };

  struct active_obs_t {
    int64_t since_hello_ms = 0;  ///< 進 ACTIVE（runtime 接上）多久了
    bool game_alive = true;
    int64_t streamed_ms = -1;  ///< 第一張擷取的幀到最近一張隔多久（任何模式；-1＝還沒有）
    int64_t any_frame_age_ms = -1;  ///< 任何一眼最近一幀距今多久（毫秒；-1＝還沒有）
    int64_t eye0_frame_age_ms = -1;  ///< 一卡一眼左眼最近一幀距今多久（毫秒；-1＝還沒有）
    int64_t eye1_frame_age_ms = -1;  ///< 一卡一眼右眼最近一幀距今多久（毫秒；-1＝還沒有）
    // 亮度（擷取端的取樣；沒接上時 luma_available=false，這一項不判斷）
    bool luma_available = false;
    bool luma_bright_seen = false;  ///< 看過不黑的幀
    int64_t luma_dark_ms = -1;  ///< 從第一張幀起一直黑了多久（看過不黑的就是 -1）
    // 一卡一眼
    bool dual_layer = false;  ///< 這一次有放 layer、期待它分眼
    bool dual_degraded = false;  ///< layer 已回報 DualDegraded（不得再判為 dual 可用）
    int64_t eye1_streamed_ms = -1;  ///< 第二張卡那一眼的配對幀送了多久（-1＝從沒有）
    std::string dual_overheat_reason;  ///< 過熱或硬體熱節流判定原因（由 judge_overheat() 填入；非空即退單卡）
    uint64_t split_reports = 0;  ///< 收過幾則 layer 的分眼統計（舊 layer＝0）
    bool split_good = false;  ///< 暖機之後看過「有分眼」的統計（split_judge_t::good_seen）
    std::string gpu_failure;  ///< Xid、第二條擷取停送（既有的判斷）
    bool floor = false;  ///< 這一步已經是最底：沒有幀、全黑都只記 log、不收場（沒有別的路可走）
  };

  enum class verdict_e : uint8_t {
    pending,
    healthy,  ///< 記 ok
    note,  ///< 記一筆失敗但不收場（例：layer 沒分眼，畫面照常由第一張卡出）
    failed,  ///< 記失敗；end_session＝收掉這一次（有下一步就換下一步）
  };

  struct verdict_t {
    verdict_e kind = verdict_e::pending;
    std::string check;
    std::string reason;
    bool end_session = false;
    bool dual_only = false;  ///< 只是一卡一眼的錯（退單卡）
  };

  /// §VR-COMPAT：ACTIVE 且已有幀之後，任一眼（一卡一眼時兩眼各自）連續 frames_stalled_ms 沒有新幀 → 判 frames_stalled。
  /// 一卡一眼時記 failed.dual 並同次退單卡；單卡或已是最後一階時也記失敗、結束這一次並通知 client。
  inline verdict_t judge_frames_stalled(const active_obs_t &o, const limits_t &lim = {}) {
    verdict_t v;
    if (!o.game_alive || lim.frames_stalled_ms <= 0) {
      return v;
    }
    const bool eye0_stalled = o.dual_layer && o.eye0_frame_age_ms >= lim.frames_stalled_ms;
    const bool eye1_stalled = o.dual_layer && o.eye1_frame_age_ms >= lim.frames_stalled_ms;
    const bool any_stalled = o.any_frame_age_ms >= lim.frames_stalled_ms;
    if (!eye0_stalled && !eye1_stalled && !any_stalled) {
      return v;
    }
    v.kind = verdict_e::failed;
    v.check = "frames_stalled";
    v.end_session = true;
    v.dual_only = o.dual_layer;
    if (eye0_stalled && eye1_stalled) {
      const int64_t s = std::min(o.eye0_frame_age_ms, o.eye1_frame_age_ms) / 1000;
      v.reason = "captured frames stalled on both eyes (" + std::to_string(s) + " s without a new frame)";
    } else if (eye0_stalled) {
      v.reason = "captured frames stalled on the left eye (" + std::to_string(o.eye0_frame_age_ms / 1000) + " s without a new frame)";
    } else if (eye1_stalled) {
      v.reason = "captured frames stalled on the right eye (" + std::to_string(o.eye1_frame_age_ms / 1000) + " s without a new frame)";
    } else {
      v.reason = "captured frames stalled (" + std::to_string(o.any_frame_age_ms / 1000) + " s without a new frame)";
    }
    return v;
  }

  /// §VR-COMPAT：累計全黑時間——只在亮度取樣可用、未看過亮幀且幀還在正常進來（fps >= black_min_fps）時才累計，
  /// 避免把低幀率的慢載入畫面誤判成全黑。回傳給 active_obs_t::luma_dark_ms 的毫秒數（不可用或看過亮幀＝-1）。
  struct black_sample_t {
    int64_t now_ms = 0;
    bool luma_available = false;
    bool bright_seen = false;
    double fps = -1.0;  ///< < 0＝未知／不累計；>= 0 時需達 black_min_fps 才累計
  };

  struct black_judge_t {
    int64_t last_ms = -1;
    int64_t dark_ms = 0;
  };

  inline int64_t judge_black_step(black_judge_t &j, const black_sample_t &s, const limits_t &lim = {}) {
    if (!s.luma_available || s.bright_seen) {
      j.dark_ms = 0;
      j.last_ms = s.luma_available ? s.now_ms : -1;
      return -1;
    }
    if (j.last_ms < 0 || s.now_ms < j.last_ms) {
      j.last_ms = s.now_ms;
      return j.dark_ms;
    }
    const int64_t dt = s.now_ms - j.last_ms;
    j.last_ms = s.now_ms;
    if (dt > 0 && std::isfinite(s.fps) && s.fps >= lim.black_min_fps) {
      j.dark_ms += dt;
    }
    return j.dark_ms;
  }

  /// §VR-COMPAT：遊戲在通過健康檢查（works）之前就自己結束（不是使用者／client 停止）。
  /// 記這一階的失敗（check = "game_exited_early"，屬於安全類），同一次啟動不重試。
  inline verdict_t judge_early_exit(bool game_gone, bool healthy, bool stop_requested) {
    verdict_t v;
    if (!game_gone || healthy || stop_requested) {
      return v;
    }
    v.kind = verdict_e::failed;
    v.check = "game_exited_early";
    v.reason = "the game exited before passing the health check";
    v.end_session = true;
    v.dual_only = false;
    return v;
  }

  /// 一次回一個判斷；呼叫端每個 check 只處理一次（同一個 check 之後再回也忽略）
  inline verdict_t evaluate_active(const active_obs_t &o, const limits_t &lim = {}) {
    verdict_t v;
    if (!o.gpu_failure.empty()) {
      v.kind = verdict_e::failed;
      v.check = "second_gpu";
      v.reason = "second GPU failed: " + o.gpu_failure;
      v.end_session = true;
      v.dual_only = true;
      return v;
    }
    if (!o.game_alive) {
      return v;  // 遊戲自己結束是收場，不是判斷
    }
    if (o.dual_layer && !o.dual_degraded && !o.dual_overheat_reason.empty()) {
      v.kind = verdict_e::failed;
      v.check = "dual_overheat";
      v.reason = o.dual_overheat_reason;
      v.end_session = true;
      v.dual_only = true;
      return v;
    }
    const bool has_any_frame = o.streamed_ms >= 0 || o.any_frame_age_ms >= 0 || (o.dual_layer && (o.eye0_frame_age_ms >= 0 || o.eye1_frame_age_ms >= 0));
    if (!has_any_frame) {
      if (o.since_hello_ms >= lim.first_frame_ms) {
        v.kind = o.floor ? verdict_e::note : verdict_e::failed;
        v.check = "no_first_frame";
        v.reason = "no captured frame " + std::to_string(o.since_hello_ms / 1000) + " s after the runtime connected";
        v.end_session = !o.floor;
      }
      return v;
    }
    if (const verdict_t stalled = judge_frames_stalled(o, lim); stalled.kind == verdict_e::failed) {
      return stalled;
    }
    if (o.luma_available && !o.luma_bright_seen && o.luma_dark_ms >= lim.black_ms) {
      v.kind = o.floor ? verdict_e::note : verdict_e::failed;
      v.check = "black_frames";
      v.reason = "every captured frame was black for " + std::to_string(o.luma_dark_ms / 1000) + " s";
      v.end_session = !o.floor;
      return v;
    }
    if (o.dual_layer && o.eye1_streamed_ms < 0 && o.streamed_ms >= lim.dual_split_ms) {
      v.kind = verdict_e::note;
      v.check = "dual_not_split";
      v.reason = "the layer did not split the eyes (" + std::to_string(o.streamed_ms / 1000) + " s of frames, none from the second GPU)";
      v.dual_only = true;
      return v;
    }
    const bool frames_ok = o.streamed_ms >= lim.healthy_ms;
    const bool luma_ok = !o.luma_available || o.luma_bright_seen;
    // 一卡一眼：不能已降級、第二張卡要有幀；啟用 perf_fallback 時才要求分眼統計證實真的有分（舊 layer 不送統計：等 split_legacy_ms 之後照以前）
    const uint64_t need_split_reports = std::max<uint32_t>(1, lim.split_good_windows);
    const bool split_ok = !lim.perf_fallback || (o.split_reports > 0 ? (o.split_good && o.split_reports >= need_split_reports) : o.since_hello_ms >= lim.split_legacy_ms);
    const bool dual_ok = !o.dual_layer || (!o.dual_degraded && o.eye1_streamed_ms >= lim.healthy_ms && split_ok);
    if (frames_ok && luma_ok && dual_ok) {
      v.kind = verdict_e::healthy;
      v.check = "healthy";
      v.reason = "frames for " + std::to_string(o.streamed_ms / 1000) + " s" + (o.dual_layer ? " from both GPUs" : "");
    }
    return v;
  }

  // ── 一卡一眼第二張卡過熱與硬體熱節流（NVML）────────────────────────────

  /// NVML 時脈事件／節流原因位元（nvmlClocksEventReason* 與舊名 nvmlClocksThrottleReason* 位元值相同）。
  /// 只看硬體熱節流與硬體降頻；SW thermal slowdown 是顯示卡在 target 溫度附近的正常調控，不計入過熱。
  inline constexpr uint64_t kNvmlThrottleHwSlowdown = 0x0000000000000008ull;
  inline constexpr uint64_t kNvmlThrottleSwThermalSlowdown = 0x0000000000000020ull;
  inline constexpr uint64_t kNvmlThrottleHwThermalSlowdown = 0x0000000000000040ull;
  inline constexpr uint64_t kNvmlThrottleHwOverheatMask = kNvmlThrottleHwSlowdown | kNvmlThrottleHwThermalSlowdown;

  /// 開局從 NVML 讀到的第二張卡溫度門檻（°C；舊驅動或不支援該項時為 nullopt）
  struct gpu_thermal_limits_t {
    std::optional<int> target_c;  ///< NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR（僅作 log 參考）
    std::optional<int> max_op_c;  ///< NVML_TEMPERATURE_THRESHOLD_GPU_MAX
    std::optional<int> slowdown_c;  ///< NVML_TEMPERATURE_THRESHOLD_SLOWDOWN
  };

  /// 依該卡的門檻計算觸發溫度（°C）：有 max_op 用 max_op，否則 slowdown - 2，都沒有用預設 90 °C，最後夾在 [80, 95]
  inline int dual_overheat_trigger_c(const gpu_thermal_limits_t &tl, const limits_t &lim = {}) {
    int t = lim.dual_overheat_default_c;
    if (tl.max_op_c) {
      t = *tl.max_op_c;
    } else if (tl.slowdown_c) {
      t = *tl.slowdown_c - 2;
    }
    return std::clamp(t, lim.dual_overheat_min_c, lim.dual_overheat_max_c);
  }

  /// 格式化單場開局 log：`target=83 max_op=90 slowdown=92 -> trigger 90 C`
  inline std::string format_thermal_limits(const gpu_thermal_limits_t &tl, const limits_t &lim = {}) {
    auto fmt = [](const std::optional<int> &v) {
      return v ? std::to_string(*v) : std::string("?");
    };
    return "target=" + fmt(tl.target_c) + " max_op=" + fmt(tl.max_op_c) + " slowdown=" + fmt(tl.slowdown_c) + " -> trigger " +
           std::to_string(dual_overheat_trigger_c(tl, lim)) + " C";
  }

  struct gpu_thermal_sample_t {
    int64_t now_ms = 0;  ///< 單調遞增時間（毫秒）
    std::optional<int> temp_c;
    std::optional<uint64_t> throttle_reasons;
  };

  struct overheat_judge_t {
    int64_t temp_since_ms = -1;  ///< 連續達到觸發溫度的起始時間（-1＝目前沒有）
    int64_t hw_throttle_since_ms = -1;  ///< 連續出現 HW thermal/HW slowdown 的起始時間（-1＝目前沒有）
  };

  /// 評估第二張卡的溫度與節流狀態：溫度 >= trigger 連續 >= 10 s，或 HW thermal／HW slowdown 連續 >= 10 s，即判 dual_overheat
  inline verdict_t judge_overheat(
    overheat_judge_t &j,
    const gpu_thermal_sample_t &s,
    const gpu_thermal_limits_t &tl,
    const limits_t &lim = {}
  ) {
    const int trigger = dual_overheat_trigger_c(tl, lim);
    const bool temp_hot = s.temp_c && *s.temp_c >= trigger;
    if (temp_hot) {
      if (j.temp_since_ms < 0 || s.now_ms < j.temp_since_ms) {
        j.temp_since_ms = s.now_ms;
      }
    } else {
      j.temp_since_ms = -1;
    }

    const uint64_t hw_bits = s.throttle_reasons ? (*s.throttle_reasons & kNvmlThrottleHwOverheatMask) : 0ull;
    const bool hw_throttled = hw_bits != 0ull;
    if (hw_throttled) {
      if (j.hw_throttle_since_ms < 0 || s.now_ms < j.hw_throttle_since_ms) {
        j.hw_throttle_since_ms = s.now_ms;
      }
    } else {
      j.hw_throttle_since_ms = -1;
    }

    const int64_t temp_dur_ms = j.temp_since_ms >= 0 ? (s.now_ms - j.temp_since_ms) : 0;
    const int64_t thr_dur_ms = j.hw_throttle_since_ms >= 0 ? (s.now_ms - j.hw_throttle_since_ms) : 0;
    const bool temp_fired = temp_hot && temp_dur_ms >= lim.dual_overheat_sustain_ms;
    const bool thr_fired = hw_throttled && thr_dur_ms >= lim.dual_overheat_sustain_ms;

    if (!temp_fired && !thr_fired) {
      return {};
    }

    auto throttle_desc = [](uint64_t bits) -> std::string {
      std::string out;
      if ((bits & kNvmlThrottleHwThermalSlowdown) != 0) {
        out += "HW_THERMAL_SLOWDOWN";
      }
      if ((bits & kNvmlThrottleHwSlowdown) != 0) {
        if (!out.empty()) {
          out += "|";
        }
        out += "HW_SLOWDOWN";
      }
      return out;
    };

    verdict_t v;
    v.kind = verdict_e::failed;
    v.check = "dual_overheat";
    v.end_session = true;
    v.dual_only = true;
    if (temp_fired) {
      v.reason = "the second GPU overheated: temp=" + std::to_string(*s.temp_c) + " C >= trigger " + std::to_string(trigger) + " C for " +
                 std::to_string(temp_dur_ms / 1000) + " s";
      if (hw_throttled) {
        v.reason += " (throttle=" + throttle_desc(hw_bits) + ")";
      }
    } else {
      v.reason = "the second GPU hit " + throttle_desc(hw_bits) + " for " + std::to_string(thr_dur_ms / 1000) + " s";
      if (s.temp_c) {
        v.reason += " (temp=" + std::to_string(*s.temp_c) + " C, trigger=" + std::to_string(trigger) + " C)";
      }
    }
    return v;
  }

  // ── 一卡一眼有沒有真的分眼（layer 的 SplitStats）────────────────────────
  //
  // 這個判斷只做「完全沒分眼」的快速篩檢（draw-count share 是篩檢條件，不是效能指標）：
  // 實測像 Arizona Sunshine 雖然分眼比例可達 74%，但因第二張卡較弱，雙卡仍跑得比單卡慢；實際有沒有比單卡快由下面的
  // dual_slower（持續幀率比較）把關，兩者互補。
  //
  // 12-09 host 實例：Eleven Table Tennis 新版＋OpenComposite 跑一卡一眼，layer 認不出眼睛陣列（MP-STAT 左眼=0 右眼=0、
  // 每個 draw 兩張卡都送）：第二張卡畫全部，比單卡還慢（116 對 234 fps），GTX 1660 Ti 約 30 秒就過熱，但沒有任何錯誤。
  // 此外，旁觀鏡頭（VIPLE_MIRROR_VRAM_SPECTATOR）與前置繪圖層跳過（VIPLE_MIRROR_SKIP_OTHER_EYE_PRE）本來就會在未知眼別時
  // 把部分非眼別 draw 只送給 A 卡（約佔半數），所以 layer 回報的 one_gpu_permille 只計「因逐眼路由（左右眼貼圖或 SBS viewport）
  // 而只送一張卡的 draw」，不含非眼別原因只送一張卡的 draw。
  // 判斷：暖機之後，每幀 draw 夠多的視窗裡「分到單眼的 draw」與「因逐眼路由只送一張卡的 draw」都低於門檻，連續 split_sustain_ms。
  // 兩個都要低：multiview 的遊戲每個 draw 都送兩張卡（各畫一眼），但分到單眼的比例高，不算沒分；SBS 遊戲分到單眼為 0，
  // 但逐眼只送一張卡的比例高（第二張卡有省到），也不算沒分。而眼睛沒認出、僅非眼別 draw 送單卡時兩個比例皆為 0 → 判沒分眼。

  struct split_sample_t {
    int64_t since_active_ms = 0;  ///< 收到這則統計時進 ACTIVE 多久
    uint32_t split_permille = 0;
    uint32_t one_gpu_permille = 0;
    uint32_t draws_per_frame = 0;
  };

  struct split_judge_t {
    int64_t bad_since_ms = -1;  ///< 第一則「沒分眼」的時刻（-1＝目前不是）
    int64_t bad_last_ms = -1;
    uint32_t good_streak = 0;  ///< 連續「有分眼且每幀 draw >= split_good_min_draws」的視窗數
    bool good_seen = false;  ///< 暖機之後連續看過 N 則有效分眼統計，且期間沒有 suspect／低 draw 視窗
  };

  enum class split_verdict_e : uint8_t {
    ignored,  ///< 暖機中、或這個視窗 draw 太少
    splitting,
    suspect,  ///< 沒分眼，但還不夠久
    not_splitting,  ///< 判定：退單卡
  };

  inline split_verdict_e judge_split(split_judge_t &j, const split_sample_t &s, const limits_t &lim = {}) {
    if (s.since_active_ms < lim.split_warmup_ms || s.draws_per_frame < lim.split_min_draws) {
      j.good_streak = 0;
      j.good_seen = false;
      return split_verdict_e::ignored;
    }
    if (s.split_permille >= lim.split_min_permille || s.one_gpu_permille >= lim.split_min_permille) {
      j.bad_since_ms = -1;
      j.bad_last_ms = -1;
      if (s.draws_per_frame >= lim.split_good_min_draws) {
        ++j.good_streak;
        if (j.good_streak >= std::max<uint32_t>(1, lim.split_good_windows)) {
          j.good_seen = true;
        }
      } else {
        // 介於 split_min_draws 與 split_good_min_draws 之間（例：載入畫面 32 draws）：
        // 照舊重置沒分眼計時（維持既有 not_splitting 判斷），但不算進確認分眼
        j.good_streak = 0;
        j.good_seen = false;
      }
      return split_verdict_e::splitting;
    }
    j.good_streak = 0;
    j.good_seen = false;
    if (j.bad_since_ms < 0) {
      j.bad_since_ms = s.since_active_ms;
    }
    j.bad_last_ms = s.since_active_ms;
    return j.bad_last_ms - j.bad_since_ms >= lim.split_sustain_ms ? split_verdict_e::not_splitting : split_verdict_e::suspect;
  }

  /// §VR-COMPAT：依 perf_fallback 設定決定 judge_split() 回報 not_splitting 時是否真的退回單卡。
  /// perf_fallback 關閉時回 pending 並帶上 check="dual_not_splitting" 與原因（供記 log），不記失敗也不結束場次。
  inline verdict_t evaluate_split_verdict(split_verdict_e sv, uint32_t split_permille, uint32_t one_gpu_permille, std::string_view detail,
                                          const limits_t &lim = {}) {
    verdict_t v;
    if (sv != split_verdict_e::not_splitting) {
      return v;
    }
    v.check = "dual_not_splitting";
    v.reason = "the layer is not splitting the eyes: " + std::to_string(split_permille / 10) + "% of draws for one eye, " +
               std::to_string(one_gpu_permille / 10) + "% on one GPU (" + std::string(detail) + ")";
    v.dual_only = true;
    if (lim.perf_fallback) {
      v.kind = verdict_e::failed;
      v.end_session = true;
    }
    return v;
  }

  // ── 雙卡持續幀率與單卡基準比較（dual_slower）─────────────────────────────

  struct dual_speed_input_t {
    double dual_fps = 0.0;  ///< 分眼確認後持續窗口量到的雙卡平均幀率
    double single_fps = 0.0;  ///< 同一 build 的單卡基準幀率（<= 0＝沒有基準）
    double target_fps = 0.0;  ///< 這一場協商的顯示更新率／目標幀率（Hz；0＝未知）
    double single_target_fps = 0.0;  ///< 單卡基準那一場的目標更新率（Hz；0＝未知）
  };

  struct dual_speed_verdict_t {
    bool has_baseline = false;
    bool slower = false;  ///< true＝雙卡顯著比單卡慢且非同在更新率上限
    bool fallback = false;  ///< true＝實際應退單卡（slower && lim.perf_fallback）
    double cap_fps = 0.0;  ///< 供 log 印出的 (cap …)
    std::string reason;  ///< "dual X fps vs single Y fps"
  };

  /// §VR-COMPAT（dual_slower）：比對雙卡與單卡基準平均幀率。
  /// 無單卡基準→保留；若兩者皆達目標更新率 97% 以上（或雙卡已達本場更新率上限），視為同頂更新率上限、不判較慢；
  /// 否則 dual_fps < single_fps * 0.95 時判 slower，且僅在 perf_fallback 啟用時設 fallback = true。
  inline dual_speed_verdict_t judge_dual_speed(const dual_speed_input_t &in, const limits_t &lim = {}) {
    dual_speed_verdict_t v;
    if (!std::isfinite(in.single_fps) || in.single_fps <= 0.0) {
      return v;
    }
    v.has_baseline = true;
    const double cur_cap = (std::isfinite(in.target_fps) && in.target_fps > 0.0) ? in.target_fps : 0.0;
    const double base_cap = (std::isfinite(in.single_target_fps) && in.single_target_fps > 0.0) ? in.single_target_fps : 0.0;
    v.cap_fps = cur_cap > 0.0 ? cur_cap : base_cap;
    if (!std::isfinite(in.dual_fps) || in.dual_fps <= 0.0) {
      return v;
    }
    const bool dual_at_cur_cap = cur_cap > 0.0 && in.dual_fps >= cur_cap * lim.dual_slower_cap_ratio;
    const bool both_at_cap = v.cap_fps > 0.0 && in.dual_fps >= v.cap_fps * lim.dual_slower_cap_ratio &&
                             in.single_fps >= v.cap_fps * lim.dual_slower_cap_ratio;
    if (!dual_at_cur_cap && !both_at_cap && in.dual_fps < in.single_fps * lim.dual_slower_min_ratio) {
      v.slower = true;
      v.fallback = lim.perf_fallback;
      char buf[128] {};
      std::snprintf(buf, sizeof(buf), "dual %.1f fps vs single %.1f fps", in.dual_fps, in.single_fps);
      v.reason = buf;
    }
    return v;
  }

  inline std::string format_dual_vs_single(const dual_speed_input_t &in, const dual_speed_verdict_t &v) {
    char dbuf[32] {}, sbuf[32] {}, cbuf[32] {};
    std::snprintf(dbuf, sizeof(dbuf), "%.1f", std::isfinite(in.dual_fps) ? in.dual_fps : 0.0);
    std::snprintf(sbuf, sizeof(sbuf), "%.1f", std::isfinite(in.single_fps) ? in.single_fps : 0.0);
    if (v.cap_fps > 0.0) {
      std::snprintf(cbuf, sizeof(cbuf), "%.0f", v.cap_fps);
    } else {
      std::snprintf(cbuf, sizeof(cbuf), "-");
    }
    const char *action = !v.slower ? "keep" : (v.fallback ? "fallback" : "would fall back (perf fallback disabled)");
    return std::string("[VIPLE-VR-COMPAT] dual vs single: dual=") + dbuf + " single=" + sbuf + " (cap " + cbuf + ") -> " + action;
  }

  struct luma_sample_t {
    int mean = -1;
    int max = -1;
  };

  /// 一張幀是否全黑：只有最大取樣亮度也低於極小門檻才算黑（limited range 黑=16 採 <= 32；full range 黑=0 採 <= 16）
  inline bool luma_dark(int max_y, bool full_range = false, const limits_t &lim = {}) {
    return max_y <= (full_range ? lim.dark_luma_full : lim.dark_luma_limited);
  }

  /// §VR-COMPAT：從 BGRA8 取樣列計算平均與最大亮度（BT.709 Y，0–255），與 Linux nvenc_cuda.cpp 的 sample_luma 語意一致：
  /// 每列每 4 個像素取一點並計算算術平均與最大值；無效輸入回 {-1, -1}。
  inline luma_sample_t sample_bgra_luma(const uint8_t *data, size_t row_pitch, int width, int rows, bool full_range = false) {
    if (data == nullptr || width < 16 || rows <= 0 || row_pitch < static_cast<size_t>(width) * 4u) {
      return {};
    }
    uint64_t sum = 0;
    uint64_t count = 0;
    int max_y = 0;
    for (int y = 0; y < rows; ++y) {
      const uint8_t *row = data + static_cast<size_t>(y) * row_pitch;
      for (int x = 0; x < width; x += 4) {
        const size_t off = static_cast<size_t>(x) * 4u;
        const float b = static_cast<float>(row[off + 0]);
        const float g = static_cast<float>(row[off + 1]);
        const float r = static_cast<float>(row[off + 2]);
        float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        if (!full_range) {
          luma = 16.0f + (219.0f / 255.0f) * luma;
        }
        const int v = std::clamp(static_cast<int>(luma + 0.5f), 0, 255);
        sum += static_cast<uint64_t>(v);
        max_y = std::max(max_y, v);
        ++count;
      }
    }
    return count == 0 ? luma_sample_t {} : luma_sample_t {static_cast<int>(sum / count), max_y};
  }

  // ── 介面名稱 ─────────────────────────────────────────────────────────────

  /// "IVRSystem_022" → "IVRSystem"（不是這種形狀回空）
  inline std::string iface_family(std::string_view iface) {
    const size_t us = iface.rfind('_');
    if (us == std::string_view::npos || us < 4 || iface.size() - us != 4 || iface.substr(0, 3) != "IVR") {
      return {};
    }
    for (size_t i = us + 1; i < iface.size(); ++i) {
      if (!std::isdigit(static_cast<unsigned char>(iface[i]))) {
        return {};
      }
    }
    return std::string(iface.substr(0, us));
  }

  /// 沒有它遊戲一定起不來的介面：初始化、繪圖、提交畫面
  inline bool core_family(std::string_view family) {
    return family == "IVRSystem" || family == "IVRCompositor" || family == "IVRClientCore";
  }

  // ── 轉換層的 log ─────────────────────────────────────────────────────────

  struct shim_report_t {
    std::set<std::string> unknown;  ///< 遊戲要了、轉換層沒有的介面
    bool fatal = false;  ///< 轉換層自己放棄了（abort／panic／對話框）
    std::string fatal_line;  ///< 第一行致命的訊息（已過濾成可印的 ASCII、截短）
  };

  namespace detail {
    inline std::string printable(std::string_view s, size_t max) {
      std::string out;
      for (const char ch : s) {
        if (out.size() >= max) {
          out += "...";
          break;
        }
        const unsigned char c = static_cast<unsigned char>(ch);
        out.push_back(c >= 0x20 && c < 0x7f ? ch : '?');
      }
      return out;
    }

    inline bool icontains(std::string_view hay, std::string_view needle) {
      if (needle.size() > hay.size()) {
        return false;
      }
      for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        size_t j = 0;
        while (j < needle.size() && std::tolower(static_cast<unsigned char>(hay[i + j])) == std::tolower(static_cast<unsigned char>(needle[j]))) {
          ++j;
        }
        if (j == needle.size()) {
          return true;
        }
      }
      return false;
    }

    inline bool is_name_char(char c) {
      return std::isalpha(static_cast<unsigned char>(c)) != 0;
    }

    /// 一行裡所有 IVR<字母>_<三位數>（後面不再接數字）
    inline void find_ifaces(std::string_view line, std::set<std::string> &out) {
      size_t pos = 0;
      while ((pos = line.find("IVR", pos)) != std::string_view::npos) {
        size_t i = pos + 3;
        while (i < line.size() && is_name_char(line[i])) {
          ++i;
        }
        if (i > pos + 3 && i + 4 <= line.size() && line[i] == '_' && std::isdigit(static_cast<unsigned char>(line[i + 1])) &&
            std::isdigit(static_cast<unsigned char>(line[i + 2])) && std::isdigit(static_cast<unsigned char>(line[i + 3])) &&
            (i + 4 == line.size() || !std::isdigit(static_cast<unsigned char>(line[i + 4])))) {
          out.insert(std::string(line.substr(pos, i + 4 - pos)));
          pos = i + 4;
        } else {
          pos += 3;
        }
      }
    }
  }  // namespace detail

  /// 讀轉換層的 log（xrizer 或 OpenComposite，認得的字見檔頭）。text 是這一次啟動寫的內容（檔案的修改時間由呼叫端核對）
  inline shim_report_t parse_shim_log(std::string_view text) {
    shim_report_t r;
    size_t pos = 0;
    while (pos < text.size()) {
      const size_t nl = text.find('\n', pos);
      const std::string_view line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      pos = nl == std::string_view::npos ? text.size() : nl + 1;
      const bool unknown_iface = detail::icontains(line, "unknown interface") || detail::icontains(line, "unsupported interface");
      if (unknown_iface) {
        detail::find_ifaces(line, r.unknown);
      }
      const bool fatal = detail::icontains(line, "requested unknown ClientCore version") || detail::icontains(line, "panicked at") ||
                         line.find("Abort!") != std::string_view::npos || line.find("Hit stubbed file at") != std::string_view::npos ||
                         line.find("OpenComposite Error") != std::string_view::npos ||
                         detail::icontains(line, "Failed to enumerate XR extensions") ||
                         detail::icontains(line, "Failed to create XR instance") ||
                         detail::icontains(line, "xrCreateInstance failed");
      if (fatal && !r.fatal) {
        r.fatal = true;
        r.fatal_line = detail::printable(line, 200);
      }
    }
    return r;
  }

  struct shim_verdict_t {
    bool fail = false;
    std::string reason;
    std::string unknown_list;  ///< 全部不認得的介面（log 與失敗原因用）
  };

  /// 轉換層放棄了，或遊戲要的核心介面它沒有 → 這一場不會起來（不必等 90 秒）
  inline shim_verdict_t judge_shim(const shim_report_t &r, const char *shim_name) {
    shim_verdict_t v;
    std::string core;
    for (const auto &i : r.unknown) {
      v.unknown_list += v.unknown_list.empty() ? "" : ",";
      v.unknown_list += i;
      if (core_family(iface_family(i))) {
        core += core.empty() ? "" : ",";
        core += i;
      }
    }
    if (r.fatal) {
      v.fail = true;
      v.reason = std::string(shim_name) + " gave up: " + r.fatal_line;
    } else if (!core.empty()) {
      v.fail = true;
      v.reason = "the game needs " + core + ", which " + shim_name + " does not implement";
    }
    return v;
  }

  // ── 開場前的介面掃描 ─────────────────────────────────────────────────────

  using iface_map_t = std::map<std::string, std::set<int>>;

  /// 二進位內容裡的 ASCII 與 UTF-16LE "IVR<字母>_<三位數>"，併進 out（名稱 → 版本）
  inline void extract_ifaces(std::string_view b, iface_map_t &out) {
    const size_t n = b.size();
    auto digit = [](char c) {
      return c >= '0' && c <= '9';
    };
    // ASCII
    for (size_t pos = 0; (pos = b.find("IVR", pos)) != std::string_view::npos;) {
      size_t i = pos + 3;
      while (i < n && detail::is_name_char(b[i]) && i - pos < 64) {
        ++i;
      }
      if (i > pos + 3 && i + 4 <= n && b[i] == '_' && digit(b[i + 1]) && digit(b[i + 2]) && digit(b[i + 3]) && (i + 4 == n || !digit(b[i + 4]))) {
        out[std::string(b.substr(pos, i - pos))].insert((b[i + 1] - '0') * 100 + (b[i + 2] - '0') * 10 + (b[i + 3] - '0'));
        pos = i + 4;
      } else {
        pos += 3;
      }
    }
    // UTF-16LE（C# 的字串常數）
    static constexpr char kU16[] = {'I', '\0', 'V', '\0', 'R', '\0'};
    const std::string_view u16(kU16, sizeof(kU16));
    for (size_t pos = 0; (pos = b.find(u16, pos)) != std::string_view::npos;) {
      size_t i = pos + 6;
      std::string name = "IVR";
      while (i + 1 < n && detail::is_name_char(b[i]) && b[i + 1] == '\0' && name.size() < 64) {
        name.push_back(b[i]);
        i += 2;
      }
      auto u16digit = [&](size_t k) {
        return k + 1 < n && digit(b[k]) && b[k + 1] == '\0';
      };
      if (name.size() > 3 && i + 8 <= n && b[i] == '_' && b[i + 1] == '\0' && u16digit(i + 2) && u16digit(i + 4) && u16digit(i + 6) && !u16digit(i + 8)) {
        out[name].insert((b[i + 2] - '0') * 100 + (b[i + 4] - '0') * 10 + (b[i + 6] - '0'));
        pos = i + 8;
      } else {
        pos += 6;
      }
    }
  }

  struct iface_verdict_t {
    std::string verdict;  ///< ok｜unsupported｜unknown｜not_openvr
    std::string detail;
  };

  namespace detail {
    inline std::string versions(const std::set<int> &v) {
      std::string s;
      for (const int x : v) {
        char buf[8];
        const int n = x < 0 || x > 999 ? 0 : x;
        buf[0] = static_cast<char>('0' + n / 100);
        buf[1] = static_cast<char>('0' + n / 10 % 10);
        buf[2] = static_cast<char>('0' + n % 10);
        buf[3] = '\0';
        s += s.empty() ? "" : "/";
        s += buf;
      }
      return s;
    }
  }  // namespace detail

  /// 遊戲那邊的核心介面（IVRSystem、IVRCompositor）每一種都要至少有一個版本是轉換層有的；轉換層整種都沒有時不判
  /// （多半是它的字串沒有原樣放在檔案裡）。遊戲那邊沒有核心介面＝不是 OpenVR 遊戲、或掃的檔案不含遊戲的呼叫
  inline iface_verdict_t compare_ifaces(const iface_map_t &game, const iface_map_t &shim) {
    iface_verdict_t v;
    bool game_core = false;
    std::string missing;
    std::string other;
    for (const auto &[name, vers] : game) {
      const bool core = core_family(name) && name != "IVRClientCore";
      const auto it = shim.find(name);
      bool covered = false;
      if (it != shim.end()) {
        for (const int x : vers) {
          covered = covered || it->second.count(x) != 0;
        }
      }
      if (core) {
        game_core = true;
        if (it != shim.end() && !it->second.empty() && !covered) {
          missing += missing.empty() ? "" : ", ";
          missing += name + "_" + detail::versions(vers) + " (shim has " + detail::versions(it->second) + ")";
        }
      } else if (!covered && it != shim.end() && !it->second.empty()) {
        other += other.empty() ? "" : ", ";
        other += name + "_" + detail::versions(vers);
      }
    }
    if (shim.find("IVRSystem") == shim.end() && shim.find("IVRCompositor") == shim.end()) {
      v.verdict = "unknown";
      v.detail = "no interface versions found in the translation layer";
      return v;
    }
    if (!game_core) {
      v.verdict = "not_openvr";
      v.detail = "no IVRSystem/IVRCompositor version found in the scanned game files";
      return v;
    }
    if (!missing.empty()) {
      v.verdict = "unsupported";
      v.detail = missing;
      return v;
    }
    v.verdict = "ok";
    v.detail = other.empty() ? std::string() : "other versions the translation layer lacks (may be unused): " + other;
    return v;
  }

  /// 要不要讀這個檔（rel_lower：相對遊戲安裝目錄、小寫、'/' 分隔；depth：0＝安裝目錄本身那一層）
  inline bool scan_candidate(std::string_view rel_lower, int depth) {
    const size_t slash = rel_lower.rfind('/');
    const std::string_view name = slash == std::string_view::npos ? rel_lower : rel_lower.substr(slash + 1);
    auto ends = [&](std::string_view suf) {
      return name.size() >= suf.size() && name.substr(name.size() - suf.size()) == suf;
    };
    const bool binary = ends(".dll") || ends(".so") || ends(".exe");
    if (name == "global-metadata.dat") {
      return true;  // IL2CPP 的字串表
    }
    if (!binary) {
      return false;
    }
    for (const char *key : {"openvr", "steamvr", "xrsdk", "unityplayer", "assembly-csharp"}) {
      if (name.find(key) != std::string_view::npos) {
        return true;
      }
    }
    // 遊戲本體：安裝目錄與下一層的 exe（Unreal 在 <專案>/Binaries/Win64，深一點）
    if (ends(".exe")) {
      return depth <= 1 || rel_lower.find("/binaries/win64/") != std::string_view::npos;
    }
    return false;
  }

}  // namespace vr::compat
