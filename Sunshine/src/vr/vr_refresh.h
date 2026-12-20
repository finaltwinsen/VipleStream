/**
 * @file src/vr/vr_refresh.h
 * @brief VipleStream 2.0 §VR-RATE-HZ（2026-12-05）：VR 場次中途換「更新率」的 host 端純邏輯（header-only，單元測試直接用）。
 *
 * 頭盔把面板的更新率降一階（144 → 120 → 90 → 72 Hz）之後送 C2S_HZ 要求 host 跟上：SteamVR driver 把回報的顯示頻率
 * （Prop_DisplayFrequency_Float）與虛擬 vsync 的週期換成同一個值，遊戲跟著以新的頻率算圖，串流幀率＝面板更新率，
 * 每個顯示格一張新影像、內容的時間間隔等距。
 *
 * 為什麼不是「遊戲照 144 Hz 算圖、編碼端挑張數」：144 → 90 是每 8 張挑 5 張，內容的時間間隔在 6.9 與 13.9 ms 之間
 * 交替、卻以等距的 11.1 ms 顯示，移動中的東西（桌球的球、手上的球拍）每一格的位置誤差來回 ±3.5 ms 的位移，看起來
 * 就是抖動（使用者 12-05 抱怨半速的正是這個）；頭的轉動頭盔會重投影補掉，場景裡的東西補不掉。只有剛好一半（144 → 72）
 * 才等距，那就是原本的半速。真的讓遊戲以 90 Hz 算圖還省 host 的 GPU，每一張也都對準顯示時刻。
 *
 * 這裡放的：
 *   judge()             要不要接受（範圍、不高於 /launch 協商值、driver 支援、是 PCVR）
 *   tracker_t           要求 → 送 driver → driver 回報已套用／逾時 的狀態；live_hz_x10() 任何執行緒都可以讀
 *   enc_setting_kbps()  編碼器的碼率設定值怎麼換算（編碼器建立時的幀率不變，實際幀率變了）
 *   status_qp_x10()     給 client 的畫質訊號（編碼器平均 QP）
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>

namespace vr::refresh {

  constexpr int k_min_hz_x10 = 600;  ///< 低於這個值不接受（面板最低是 72 Hz，留一點空間給量測值）
  constexpr int64_t k_driver_timeout_ms = 1500;  ///< driver 沒有在這段時間內回報已套用＝失敗，要求 driver 回到原本的值
  constexpr int64_t k_status_interval_ms = 1000;  ///< 每秒一則 S2C_HZ 狀態
  constexpr int k_min_stream_fps = 45;  ///< 分頻之後的串流幀率下限（stream.cpp 的 C2S_RATE 用同一個值）

  enum class verdict_e {
    apply,  ///< 送給 driver
    already,  ///< 已經是這個值（或查詢）：直接回 APPLIED
    refuse_range,  ///< 低於 k_min_hz_x10
    refuse_above_session,  ///< 高於 /launch 協商的更新率（編碼器的 level、ring 的節拍都是照它建的）
    refuse_not_pcvr,
    refuse_no_driver,  ///< driver 沒連線或不支援 STATE SET_REFRESH
    refuse_busy,  ///< 上一筆還在等 driver
    refuse_stream_fps,  ///< 半速中：新的更新率 ÷ 分頻低於串流幀率的下限（和 C2S_RATE 的下限同一個值）
  };

  inline const char *verdict_name(verdict_e v) {
    switch (v) {
      case verdict_e::apply:
        return "apply";
      case verdict_e::already:
        return "already";
      case verdict_e::refuse_range:
        return "refused: below the minimum";
      case verdict_e::refuse_above_session:
        return "refused: above the negotiated rate";
      case verdict_e::refuse_not_pcvr:
        return "refused: not a PCVR session";
      case verdict_e::refuse_no_driver:
        return "refused: the SteamVR driver or the game's OpenXR runtime cannot change the refresh rate";
      case verdict_e::refuse_busy:
        return "refused: previous change still pending";
      case verdict_e::refuse_stream_fps:
        return "refused: stream frame rate would fall below the minimum at the current divider";
    }
    return "?";
  }

  struct ctx_t {
    bool pcvr = false;
    /// SteamVR 路徑：bridge 連線中，而且 HELLO 帶 VRIPC_DCAP_SET_REFRESH。我們自己 runtime 的路徑（§VR-RT-PACE）：這一場
    /// 接上過認得指令的 runtime
    bool driver_capable = false;
    bool dual_steamvr = false;  ///< 開發用的 SteamVR 雙影像（一張卡編兩次）：兩條節拍都沒有跟著換的路徑，一律不支援
    int session_hz_x10 = 0;  ///< /launch 協商的更新率 ×10
    int live_hz_x10 = 0;  ///< 現在的值 ×10
    bool pending = false;
    int div = 1;  ///< 現在的分頻（C2S_RATE）；換過之後的串流幀率＝更新率 ÷ 分頻
  };

  /**
   * @brief §VR-RT-PACE：runtime 的場次換過更新率之後，同一場裡遊戲重新開啟（§VR-COMPAT 換一種開法）時指令是從頭開始的，要再要求一次。
   *        requested_mhz＝現在寫在共享區的要求。只看「寫了什麼」，不看 runtime 回報了沒：遊戲卡在讀取時還沒回報，重寫沒有意義。
   */
  constexpr int64_t k_resend_ms = 2000;
  inline bool should_resend(bool changed, bool pending, uint32_t requested_mhz, int live_hz_x10, int64_t since_last_ms) {
    return changed && !pending && requested_mhz != (uint32_t) live_hz_x10 * 100u && since_last_ms >= k_resend_ms;
  }

  /**
   * @brief §VR-RT-PACE：交給 tracker_t::poll() 的「已套用的更新率」。SteamVR 的 driver 一直在跑，沒有回報就是沒套用；我們的 runtime
   *        只在遊戲呼叫 xrWaitFrame 時才回報，遊戲讀取畫面時會卡好幾秒。attached＝這一場接上過認得指令的 runtime：指令留在共享區、
   *        下一次 xrWaitFrame 一定照做，所以等過 k_runtime_stall_ms 就當作已套用（那段時間本來就沒有新畫面），不要逾時拒絕——
   *        頭盔被拒絕一次，這一場就不再換。
   */
  constexpr int64_t k_runtime_stall_ms = 1000;  ///< 要小於 k_driver_timeout_ms
  inline uint32_t confirmed_mhz(uint32_t live_mhz, uint32_t pending_mhz, int64_t pending_ms, bool attached) {
    return attached && pending_ms >= k_runtime_stall_ms ? pending_mhz : live_mhz;
  }

  /// 兩個更新率算不算同一個（量到的值帶小數：119.9 與 120）
  inline bool same_hz(int a_x10, int b_x10) {
    const int d = a_x10 > b_x10 ? a_x10 - b_x10 : b_x10 - a_x10;
    return a_x10 > 0 && b_x10 > 0 && d * 100 <= 3 * std::max(a_x10, b_x10);
  }

  /// 這一場能不能中途換（S2C_HZ 的 CAPABLE 旗標）
  inline bool capable(const ctx_t &c) {
    return c.pcvr && c.driver_capable && !c.dual_steamvr && c.session_hz_x10 >= k_min_hz_x10;
  }

  inline verdict_e judge(int req_hz_x10, bool query, const ctx_t &c) {
    if (query) {
      return verdict_e::already;
    }
    if (!c.pcvr) {
      return verdict_e::refuse_not_pcvr;
    }
    if (req_hz_x10 < k_min_hz_x10) {
      return verdict_e::refuse_range;
    }
    if (req_hz_x10 > c.session_hz_x10 && !same_hz(req_hz_x10, c.session_hz_x10)) {
      return verdict_e::refuse_above_session;
    }
    if (c.pending) {
      return verdict_e::refuse_busy;
    }
    if (same_hz(req_hz_x10, c.live_hz_x10)) {
      return verdict_e::already;
    }
    if (!c.driver_capable || c.dual_steamvr) {
      return verdict_e::refuse_no_driver;
    }
    if (c.div > 1 && (req_hz_x10 + 5) / 10 / c.div < k_min_stream_fps) {
      return verdict_e::refuse_stream_fps;  // 144 Hz 半速時要求 72 Hz＝36 fps
    }
    return verdict_e::apply;
  }

  /// 要求的更新率換成交給 driver 的 mHz。和協商值幾乎相同時用協商值（量到的 143.9 → 144000），其餘四捨五入到整數 Hz
  /// （面板的標準值都是整數；driver 的虛擬 vsync 之後由 pacing 追頭盔實際的週期）
  inline uint32_t driver_mhz(int req_hz_x10, int session_hz_x10) {
    if (same_hz(req_hz_x10, session_hz_x10)) {
      return (uint32_t) session_hz_x10 * 100u;
    }
    return (uint32_t) ((req_hz_x10 + 5) / 10) * 1000u;
  }

  inline int64_t period_ns(int hz_x10) {
    return hz_x10 > 0 ? 10'000'000'000LL / hz_x10 : 0;
  }

  /**
   * @brief 編碼器的碼率設定值。編碼器的碼率控制照「建立時的幀率」分配每一張的位元；實際每秒只編 live_hz ÷ div 張，
   *        所以設定值＝目標 × 建立時的幀率 × div ÷ 現在的更新率，實際送出的才等於目標。上限是 session 建立時的碼率
   *        （編碼器的 level 是照它選的）。live＝建立時的值、div＝1 時原樣回傳（和 §VR-RATE-ENC 原本的式子相同）。
   */
  inline int enc_setting_kbps(int target_kbps, int session_kbps, int session_hz_x10, int live_hz_x10, int div) {
    div = std::max(1, div);
    if (target_kbps <= 0) {
      return target_kbps;
    }
    if (session_hz_x10 <= 0 || live_hz_x10 <= 0 || same_hz(session_hz_x10, live_hz_x10)) {
      return div > 1 ? std::min(target_kbps * div, std::max(session_kbps, target_kbps)) : target_kbps;
    }
    const int64_t scaled = (int64_t) target_kbps * div * session_hz_x10 / live_hz_x10;
    return (int) std::min<int64_t>(scaled, std::max(session_kbps, target_kbps));
  }

  /// abr_signals 的平均 QP（×100，-1＝不知道）→ S2C_HZ 的 qpX10（0＝不知道）
  inline uint16_t status_qp_x10(int avg_qp_x100) {
    if (avg_qp_x100 <= 0) {
      return 0;
    }
    return (uint16_t) std::clamp(avg_qp_x100 / 10, 1, 1000);
  }

  /**
   * @brief 要求 → driver → 套用／逾時。live_hz_x10() 是 atomic，編碼與擷取執行緒讀它換算週期；其餘狀態由內部的鎖保護：
   *        C2S_HZ 的處理（ENet 的 control 執行緒，控制訊息改走 QUIC 時是 QUIC 的 IO 執行緒）與每輪的 poll／status_due
   *        （control 執行緒）不一定是同一條。session_hz_x10 只在 reset()（session 建立）寫。
   */
  class tracker_t {
  public:
    struct outcome_t {
      bool applied = false;  ///< false＝driver 逾時，呼叫端要叫 driver 回到 revert_mhz
      uint16_t seq = 0;
      int hz_x10 = 0;  ///< applied：新的值；逾時：維持的值
      uint32_t revert_mhz = 0;  ///< 逾時：要 driver 回到的值
      int64_t took_ms = 0;
    };

    /// session 開始：協商的更新率
    void reset(int session_hz_x10) {
      std::lock_guard lk {mtx_};
      session_hz_x10_ = session_hz_x10;
      live_hz_x10_.store(session_hz_x10, std::memory_order_relaxed);
      pending_ = false;
      client_seen_ = false;
      changes_ = 0;
    }

    int session_hz_x10() const {
      return session_hz_x10_;
    }
    int live_hz_x10() const {
      return live_hz_x10_.load(std::memory_order_relaxed);
    }
    /// 現在的更新率（整數 Hz，四捨五入）；給還在用整數幀率的地方
    int live_hz() const {
      return (live_hz_x10() + 5) / 10;
    }
    bool changed() const {
      return !same_hz(live_hz_x10(), session_hz_x10_);
    }
    bool pending() const {
      std::lock_guard lk {mtx_};
      return pending_;
    }
    uint32_t pending_mhz() const {
      std::lock_guard lk {mtx_};
      return pending_ ? pending_mhz_ : 0u;
    }
    /// 這一筆要求等多久了（ms）；沒有在等是 0
    int64_t pending_ms(int64_t now_ms) const {
      std::lock_guard lk {mtx_};
      return pending_ ? now_ms - pending_since_ms_ : 0;
    }
    uint32_t changes() const {
      std::lock_guard lk {mtx_};
      return changes_;
    }

    /// client 送過 C2S_HZ（新版 client）：之後才送每秒的狀態
    void note_client() {
      std::lock_guard lk {mtx_};
      client_seen_ = true;
    }
    bool client_seen() const {
      std::lock_guard lk {mtx_};
      return client_seen_;
    }

    /// judge() 回 apply 之後呼叫：記下這一筆，回傳要送給 driver 的 mHz
    uint32_t begin(int req_hz_x10, uint16_t seq, int64_t now_ms) {
      std::lock_guard lk {mtx_};
      pending_ = true;
      pending_seq_ = seq;
      pending_mhz_ = driver_mhz(req_hz_x10, session_hz_x10_);
      pending_since_ms_ = now_ms;
      return pending_mhz_;
    }

    /// 每輪呼叫。driver_live_mhz＝driver 最近回報已套用的值（0＝這條連線還沒回報過）
    std::optional<outcome_t> poll(uint32_t driver_live_mhz, int64_t now_ms) {
      std::lock_guard lk {mtx_};
      if (!pending_) {
        return std::nullopt;
      }
      outcome_t o;
      o.seq = pending_seq_;
      o.took_ms = now_ms - pending_since_ms_;
      if (driver_live_mhz == pending_mhz_) {
        pending_ = false;
        live_hz_x10_.store((int) (pending_mhz_ / 100u), std::memory_order_relaxed);
        ++changes_;
        o.applied = true;
        o.hz_x10 = live_hz_x10();
        return o;
      }
      if (o.took_ms >= k_driver_timeout_ms) {
        pending_ = false;
        o.applied = false;
        o.hz_x10 = live_hz_x10();
        o.revert_mhz = (uint32_t) live_hz_x10() * 100u;
        return o;
      }
      return std::nullopt;
    }

    /// 每秒的狀態該不該送
    bool status_due(int64_t now_ms) {
      std::lock_guard lk {mtx_};
      if (!client_seen_ || now_ms - last_status_ms_ < k_status_interval_ms) {
        return false;
      }
      last_status_ms_ = now_ms;
      return true;
    }

  private:
    mutable std::mutex mtx_;
    int session_hz_x10_ = 0;
    std::atomic<int> live_hz_x10_ {0};
    bool pending_ = false;
    bool client_seen_ = false;
    uint16_t pending_seq_ = 0;
    uint32_t pending_mhz_ = 0;
    int64_t pending_since_ms_ = 0;
    int64_t last_status_ms_ = 0;
    uint32_t changes_ = 0;
  };

}  // namespace vr::refresh
