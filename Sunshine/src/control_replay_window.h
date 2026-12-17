/**
 * @file src/control_replay_window.h
 * @brief §CTRL-REPLAY（R022）：client→host 加密控制訊息的防重放視窗。
 *
 * 純邏輯：不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log、沒有鎖，時間由呼叫端傳入。
 * 單元測試直接 include（tests/unit/test_control_replay_window.cpp）。host→client 那個方向的同一件事在
 * moonlight-common-c 的 ControlReplayWindow.h。
 *
 * 重現順序：控制串流走 ENet，外層沒有認證，只有內層 AES-GCM；GCM 的 IV 由封包裡的序號（seq）決定，同一段密文
 * 原封不動再送一次，tag 照樣驗得過。
 *   1. 攻擊者在路上錄下一則按鍵（或 IDR 要求、碼率要求）的密文；
 *   2. 換一個新的 ENet 序號把它再送到 host；
 *   3. 改之前 host 解密成功、再執行一次——錄到什麼就能在這一場裡重播什麼，次數不限。
 *
 * 做法（不改封包格式，舊 client 不必改）：client 的 seq 每則加 1、整場不歸零（ENet 重連、改走 QUIC 都接著數），
 * 所以一個 seq 只會合法出現一次。記住「解密成功過」的 seq：
 *   - 比目前最大值新的：收下，視窗往前移；
 *   - 落在視窗內、沒看過的：收下（亂序是正常的：不同 ENet channel、QUIC 的輸入 flow、重傳）；
 *   - 落在視窗內、看過的：重放，丟掉；
 *   - 比視窗還舊的：丟掉。
 * mark() 只能在解密（GCM 驗證）成功之後呼叫：沒有金鑰的人做不出驗得過的 seq，視窗不會被他推走。
 * check()／解密／mark() 必須在同一把鎖裡做完（ENet 控制執行緒與 QUIC IO 執行緒會同時進來）。
 *
 * 只能用在 SS_ENC_CONTROL_V2：那一種的 IV 帶完整的 32 位元 seq，改 seq 就解不開。舊式加密只有 seq 的低 8 位元進 IV，
 * 高位元沒有驗證，攻擊者可以把密文配上任意大的 seq：擋不住重放，反而會把視窗推走、害正常訊息全被當成過舊丟掉。
 */
#pragma once

#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace ctrl_replay {

  /**
   * 視窗大小（則數）。client 端那個方向是 4096，這個方向要大得多：相對滑鼠每 1 ms 送一次、每次兩份，光滑鼠就是每秒
   * 2000 則，加上手把、追蹤與筆可以到每秒三千則。同時間別的 channel 上一則可靠的「放開按鍵」掉了在重傳，最久要等到
   * client 的 ENet 逾時（10 秒）才放棄；4096 則只夠約 2 秒，重傳送到時會被當成過舊丟掉，那個鍵就一直按著。
   * 65536 則在每秒三千則時有 20 秒以上，每場只佔 8 KB。
   */
  constexpr std::uint32_t k_window = 65536;

  enum class verdict_e {
    fresh,  ///< 沒看過，可以解密
    replayed,  ///< 這個 seq 已經解密成功過
    stale  ///< 比視窗還舊，分不出看過沒有
  };

  inline const char *name(verdict_e v) {
    switch (v) {
      case verdict_e::fresh:
        return "fresh";
      case verdict_e::replayed:
        return "replayed";
      default:
        return "stale";
    }
  }

  /// 每場一份。不是執行緒安全的（呼叫端持 control.decryptMutex）
  class window_t {
  public:
    /// 這個 seq 能不能收。不改狀態
    [[nodiscard]] verdict_e check(std::uint32_t seq) const {
      if (!started_) {
        return verdict_e::fresh;
      }
      const std::uint32_t behind = newest_ - seq;  // 32 位元差值：跨過 2^32 迴繞也成立
      if (behind > 0x80000000u) {
        return verdict_e::fresh;  // 比目前最大的還新
      }
      if (behind >= k_window) {
        return verdict_e::stale;
      }
      return seen_[seq % k_window] ? verdict_e::replayed : verdict_e::fresh;
    }

    /// 記下這個 seq。只能在 check() 回 fresh、而且解密成功之後呼叫
    void mark(std::uint32_t seq) {
      if (!started_) {
        started_ = true;
        newest_ = seq;
        seen_.reset();
        seen_[seq % k_window] = true;
        return;
      }
      const std::uint32_t ahead = seq - newest_;
      if (ahead != 0 && ahead < 0x80000000u) {
        // 往前移：中間跳過的 seq 還沒收到，環上那幾格留著的是一整圈以前的紀錄，要清掉
        if (ahead >= k_window) {
          seen_.reset();
        } else {
          for (std::uint32_t s = newest_ + 1; s != seq; ++s) {
            seen_[s % k_window] = false;
          }
        }
        newest_ = seq;
      }
      seen_[seq % k_window] = true;
    }

    /// 收過的最大 seq（還沒收過任何一則時是 0）
    [[nodiscard]] std::uint32_t newest() const {
      return newest_;
    }

    [[nodiscard]] bool started() const {
      return started_;
    }

  private:
    bool started_ = false;
    std::uint32_t newest_ = 0;
    std::bitset<k_window> seen_;  ///< 以 seq % k_window 為索引的環
  };

  /// drop_log_t::note 的結果
  struct drop_report_t {
    bool log = false;  ///< 這次要印一行
    std::uint32_t count = 0;  ///< 上一行之後（含這次）丟了幾則
    std::uint64_t total = 0;  ///< 這一場總共丟了幾則
  };

  /// 丟棄的 log 限頻：第一次馬上印，之後至少隔 k_log_gap 一行（被人灌封包時不可以把 log 灌爆）
  class drop_log_t {
  public:
    static constexpr std::chrono::seconds k_log_gap {10};

    drop_report_t note(std::chrono::steady_clock::time_point now) {
      ++total_;
      if (pending_ < UINT32_MAX) {
        ++pending_;
      }
      drop_report_t out;
      // 時間倒退時直接印，不要被卡住
      if (logged_ && now >= last_ && now - last_ < k_log_gap) {
        return out;
      }
      out.log = true;
      out.count = pending_;
      out.total = total_;
      logged_ = true;
      last_ = now;
      pending_ = 0;
      return out;
    }

  private:
    bool logged_ = false;
    std::chrono::steady_clock::time_point last_ {};
    std::uint32_t pending_ = 0;
    std::uint64_t total_ = 0;
  };

}  // namespace ctrl_replay
