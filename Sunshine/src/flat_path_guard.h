/**
 * @file src/flat_path_guard.h
 * @brief §CTRL-FLAT-GRACE／§ABR-RTT-GUARD：沒有多連線的 2D 場次（單一路徑）的兩個判斷。
 *
 * 背景（2.0.450 實測）：host 出口阻塞 5～7 秒時，控制連線（ENet）被出口佇列裡遲到的 ACK 撐著，
 * 平滑 RTT 膨脹到 17～30 秒，ABR 把它當成深度壅塞、碼率一路壓到地板；阻塞解除後 ENet 的 RTT
 * 還要很久才降回來，碼率約 88 秒才回升。多連線場次有三個對應機制：
 *   §CTRL-PING-GRACE  client 的 PING 還在進來時保留場次，等控制連線重連
 *   §RTT-LINK-MIN     復原判斷改看連線 PONG 的 RTT，不信任被舊 ACK 拖住的 ENet RTT
 *   §CTRL-HOST-GONE   host 在 PONG 告訴 client「我這端的控制連線已經不在」，client 主動重連
 * 單一路徑沒有連線 PONG，也沒有 PING 以外的訊號，所以這裡補兩個替代：
 *   1. client 的影像 UDP PING（每 500 ms 一個，只走上行）不受 host 出口阻塞影響。控制連線斷掉或
 *      ping 逾時時，它還在進來＝client 還活著、只是出口被掐住：保留場次等控制連線重連，最多
 *      k_ctrl_grace（真的斷線時 ENet 自己的 10 秒逾時就會走到這裡，PING 早就停了）。PING 一停就
 *      照原規則收尾。
 *   2. 路徑剛出問題（影像送出卡住，或單一路徑的大量丟包回報）之後、或樣本本身大到不可能是現在的量測
 *      （≥5 秒）時，ENet 的 RTT 樣本可能只是出口佇列裡遲到的舊 ACK，不是現在的壅塞。這種樣本不交給
 *      ABR 的延遲判斷，而且只要樣本還是膨脹的就繼續擋（ENet 的平滑值可能拖幾十秒），避免回升後又被砍回去；
 *      零丟包回升會在阻塞解除、送出恢復後照常開始（§ABR-LOCAL 的 3 秒記憶再加上 5 輪零丟包）。
 *
 * 純邏輯：沒有 I/O、沒有 log，時間由呼叫端傳入。單元測試 tests/unit/test_flat_path_guard.cpp。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace flat_path {

  using steady = std::chrono::steady_clock;

  // ── 控制連線斷掉的寬限（§CTRL-FLAT-GRACE）────────────────────────────────
  /// 從控制連線第一次不通算起最多保留這麼久。client 的 ENet 逾時是 10 秒，重連的第一次嘗試
  /// （5 秒一次、失敗退避 1→2→4 秒）在這段時間內至少會跑完一輪；真的斷線就照常結束。
  constexpr std::chrono::milliseconds k_ctrl_grace {10000};
  /// 靠 PING 延後時每次延多久：PING 一停就要在 1～2 秒內收尾，不要多佔用場次
  constexpr std::chrono::milliseconds k_ctrl_step {1000};
  /// 「client 的 PING 還在進來」的判定窗。client 每 500 ms 送一個（影像與音訊各一），留一個的餘量
  constexpr std::chrono::milliseconds k_ping_recent {1500};

  enum class ctrl_keep_e {
    stop,  ///< 不保留（照原本的行為結束場次）
    keep  ///< PING 還在進來：保留，總長最多 k_ctrl_grace
  };

  /**
   * @brief 單一路徑控制連線斷掉／ping 逾時時要不要保留場次。控制執行緒用；不是執行緒安全的。
   * 第一次呼叫時 PING 沒進來就直接 stop（沒有開始過寬限）；已經開始之後 PING 停了也 stop。
   * 控制連線收到任何東西（client 重連成功或 ENet 恢復）時呼叫 reset()。
   */
  class ctrl_grace_t {
  public:
    ctrl_keep_e step(bool pings_arriving, steady::time_point now) {
      if (!started_) {
        if (!pings_arriving) {
          return ctrl_keep_e::stop;
        }
        started_ = true;
        since_ = now;
        return ctrl_keep_e::keep;
      }
      if (!pings_arriving) {
        return ctrl_keep_e::stop;
      }
      // 時間倒退：當成剛開始，不會因此提早結束
      if (now > since_ && now - since_ >= k_ctrl_grace) {
        return ctrl_keep_e::stop;
      }
      return ctrl_keep_e::keep;
    }

    void reset() {
      started_ = false;
    }

    bool started() const {
      return started_;
    }

    /// 這一段靠 PING 撐了多久（started() 為 false 時是 0）
    long long elapsed_ms(steady::time_point now) const {
      return started_ && now > since_ ? std::chrono::duration_cast<std::chrono::milliseconds>(now - since_).count() : 0;
    }

  private:
    bool started_ = false;
    steady::time_point since_ {};
  };

  // ── client 影像 UDP PING 的存活時刻 ──────────────────────────────────────
  /// steady 毫秒，0 保留給「這一場還沒收過」。接收執行緒寫、控制執行緒讀（atomic）。
  inline int64_t stamp_ms(steady::time_point now) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  }

  /// last_ms 是 stamp_ms 記下的值；時間倒退（不該發生）時不當成還在進來
  inline bool ping_recent(int64_t last_ms, steady::time_point now, std::chrono::milliseconds window) {
    if (last_ms <= 0) {
      return false;
    }
    const int64_t now_ms = stamp_ms(now);
    return now_ms >= last_ms && now_ms - last_ms <= window.count();
  }

  // ── ABR 的 RTT 樣本防護（§ABR-RTT-GUARD）───────────────────────────────
  /// 路徑剛出問題（本機送出卡住或大量丟包）之後這麼久內，ENet 的平滑 RTT 可能還在消化遲到的 ACK；
  /// 這段時間內看到的膨脹樣本可以啟動防護
  constexpr std::chrono::milliseconds k_rtt_guard_hold {10000};
  /// 防護啟動後最長維持這麼久（ENet 的平滑 RTT 可能要幾十秒才回到基線；超過就不再擋，避免永久看不到延遲）
  constexpr std::chrono::milliseconds k_rtt_guard_max {60000};
  /// 只有膨脹到這個程度才當成遲到的舊 ACK：4 倍基線且多 200 ms（和 abr_cong 的 severe 同一個量級）。
  /// 正常抖動不會同時滿足兩個條件；真的壅塞時丟包回報仍會降碼，不靠這個樣本。
  constexpr uint32_t k_late_ack_mult = 4;
  constexpr uint32_t k_late_ack_excess_ms = 200;
  /// 不管有沒有偵測到路徑問題，ENet RTT 高於這個絕對值（5 秒）就不可能是現在該拿來降碼的訊號：
  /// 2.0.450 的遲到 ACK 樣本是 17～30 秒；一般 bufferbloat 的決策門檻在 1 秒以內（真的塞到 5 秒以上的另外用
  /// k_real_congestion_run 分辨）。這個值讓漏掉
  /// 送出卡住／丟包回報的場次也能啟動防護，不會一路停在地板。
  constexpr uint32_t k_late_ack_abs_ms = 5000;

  /// §ABR-RTT-GUARD-REAL（2026-12-28）：真的塞車和遲到的舊 ACK 看「怎麼漲上來的」分得出來。遲到的舊 ACK 是從正常值
  /// 一下子跳上去；塞車是 RTT 已經膨脹一段時間、而且一直有新的量測值。膨脹滿這麼久、期間至少換過這麼多次值，
  /// 就認定是真的塞車，不管之後漲到多高都不擋。4 Mbps 的瓶頸實測：204 ms 爬到 5.2 秒花了 11 秒，舊規則在 5 秒那一刻把樣本
  /// 全部丟掉，壅塞等級從 L3 歸零、碼率從 1.5 一路加到 10.8 Mbps，延遲漲到 12 秒。
  /// 要換過值：ENet 的平滑值沒有新 ACK 時會停著不動，停著不動的一筆不能證明什麼。
  constexpr std::chrono::milliseconds k_real_congestion_run {3000};
  constexpr int k_real_congestion_changes = 2;
  /// 防護啟動後這麼久內的最高值當成「舊 ACK 那一批」；之後還往上超過它一成且多 200 ms，就不是舊 ACK（那只會往下掉）
  constexpr std::chrono::milliseconds k_guard_peak_settle {3000};

  /// 路徑最近一次出問題（影像送出卡住，或 2D 單一路徑的大量丟包回報）是否還在 k_rtt_guard_hold 內
  inline bool trouble_recent(steady::time_point last_trouble, steady::time_point now) {
    return last_trouble != steady::time_point {} && now >= last_trouble && now - last_trouble <= k_rtt_guard_hold;
  }

  /// 單一路徑的丟包回報達到這麼多包才當成「路徑出問題」（不是零星掉包）。約 20 Mbps 的 8%、1.5 Mbps 的 0.5 秒
  constexpr int k_trouble_loss_packets = 100;

  /// rtt 是否膨脹到「遲到的舊 ACK」的樣子（4 倍基線且多 200 ms；基線 0 是合法的區網值）
  inline bool rtt_inflated(uint32_t rtt_ms, uint32_t baseline_ms) {
    const uint32_t denom = baseline_ms > 0 ? baseline_ms : 1;
    return (uint64_t) rtt_ms >= (uint64_t) denom * k_late_ack_mult && rtt_ms - baseline_ms >= k_late_ack_excess_ms;
  }

  /**
   * @brief ABR 的 RTT 樣本防護。路徑剛出問題時看到膨脹樣本、或樣本本身大到不可能是現在的量測（≥5 秒）
   * → 開始擋；之後只要樣本還是膨脹的就繼續擋（ENet 的平滑 RTT 會拖很久），回到正常或滿
   * k_rtt_guard_max 才放行。控制執行緒用；不是執行緒安全的。
   * 沒有新的 RTT 樣本時呼叫端不要呼叫 update()，狀態留著；控制連線重連（可以信任新 peer）時 reset()。
   */
  class rtt_guard_t {
  public:
    /// @return true＝這一輪的樣本要當成遲到的舊 ACK，不交給 ABR 的延遲判斷
    bool update(bool path_trouble_recent, uint32_t rtt_ms, uint32_t baseline_ms, steady::time_point now) {
      const bool inflated = rtt_inflated(rtt_ms, baseline_ms);
      note_run(inflated, rtt_ms, now);
      if (!active_) {
        if (!inflated || real_congestion(now) || (!path_trouble_recent && rtt_ms < k_late_ack_abs_ms)) {
          return false;
        }
        active_ = true;
        since_ = now;
        peak_ms_ = rtt_ms;
        return true;
      }
      // 時間倒退：從現在重新起算，仍照這一輪的樣本決定
      if (now < since_) {
        since_ = now;
        peak_ms_ = rtt_ms;
        return inflated;
      }
      if (!inflated || now - since_ >= k_rtt_guard_max) {
        active_ = false;
        return false;
      }
      // 路徑又出問題（再卡一次）會有新的一批舊 ACK：最高值重新記，不當成塞車
      if (path_trouble_recent || now - since_ < k_guard_peak_settle) {
        peak_ms_ = std::max(peak_ms_, rtt_ms);
      } else if (rtt_ms >= peak_ms_ + peak_ms_ / 10 && rtt_ms - peak_ms_ >= k_late_ack_excess_ms && real_congestion(now)) {
        active_ = false;
        return false;
      }
      return true;
    }

    void reset() {
      active_ = false;
      run_ = false;
      changes_ = 0;
    }

    bool active() const {
      return active_;
    }

  private:
    /// 連續膨脹從什麼時候開始、期間換過幾次值
    void note_run(bool inflated, uint32_t rtt_ms, steady::time_point now) {
      if (!inflated) {
        run_ = false;
        changes_ = 0;
        return;
      }
      if (!run_ || now < run_since_) {
        run_ = true;
        run_since_ = now;
        changes_ = 0;
      } else if (rtt_ms != run_last_ms_ && changes_ < k_real_congestion_changes) {
        ++changes_;
      }
      run_last_ms_ = rtt_ms;
    }

    bool real_congestion(steady::time_point now) const {
      return run_ && changes_ >= k_real_congestion_changes && now - run_since_ >= k_real_congestion_run;
    }

    bool active_ = false;
    steady::time_point since_ {};
    uint32_t peak_ms_ = 0;
    bool run_ = false;
    steady::time_point run_since_ {};
    uint32_t run_last_ms_ = 0;
    int changes_ = 0;
  };

}  // namespace flat_path
