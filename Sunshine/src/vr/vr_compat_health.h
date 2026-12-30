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

// lib includes
#include <moonlight-common-c/src/VipleVr.h>

namespace vr::compat {

  /// §DUAL-RULES（2026-12-17）：一卡一眼、兩眼一起停而遊戲沒在交幀，這麼久才改一張卡重開（兩種模式都是）。實測載入最長停 23.3 秒
  ///（Arizona Sunshine Remake，雙卡）、單卡 37.9 秒，原本的 30 秒會把慢載入誤收。也不能只記 log 不處理：第二張卡卡死時 layer 拿著鎖
  /// 等它、遊戲的執行緒交不了幀，外表就是「遊戲沒交幀」，頭盔會一直停在那一張。取 120 秒（最長的 3 倍）。
  /// 「兩眼一起停」只有 judge_frames_stalled() 判；vr_dualgpu_state.h 的 capture_stalled() 只看第二張卡那一眼單獨停。
  inline constexpr int64_t kBothEyesIdleMs = 120000;

  // ── 等 runtime 的失敗算不算這一步的錯 ───────────────────────────────────

  /// game_seen＝等待期間看過遊戲行程；pre_running＝開場前遊戲就開著；guarded＝設定有切到我們的 runtime。
  /// 遊戲從沒出現（Steam 在主機等使用者）、開場前就開著、設定沒切換：都是環境，不是這一步的錯
  inline bool wait_failure_attributable(bool game_seen, bool pre_running, bool guarded) {
    return game_seen && !pre_running && guarded;
  }

  // ── 等 runtime 的上限（§VR-WAIT-BUDGET，2026-12-16）──────────────────────
  //
  // 原本固定 90 秒、從送出 steam://launch 起算。12-16 真頭盔實測（CachyOS，2.1.16）Hellsweeper VR：Steam 送出後 25 秒才出現
  // 第一個 wine 行程、36 秒遊戲本體才起來，遊戲自己初始化到第一次碰 OpenVR 又要 21～60 秒（12-10 四場：21、21、55、60 秒），
  // 90.1 秒逾時時遊戲還在初始化。Steam 帶起遊戲的時間各場 4～37 秒不等，與遊戲無關，不該算在遊戲頭上。
  // 改成：遊戲本體出現之後給 after_game_ms；還沒出現時照舊從送出起算 after_game_ms（Steam 根本沒開遊戲，不必多等）；
  // 另設從送出起算的總上限 total_ms（一直不接上的遊戲仍會收場）。
  // 呼叫端的「送出」時刻沿用會被 Steam 自己在忙（著色器、雲端同步）與 HOLD 接回往後推的那一個，兩個上限都跟著延後。

  struct wait_limits_t {
    /// 遊戲本體出現後等 runtime 接上的上限：12-10／12-16 Hellsweeper 的遊戲初始化最久 60 秒，留 1.5 倍
    int64_t after_game_ms = 90000;
    /// 從送出啟動起算的總上限：12-16 各場 Steam 帶起遊戲最久 37 秒（不含 Steam 自己在忙的時間，那段另外延後）＋上面的 90 秒
    /// ＝127 秒，取 180 秒；也是「沒有分辨出遊戲本體」時的退路上限的兩倍
    int64_t total_ms = 180000;
  };

  enum class wait_expiry_e : uint8_t {
    none,
    after_game,  ///< 遊戲本體出現（或還沒出現時：送出啟動）之後滿 after_game_ms
    total,  ///< 從送出啟動起算滿 total_ms
  };

  /// since_launch_ms＝送出啟動（或最近一次延後）到現在；since_game_ms＝遊戲本體出現到現在（-1＝還沒出現）。
  /// 遊戲本體比「最近一次延後」還早出現時（since_game_ms > since_launch_ms）照延後的時刻算。
  inline wait_expiry_e wait_runtime_expiry(int64_t since_launch_ms, int64_t since_game_ms, const wait_limits_t &lim = {}) {
    if (since_launch_ms >= lim.total_ms) {
      return wait_expiry_e::total;
    }
    const int64_t base = since_game_ms >= 0 ? std::min(since_launch_ms, since_game_ms) : since_launch_ms;
    return base >= lim.after_game_ms ? wait_expiry_e::after_game : wait_expiry_e::none;
  }

  inline const char *wait_expiry_name(wait_expiry_e e) {
    switch (e) {
      case wait_expiry_e::after_game:
        return "after-game";
      case wait_expiry_e::total:
        return "total";
      case wait_expiry_e::none:
        return "none";
    }
    return "none";
  }

  /// §VR-WAIT-BUDGET：/proc/<pid>/comm（最多 15 字元，可帶結尾換行）是不是遊戲本體起來之前的啟動輔助行程
  /// （Proton 的 python 腳本、wine 的常駐行程、Proton 版 Steam 用戶端）。Linux 掃到的「這款遊戲的行程」最早出現的是
  /// Steam 的啟動外殼，不能拿它當遊戲本體：12-16 Hellsweeper 送出後 3 秒掃到的是
  /// `reaper pressure-vessel x86_64-linux-gn`（其他場還有 `_v2-entry-point`、`i386-linux-gnu-`），wine 25 秒才起來。
  /// 認錯的後果都只是退回舊行為：把輔助行程當成本體＝提早起算；把本體當成輔助＝照送出時刻起算。
  inline bool launch_helper_comm(std::string_view comm) {
    while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r' || comm.back() == ' ')) {
      comm.remove_suffix(1);
    }
    if (comm.empty()) {
      return true;
    }
    for (const std::string_view prefix : {"python", "wine", "pressure-vessel", "pv-", "steam-runtime-", "srt-", "x86_64-linux-", "i386-linux-"}) {
      if (comm.substr(0, prefix.size()) == prefix) {
        return true;
      }
    }
    for (const std::string_view name : {"proton", "sh", "bash", "reaper", "bwrap", "steam-launch-wrapper", "_v2-entry-point", "explorer.exe", "services.exe",
                                        "plugplay.exe", "svchost.exe", "rpcss.exe", "steam.exe", "start.exe", "conhost.exe", "tabtip.exe", "xalia.exe",
                                        "iscriptevaluator.exe", "gameoverlayui", "ldconfig", "localedef", "gamemoderun", "mangohud"}) {
      // comm 最多 15 字元：長名字只比前 15 個
      if (comm == name.substr(0, 15)) {
        return true;
      }
    }
    return false;
  }

  /// §VR-WAIT-BUDGET：等 runtime 逾時（hello_timeout）要不要寫進相容紀錄。逾時當下遊戲還活著、而且這筆會記在最底一階時不記：
  /// 最底一階下一場照樣會用（沒有別的路），記了只會讓上面的一卡一眼被跳過——一次慢啟動不該有這個後果
  /// （12-16 Hellsweeper：逾時時遊戲還在初始化）。記的那一階底下還有別的路（Windows 的 runtime，下面是 SteamVR）照舊要記，
  /// 下一場才會改走那條路。
  inline bool hello_timeout_recordable(bool game_running_now, bool record_step_is_floor) {
    return !(game_running_now && record_step_is_floor);
  }

  // ── 第二張卡的編碼器開不起來：什麼時候收掉這一次、改一張卡重開 ────────

  enum class attempt_phase_e : uint8_t {
    before_launch,  ///< 還沒送出 steam://
    wait_runtime,  ///< 送出了，遊戲還沒接上 runtime
    active,  ///< 遊戲接上了
  };

  /// §DUAL-RULES：編碼器在頭盔一連上就開，失敗常常比遊戲行程出現還早好幾秒。送出啟動之後、遊戲接上之前不可以收：那時沒有行程可以
  /// 結束，Steam 那一次啟動照樣進行，第二次會撞上它（同一款遊戲開兩份、當成開場前就開著、讀到已經還原的設定而帶起 SteamVR），
  /// 還會留下「啟用」也擋的 game_exited 紀錄。所以只在兩個時機收：還沒送出就不要送；接上之後 finish() 才真的結束得了遊戲。
  /// 等待期間串流由第一張卡的編碼器撐著；遊戲一直沒接上就照一般的逾時處理。
  /// pre_running（Linux）＝開場前遊戲就開著：它接不上這一場，改一張卡重開也一樣，不為了編碼器多等一輪。
  inline bool encoder_failure_ends_attempt(attempt_phase_e phase, bool pre_running = false) {
    switch (phase) {
      case attempt_phase_e::before_launch:
        return !pre_running;
      case attempt_phase_e::wait_runtime:
        return false;
      case attempt_phase_e::active:
        return true;
    }
    return false;
  }

  // ── 接上之後（ACTIVE）的判斷 ────────────────────────────────────────────

  struct limits_t {
    int64_t first_frame_ms = 120000;  ///< runtime 接上之後這麼久都沒有擷取的幀（Proton 第一次編著色器、大遊戲載入要很久）
    /// ACTIVE 且已有幀之後連續這麼久沒有新幀（毫秒）。12-16 起只用在看得出是擷取端的問題時：一卡一眼只有一眼停、
    /// 或遊戲確定還在交幀（runtime 的戳記在前進）而擷取沒有幀。其餘（遊戲自己沒交幀、或分不出來）用下面兩個
    int64_t frames_stalled_ms = 10000;
    /// 一卡一眼、兩眼一起停而遊戲沒在交幀（載入）：這麼久才退回單卡（見 kBothEyesIdleMs）
    int64_t frames_idle_dual_ms = kBothEyesIdleMs;
    /// 最底一階（沒有更低的可以退）、遊戲沒在交幀：這麼久才記一筆，而且遊戲還活著就不結束整場。12-10 Arizona Sunshine 單卡
    /// 正常載入就有 14.2 與 37.9 秒不交幀（之後 60～100 fps 正常），12-16 被 10 秒門檻結束整場。取 120 秒（37.9 秒的 3 倍，
    /// 與 first_frame_ms／black_ms 一致）
    int64_t frames_idle_floor_ms = 120000;
    /// 最近這麼久內看過 runtime 戳記前進＝遊戲現在還在交幀（編排器每秒看一次，留 3 次）
    int64_t submit_fresh_ms = 3000;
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
    // §VR-COMPAT 分眼統計（layer 的 SplitStats，約 5 秒一則）：名義上一卡一眼、其實兩張卡都畫兩眼（只記 log）
    int64_t split_warmup_ms = 10000;  ///< 進 ACTIVE 之後這段時間的統計不算（剛開始的載入）
    int64_t split_sustain_ms = 10000;  ///< 連續「沒分眼」這麼久才判（第一則壞的到最近一則壞的）
    uint32_t split_min_permille = 200;  ///< 分到單眼的 draw、因逐眼路由只送一張卡的 draw 都低於 20%＝沒分眼
    uint32_t split_min_draws = 20;  ///< 每幀 draw 少於這個的視窗不算（載入畫面、黑畫面）
  };

  struct active_obs_t {
    int64_t since_hello_ms = 0;  ///< 進 ACTIVE（runtime 接上）多久了
    bool game_alive = true;
    int64_t streamed_ms = -1;  ///< 第一張擷取的幀到最近一張隔多久（任何模式；-1＝還沒有）
    int64_t any_frame_age_ms = -1;  ///< 任何一眼最近一幀距今多久（毫秒；-1＝還沒有）
    int64_t eye0_frame_age_ms = -1;  ///< 一卡一眼左眼最近一幀距今多久（毫秒；-1＝還沒有）
    int64_t eye1_frame_age_ms = -1;  ///< 一卡一眼右眼最近一幀距今多久（毫秒；-1＝還沒有）
    /// 遊戲最近一次交幀（runtime 在 xrEndFrame／release 蓋的戳記前進）距今多久（-1＝不知道：沒有戳記、或這一次還沒看過它前進）
    int64_t submit_age_ms = -1;
    int64_t submit_run_ms = -1;  ///< 戳記已經連續前進多久（中斷超過 submit_fresh_ms 就重算；-1＝不知道）
    // 亮度（擷取端的取樣；沒接上時 luma_available=false，這一項不判斷）
    bool luma_available = false;
    bool luma_bright_seen = false;  ///< 看過不黑的幀
    int64_t luma_dark_ms = -1;  ///< 從第一張幀起一直黑了多久（看過不黑的就是 -1）
    // 一卡一眼
    bool dual_layer = false;  ///< 這一次有放 layer、期待它分眼
    bool dual_degraded = false;  ///< layer 已回報 DualDegraded（不得再判為 dual 可用）
    int64_t eye1_streamed_ms = -1;  ///< 第二張卡那一眼的配對幀送了多久（-1＝從沒有）
    std::string gpu_failure;  ///< Xid、第二條擷取停送（既有的判斷）
    bool floor = false;  ///< 這一步已經是最底：沒有幀、全黑都只記 log、不收場（沒有別的路可走）
  };

  enum class verdict_e : uint8_t {
    pending,
    healthy,  ///< 記 ok
    note,  ///< 記一筆失敗但不收場（例：layer 沒分眼，畫面照常由第一張卡出）
    failed,  ///< 記失敗；end_session＝收掉這一次（有下一步就換下一步）
  };

  /// 停幀的是哪一眼（一卡一眼才有；左眼＝第一張卡、右眼＝第二張卡）
  enum class stall_side_e : uint8_t {
    none,
    left,
    right,
    both,
  };

  struct verdict_t {
    verdict_e kind = verdict_e::pending;
    std::string check;
    std::string reason;
    bool end_session = false;
    bool dual_only = false;  ///< 只是一卡一眼的錯（退單卡）
    stall_side_e stall_side = stall_side_e::none;  ///< frames_stalled：哪一眼停了
  };

  /// §DUAL-RULES：改用一張卡重開時，NOTICE 6 的 reason（頭盔顯示的那一句）。說不出是哪一種時用原本那句
  inline uint8_t relaunch_notice_reason(std::string_view check, stall_side_e side = stall_side_e::none) {
    if (check == "second_gpu" || (check == "frames_stalled" && side == stall_side_e::right)) {
      return VIPLE_VR_DUAL_NOTICE_SECOND_GPU;
    }
    if (check == "no_first_frame" || check == "black_frames" || (check == "frames_stalled" && side == stall_side_e::both)) {
      return VIPLE_VR_DUAL_NOTICE_NO_PICTURE;
    }
    return VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU;
  }

  // ── 遊戲有沒有在交幀（runtime 的戳記）──────────────────────────────────
  //
  // 擷取幀的幀齡只看得到「server 沒收到幀」，分不出是遊戲在載入（自己沒交幀）還是擷取壞了。runtime 每次 xrEndFrame
  // （一卡一眼由 layer 擷取時在 release）都會蓋一筆戳記，編排器每秒讀一次最新那筆的 tick：值有變＝遊戲在交幀。

  struct submit_track_t {
    uint64_t last_tick = 0;  ///< 上一次讀到的 tick（0＝還沒有基準）
    int64_t last_change_ms = -1;  ///< 最近一次看到 tick 改變的時刻（-1＝這一次嘗試還沒看過）
    int64_t run_start_ms = -1;  ///< 這一段連續前進從哪個時刻開始
  };

  struct submit_obs_t {
    int64_t age_ms = -1;
    int64_t run_ms = -1;
  };

  /// 每次輪詢呼叫一次。tick＝runtime 最新戳記的 tick（0＝沒有戳記或讀到一半，這一次略過）。第一次讀到的值只當基準
  /// （可能是上一次嘗試留下的），之後值有變才算交幀。
  inline submit_obs_t submit_step(submit_track_t &t, int64_t now_ms, uint64_t tick, const limits_t &lim = {}) {
    if (tick != 0) {
      if (t.last_tick == 0) {
        t.last_tick = tick;
      } else if (tick != t.last_tick) {
        t.last_tick = tick;
        if (t.last_change_ms < 0 || now_ms - t.last_change_ms > lim.submit_fresh_ms) {
          t.run_start_ms = now_ms;
        }
        t.last_change_ms = now_ms;
      }
    }
    submit_obs_t o;
    if (t.last_change_ms >= 0) {
      o.age_ms = std::max<int64_t>(0, now_ms - t.last_change_ms);
      o.run_ms = o.age_ms <= lim.submit_fresh_ms ? std::max<int64_t>(0, t.last_change_ms - t.run_start_ms) : 0;
    }
    return o;
  }

  // ── 有沒有人在串流 ──────────────────────────────────────────────────────
  //
  // 沒有串流場次時（client 斷線、等它接回來）server 不收幀，幀齡會一直變大而遊戲照樣在交幀，看起來跟擷取壞掉一模一樣。
  // 12-17 Little Nightmares VR：頭盔的網路斷線，10 秒後遊戲被關掉，還記成一卡一眼失敗。沒有場次時一律不判，
  // 接回來之後停幀時間從接回來那一刻算起。

  struct watch_track_t {
    int64_t since_ms = -1;  ///< 現在這一段「有場次」從哪個時刻開始（-1＝現在沒有）
  };

  /// 每次輪詢呼叫一次。回傳已經連續有場次多久（毫秒）；現在沒有場次回 -1
  inline int64_t watch_step(watch_track_t &t, int64_t now_ms, bool streaming) {
    if (!streaming) {
      t.since_ms = -1;
      return -1;
    }
    if (t.since_ms < 0) {
      t.since_ms = now_ms;
    }
    return std::max<int64_t>(0, now_ms - t.since_ms);
  }

  /// 幀齡最多只算「有場次」的這一段；沒有場次回 -1（不判）。-1（還沒有幀）照舊
  inline int64_t watched_age(int64_t age_ms, int64_t watched_ms) {
    return watched_ms < 0 ? -1 : std::min(age_ms, watched_ms);
  }

  /// 停幀的現況：停了多久、這次適用哪個門檻、看起來是不是擷取端的問題
  struct stall_view_t {
    int64_t paused_ms = -1;  ///< 最久沒有新幀的那一條串流停了多久（-1＝還沒有幀）
    int64_t limit_ms = 0;  ///< 這次適用的門檻
    bool capture_side = false;  ///< 只有一眼停、或遊戲確定還在交幀：不是遊戲在載入
    bool submitting = false;  ///< 遊戲確定還在交幀
    bool eye0 = false;  ///< 左眼已達門檻（只有一卡一眼）
    bool eye1 = false;
    bool any = false;  ///< 任何模式的串流已達門檻
  };

  inline stall_view_t frames_stall_view(const active_obs_t &o, const limits_t &lim = {}) {
    stall_view_t s;
    const int64_t quick = lim.frames_stalled_ms;
    // 遊戲自己沒交幀（或分不出來）時的門檻：一卡一眼與最底一階都是 120 秒。中間那一階（Windows 的單卡 runtime，下面還有
    // SteamVR）12-16 沒有實測資料，維持 quick
    const int64_t idle = std::max(quick, o.dual_layer ? lim.frames_idle_dual_ms : (o.floor ? lim.frames_idle_floor_ms : quick));
    // 戳記連續前進了至少 quick、而且最近還在前進：遊戲整段停幀期間都在交幀。只看「最近有一筆」不夠——載入結束的那一瞬間
    // 戳記比擷取幀早幾毫秒到，會被看成「有交幀、沒有擷取」
    s.submitting = o.submit_age_ms >= 0 && o.submit_age_ms <= lim.submit_fresh_ms && o.submit_run_ms >= quick;
    // 「還在出幀」＝最近 submit_fresh_ms 內有幀。不可以拿 quick 當界線：兩眼一起停時兩邊的幀齡差幾毫秒，取樣剛好落在
    // 「一眼滿 10 秒、另一眼差一點」就會看成只有一眼停，把正常的載入收掉
    auto fresh = [&](int64_t age) {
      return age >= 0 && age < lim.submit_fresh_ms;
    };
    // 遊戲沒交幀時兩眼一起停；一眼停、另一眼還在出幀＝第二張卡或那一條擷取的問題
    const bool one_sided = o.dual_layer && ((o.eye0_frame_age_ms >= quick && fresh(o.eye1_frame_age_ms)) ||
                                            (o.eye1_frame_age_ms >= quick && fresh(o.eye0_frame_age_ms)));
    s.capture_side = one_sided || s.submitting;
    s.limit_ms = s.capture_side ? quick : idle;
    s.paused_ms = o.any_frame_age_ms;
    if (o.dual_layer) {
      s.paused_ms = std::max({s.paused_ms, o.eye0_frame_age_ms, o.eye1_frame_age_ms});
      s.eye0 = o.eye0_frame_age_ms >= s.limit_ms;
      s.eye1 = o.eye1_frame_age_ms >= s.limit_ms;
      if ((s.eye0 || s.eye1) && !one_sided && o.eye0_frame_age_ms >= 0 && o.eye1_frame_age_ms >= 0) {
        s.eye0 = s.eye1 = true;  // 兩眼一起停，只是其中一眼先到門檻
      }
    }
    s.any = o.any_frame_age_ms >= s.limit_ms;
    return s;
  }

  /// 幀現在停著（任何一條串流滿 frames_stalled_ms 沒有新幀）：不論門檻到了沒，這段期間不可記成 healthy
  inline bool frames_paused(const active_obs_t &o, const limits_t &lim = {}) {
    return lim.frames_stalled_ms > 0 && frames_stall_view(o, lim).paused_ms >= lim.frames_stalled_ms;
  }

  /// §VR-COMPAT：ACTIVE 且已有幀之後沒有新幀 → 判 frames_stalled。門檻分三種（12-16 起，依據見 limits_t）：
  ///   - 看得出是擷取端的問題（一卡一眼只有一眼停、或遊戲確定還在交幀）：frames_stalled_ms（10 秒），照舊 failed＋收場；
  ///   - 一卡一眼、兩眼一起停而遊戲沒在交幀（或分不出來）：frames_idle_dual_ms（120 秒），記 failed.dual 並同次退單卡；
  ///   - 最底一階、遊戲沒在交幀（或分不出來）：frames_idle_floor_ms（120 秒）才記一筆（note），遊戲還活著就不結束整場
  ///     ——沒有別的路可退，結束只會讓載入重來（照 no_first_frame／black_frames 在最底一階的慣例）。
  /// 遊戲行程已經不在時不判（那是收場）。
  inline verdict_t judge_frames_stalled(const active_obs_t &o, const limits_t &lim = {}) {
    verdict_t v;
    if (!o.game_alive || lim.frames_stalled_ms <= 0) {
      return v;
    }
    const stall_view_t s = frames_stall_view(o, lim);
    if (!s.eye0 && !s.eye1 && !s.any) {
      return v;
    }
    // 最底一階而且不是擷取端的問題：只記、不收場（要改成滿 120 秒也收場，把這一行改成 false）
    const bool keep_session = o.floor && !s.capture_side;
    v.kind = keep_session ? verdict_e::note : verdict_e::failed;
    v.check = "frames_stalled";
    v.end_session = !keep_session;
    v.dual_only = o.dual_layer;
    v.stall_side = s.eye0 && s.eye1 ? stall_side_e::both : s.eye0 ? stall_side_e::left : s.eye1 ? stall_side_e::right : stall_side_e::none;
    const char *tail = s.submitting ? " s without a new frame while the game kept submitting)" : " s without a new frame)";
    if (s.eye0 && s.eye1) {
      const int64_t secs = std::min(o.eye0_frame_age_ms, o.eye1_frame_age_ms) / 1000;
      v.reason = "captured frames stalled on both eyes (" + std::to_string(secs) + tail;
    } else if (s.eye0) {
      v.reason = "captured frames stalled on the left eye (" + std::to_string(o.eye0_frame_age_ms / 1000) + tail;
    } else if (s.eye1) {
      v.reason = "captured frames stalled on the right eye (" + std::to_string(o.eye1_frame_age_ms / 1000) + tail;
    } else {
      v.reason = "captured frames stalled (" + std::to_string(o.any_frame_age_ms / 1000) + tail;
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
  /// 記這一階的失敗（check = "game_exited_early"），同一次啟動不重試；擋不擋下一場看 vr_compat.h 的 blocks_auto_dual()。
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
    // 一卡一眼：不能已降級、第二張卡要有幀。分工比例高低不影響「可用」（畫面是對的，只是第二張卡幫得多或少）
    const bool dual_ok = !o.dual_layer || (!o.dual_degraded && o.eye1_streamed_ms >= lim.healthy_ms);
    // 幀正停著（載入中，還沒到 frames_stalled 的門檻）：先不記可用，等幀回來再說
    if (frames_ok && luma_ok && dual_ok && !frames_paused(o, lim)) {
      v.kind = verdict_e::healthy;
      v.check = "healthy";
      v.reason = "frames for " + std::to_string(o.streamed_ms / 1000) + " s" + (o.dual_layer ? " from both GPUs" : "");
    }
    return v;
  }

  // ── 一卡一眼第二張卡過熱與硬體熱節流（NVML）────────────────────────────
  //
  // §DUAL-RULES：只量測、寫 log，不改回一張卡、不記紀錄——散熱由主機自己處理（顯示卡有自己的降頻與斷電保護）。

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
    bool hot = false;  ///< 目前判為過熱
    bool start_logged = false;  ///< 這一場報過「開始」
    bool end_logged = false;  ///< 這一場報過「恢復」
  };

  struct overheat_obs_t {
    bool hot = false;  ///< 溫度或硬體降頻已經連續 dual_overheat_sustain_ms
    bool started = false;  ///< 這一場第一次變熱（只報一次）
    bool recovered = false;  ///< 這一場第一次恢復（只報一次）
    std::string detail;  ///< hot 時的說明
  };

  /// 評估第二張卡的溫度與節流狀態：溫度 >= trigger 連續 >= 10 s，或 HW thermal／HW slowdown 連續 >= 10 s，即算過熱
  inline overheat_obs_t judge_overheat(
    overheat_judge_t &j,
    const gpu_thermal_sample_t &s,
    const gpu_thermal_limits_t &tl,
    const limits_t &lim = {}
  ) {
    overheat_obs_t out;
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
      out.recovered = j.hot && !j.end_logged;
      j.end_logged = j.end_logged || out.recovered;
      j.hot = false;
      return out;
    }
    out.hot = true;
    out.started = !j.start_logged;
    j.start_logged = true;
    j.hot = true;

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

    if (temp_fired) {
      out.detail = "the second GPU overheated: temp=" + std::to_string(*s.temp_c) + " C >= trigger " + std::to_string(trigger) + " C for " +
                 std::to_string(temp_dur_ms / 1000) + " s";
      if (hw_throttled) {
        out.detail += " (throttle=" + throttle_desc(hw_bits) + ")";
      }
    } else {
      out.detail = "the second GPU hit " + throttle_desc(hw_bits) + " for " + std::to_string(thr_dur_ms / 1000) + " s";
      if (s.temp_c) {
        out.detail += " (temp=" + std::to_string(*s.temp_c) + " C, trigger=" + std::to_string(trigger) + " C)";
      }
    }
    return out;
  }

  // ── 一卡一眼有沒有真的分眼（layer 的 SplitStats）────────────────────────
  //
  // §DUAL-RULES（2026-12-17）：兩種模式都只寫 log——畫面是對的，只是第二張卡沒幫上忙，要不要繼續用由使用者決定
  //（頭盔的狀態面板會顯示分工比例）。判定「可用」也不看它。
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
  };

  enum class split_verdict_e : uint8_t {
    ignored,  ///< 暖機中、或這個視窗 draw 太少
    splitting,
    suspect,  ///< 沒分眼，但還不夠久
    not_splitting,  ///< 判定：兩張卡重複畫（只記 log）
  };

  /// §VR-COMPAT（2026-12-16）：有效分眼比例＝「分到單眼的 draw」與「因逐眼路由只送一張卡的 draw」取大的。
  /// 兩眼並排（SBS）的遊戲照 viewport 分眼，layer 的 split 分子不含這種 draw：12-16 GRIP（UE4 並排）實際 one-GPU=73.9%、
  /// A=1213 B=1226 both=859，卻以 split=0% 記進 outcome。判斷（judge_split）本來就是兩者任一過門檻，等價於看這個值。
  inline uint32_t effective_split_permille(uint32_t split_permille, uint32_t one_gpu_permille) {
    return std::min<uint32_t>(std::max(split_permille, one_gpu_permille), 1000u);
  }

  inline split_verdict_e judge_split(split_judge_t &j, const split_sample_t &s, const limits_t &lim = {}) {
    if (s.since_active_ms < lim.split_warmup_ms || s.draws_per_frame < lim.split_min_draws) {
      return split_verdict_e::ignored;
    }
    if (effective_split_permille(s.split_permille, s.one_gpu_permille) >= lim.split_min_permille) {
      j.bad_since_ms = -1;
      j.bad_last_ms = -1;
      return split_verdict_e::splitting;
    }
    if (j.bad_since_ms < 0) {
      j.bad_since_ms = s.since_active_ms;
    }
    j.bad_last_ms = s.since_active_ms;
    return j.bad_last_ms - j.bad_since_ms >= lim.split_sustain_ms ? split_verdict_e::not_splitting : split_verdict_e::suspect;
  }

  struct luma_sample_t {
    int mean = -1;
    int max = -1;
  };

  /// 一張幀是否全黑：只有最大取樣亮度也低於極小門檻才算黑（limited range 黑=16 採 <= 32；full range 黑=0 採 <= 16）
  inline bool luma_dark(int max_y, bool full_range = false, const limits_t &lim = {}) {
    return max_y <= (full_range ? lim.dark_luma_full : lim.dark_luma_limited);
  }

  /// 亮度取樣的第 i 列（共 rows 列、等距）。seq＝第幾次取樣：每次整組往下移黃金比例的距離，十幾次就沒有大空隙。
  /// 固定同樣幾列時，2160 高的畫面每 270 列才看一列，只有兩支手把的黑場景可以 120 秒都沒看到亮點而被判成全黑（12-16 Tilt Brush）。
  inline int luma_row(int i, int rows, int height, uint32_t seq) {
    if (rows <= 0 || height <= 0) {
      return 0;
    }
    const int64_t band = std::max<int64_t>(1, height / rows);
    const int64_t shift = static_cast<int64_t>(static_cast<double>(seq % 4096u) * 0.6180339887 * static_cast<double>(band)) % band;
    const int64_t base = static_cast<int64_t>(i) * height / rows;
    return static_cast<int>(std::clamp<int64_t>(base + (band / 2 + shift) % band, 0, height - 1));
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
    int ignored_other_process = 0;  ///< §VR-OC-APPTYPE：別的行程（Steam 背景行程）的中止，不算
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

  /// §VR-OC-APPTYPE（12-18）：OpenComposite 的 log 是所有載入它的行程共用的。Steam 自己的背景行程（watchdog＝apptype 6 等）
  /// 也會用 VR_Init 叫它，被回「Cannot init VR: unsupported apptype N」並在前一行記「OpenComposite Error」——那不是遊戲。
  /// 遊戲一定是 Scene（1）或 Overlay（2）；其他 apptype 的這種中止不算這一場失敗（host 實測 Dance Dash 因此被判 code 26）。
  inline bool other_process_apptype(std::string_view line) {
    const size_t at = line.find("unsupported apptype ");
    if (at == std::string_view::npos) {
      return false;
    }
    size_t i = at + 20;
    int n = 0;
    bool digit = false;
    while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])) && n < 1000) {
      n = n * 10 + (line[i] - '0');
      digit = true;
      ++i;
    }
    return digit && n != 1 && n != 2;
  }

  /// 讀轉換層的 log（xrizer 或 OpenComposite，認得的字見檔頭）。text 是這一次啟動寫的內容（檔案的修改時間由呼叫端核對）
  inline shim_report_t parse_shim_log(std::string_view text) {
    shim_report_t r;
    size_t pos = 0;
    std::string before;  // 上一行有內容的：只寫 "Abort!" 時，原因在它前面
    bool fatal_from_oc_error = false;  // 上一行才把 fatal 設起來，而且是 "OpenComposite Error" 或 "Abort!"（原因在下一行）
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
      if (fatal_from_oc_error) {
        if (other_process_apptype(line)) {  // §VR-OC-APPTYPE：是 Steam 的背景行程，不是遊戲
          r.fatal = false;
          r.fatal_line.clear();
          r.ignored_other_process++;
        } else if (!line.empty()) {
          // "OpenComposite Error" 只是標題，真正原因在下一行：一起記，紀錄才看得出是什麼（也用來分辨舊判斷留下的紀錄，見 vr_compat.h shim_reason_legacy）
          r.fatal_line += " | " + detail::printable(line, 200);
        }
      }
      fatal_from_oc_error = false;
      if (fatal && !r.fatal) {
        r.fatal = true;
        r.fatal_line = detail::printable(line, 200);
        // "Abort!" 也只是標題：OpenComposite 先記這一行，下一行才是失敗的呼叫與錯誤碼
        fatal_from_oc_error = line.find("OpenComposite Error") != std::string_view::npos || line.find("Abort!") != std::string_view::npos;
        if (!before.empty() && line.find("Abort!") != std::string_view::npos) {
          r.fatal_line += " (after: " + before + ")";
        }
      }
      if (line.find_first_not_of(" \t\r") != std::string_view::npos) {
        before = detail::printable(line, 200);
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

  // ── DXVK 的 log（§VR-DXVK，Windows 的 runtime 路徑）─────────────────────
  //
  // 原生 Windows 上 DXVK 開不了同一個行程裡另一個 D3D11 裝置的共用貼圖（Unity 的影片、Tomb Raider）：DXVK 自己會在
  // <exe>_d3d11.log 寫出來，但畫面照樣出、只是影片那塊是空的，其他檢查都看不到（12-16～17 host 的 layer log 與 CarX 的 d3d11.log）。
  // 拿掉 layer 單卡重開救不了（遊戲旁放的是同一份 DXVK），所以這項跟 shim 一樣記在 runtime、下一場走 SteamVR。

  inline constexpr std::string_view kCheckD3d11Share = "d3d11_share";

  struct dxvk_share_counts_t {
    uint32_t open_failed = 0;  ///< 「D3D11Device::OpenSharedResourceGeneric:」：開別人分享的貼圖失敗（KMT 與 NT 最後都落在這一行）
    uint32_t export_failed = 0;  ///< 「D3D11: Failed to write shared resource info」：分享出去的貼圖寫不進描述
    uint32_t opened_ok = 0;  ///< 「D3D11: Opened shared texture in-process:」：補過的 DXVK 在行程內開成功（正面證據，只記數）
  };

  /// 數 DXVK log 新增的內容。只數完整的行（斷在行中的尾巴不數），回傳用掉的位元組數：呼叫端把剩下的接到下一次讀到的前面
  inline size_t parse_dxvk_share_log(std::string_view text, dxvk_share_counts_t &c) {
    size_t pos = 0;
    while (pos < text.size()) {
      const size_t nl = text.find('\n', pos);
      if (nl == std::string_view::npos) {
        break;
      }
      const std::string_view line = text.substr(pos, nl - pos);
      pos = nl + 1;
      if (line.find("D3D11Device::OpenSharedResourceGeneric:") != std::string_view::npos) {
        ++c.open_failed;
      } else if (line.find("D3D11: Failed to write shared resource info") != std::string_view::npos) {
        ++c.export_failed;
      } else if (line.find("D3D11: Opened shared texture in-process:") != std::string_view::npos) {
        ++c.opened_ok;
      }
    }
    return pos;
  }

  /// 同一個行程裡分享出去的寫不進描述、開別人的也開不了，兩種都有才算。只有開不了的可能是別的程式給的 handle，只記 log
  inline bool d3d11_share_failed(const dxvk_share_counts_t &c) {
    return c.open_failed > 0 && c.export_failed > 0;
  }

  enum class share_action_e : uint8_t {
    none,
    end_now,  ///< 「自動」、還沒記成可用：記在 runtime、結束這一次、送 COMPAT_NEXT_MODE（下一場走 SteamVR）
    record_only,  ///< 「自動」、已經記成可用（玩了一陣子才出現）：只記紀錄，這一場照走，下一場再換
    warn_only,  ///< 「啟用」：使用者選了一律用兩張卡，畫面只是少了影片——不退、不記，只提示頭盔
  };

  /// d3d11_share 成立時怎麼處理（純函式）。client_on＝client 的雙顯卡設定是「啟用」；recorded_ok＝這一場已經記成可用
  inline share_action_e d3d11_share_action(bool failed, bool client_on, bool recorded_ok) {
    if (!failed) {
      return share_action_e::none;
    }
    if (client_on) {
      return share_action_e::warn_only;
    }
    return recorded_ok ? share_action_e::record_only : share_action_e::end_now;
  }

  /// 失敗原因（紀錄與網頁用；只有次數，不抄 log 內容）
  inline std::string d3d11_share_reason(const dxvk_share_counts_t &c) {
    return "DXVK could not share textures between the game's D3D11 devices (export failed " + std::to_string(c.export_failed) + ", open failed " +
           std::to_string(c.open_failed) + "): videos in the game would be blank";
  }

  /// 遊戲在接上 runtime 之前就自己結束時，把這個訊號併進原因（Tomb Raider：開不了共用貼圖就自己結束）
  inline std::string with_d3d11_share_hint(std::string why, const dxvk_share_counts_t &c) {
    if (d3d11_share_failed(c)) {
      why += " (DXVK could not open a texture shared by another D3D11 device: export failed " + std::to_string(c.export_failed) + ", open failed " +
             std::to_string(c.open_failed) + ")";
    }
    return why;
  }

  /// 隨附 DXVK 的識別：vr\dxvk\SOURCE.txt 第一行的第二個字（「DXVK 3.1.1-viple1 - Direct3D 11 over Vulkan」→「3.1.1-viple1」）。
  /// 只收版本號會用到的字元、最長 32；讀不出來回空（＝不知道，紀錄照舊）
  inline std::string dxvk_id_from_source(std::string_view text) {
    std::string_view line = text.substr(0, text.find('\n'));
    if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF && static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
      line.remove_prefix(3);  // UTF-8 BOM
    }
    const auto ws = [](char ch) {
      return ch == ' ' || ch == '\t' || ch == '\r';
    };
    size_t i = 0;
    while (i < line.size() && ws(line[i])) {
      ++i;
    }
    while (i < line.size() && !ws(line[i])) {
      ++i;  // 第一個字（DXVK）
    }
    while (i < line.size() && ws(line[i])) {
      ++i;
    }
    std::string id;
    while (i < line.size() && !ws(line[i])) {
      const char ch = line[i++];
      if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '-' || ch == '_' || ch == '+') || id.size() >= 32) {
        return {};
      }
      id.push_back(ch);
    }
    return id;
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
