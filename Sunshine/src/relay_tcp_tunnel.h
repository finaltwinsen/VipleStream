/**
 * @file src/relay_tcp_tunnel.h
 * @brief §REVIEW-1224 P3-1／P3-3：中繼 RTSP 隧道迴圈「等多久」與「可不可以換成新的一條」的判斷（純邏輯，可獨立測試）。
 *
 * RTSP 交握每個請求各開一條 TCP（連線 → 送請求 → 收回應 → 伺服器關閉），全部走同一條隧道。原本迴圈一輪只讀一個中繼訊框，
 * 接著一定去讀本機連線、最多等 500 ms。client 先送「重新連線」再送請求內容，主機處理完前者就去等本機，內容還留在中繼那邊
 * 沒讀，所以第 2 個請求起每次都等滿 500 ms；沒事的那一輪另外睡 5 ms（Windows 實際約 15 ms），這段期間從同一條 WebSocket
 * 進來的隧道封包（輸入、ACK）每秒只處理得了約 64 個。
 *
 * 現在：只有「請求已經送進本機、還沒看到它關閉」（awaiting）時才等本機連線，其他時候只看一眼。
 *
 * 訊框順序（C＝client 經中繼送來、R＝本機 RTSP 伺服器；→ 後面是狀態）：
 *   開隧道                         C open              → 連上本機、awaiting=false；等 C 的請求，不等 R
 *   第 1 個請求                    C data              → awaiting=true，馬上等 R
 *   請求分好幾段                   C data, C data …    → 維持 awaiting；第一段之後 R 沒回應就回去讀下一段
 *   回應                           R data …, R 關閉    → 轉送、回 tcp_tunnel_closed、本機連線關掉、awaiting=false
 *   下一個請求                     C reconnect, C data → 重新連線（awaiting=false，所以不等 R、馬上讀到 data）→ awaiting=true
 *   請求還沒回完就重新連線         C reconnect         → 舊的本機連線關掉，沒回完的不要了（client 那邊已經放棄）
 *   沒先重新連線就送內容           C data              → 自動重連再送（原本就有的保險）
 *   R 沒收到請求就先關             R 關閉              → 回 tcp_tunnel_closed，等 C 的下一步
 *   R 用錯誤關閉（RST）            R 錯誤              → 同關閉。原本當成「還沒有資料」，client 要等自己逾時
 *   別的隧道的 data／reconnect     C data（id 不同）   → 忽略，不算這一條有活動
 *   夾雜其他訊息與隧道封包         C 二進位、ping …    → 照常分派；這一輪不等 R，後面排著的訊框才不會被本機連線擋住
 *   交握結束                       （沒有訊框）        → client 不會通知；30 秒沒動靜就結束
 *   又一場開場                     C open（另一條）    → replaceable() 成立就換成新的，不成立才回絕
 */
#pragma once

#include <chrono>

namespace relay_tunnel {

  using clock = std::chrono::steady_clock;

  /// 沒有任何動靜就結束隧道
  constexpr std::chrono::seconds k_idle_timeout {30};
  /// 本機連線已經關掉、又過了這麼久沒有新的請求＝交握做完了，可以讓給新的一條。交握途中兩個請求之間也會有「關掉」的空檔，
  /// 約一個往返，兩秒夠分辨；同時有別台在開場時，不會把做到一半的交握換掉
  constexpr std::chrono::seconds k_replace_after_closed {2};
  /// 連上本機但一直沒送請求（開到一半就放棄的 client）：正常 1 秒內就會送
  constexpr std::chrono::seconds k_replace_after_unused {5};

  constexpr int k_ws_wait_ms = 100;  ///< 平常等中繼訊框
  constexpr int k_ws_wait_awaiting_ms = 10;  ///< 等回應期間：讀完一眼就回去看本機
  constexpr int k_local_wait_ms = 20;  ///< 等本機連線的回應（或關閉）
  constexpr int k_local_reads_per_round = 16;  ///< 一輪最多從本機讀幾次；中繼那邊一輪只讀一個訊框，兩邊都不會餓死

  /// 這一輪從中繼讀到什麼
  enum class got_e {
    none,  ///< 逾時，沒有訊框
    request,  ///< 這一條隧道的請求內容，已經送進本機
    other  ///< 其他訊息或隧道封包，後面可能還排著很多
  };

  class state_t {
  public:
    explicit state_t(clock::time_point now):
        last_activity_ {now} {
    }

    /// 開隧道、重新連線、自動重連之後（connected＝連得上本機的 RTSP 埠）
    void on_open(bool connected, clock::time_point now) {
      local_open_ = connected;
      awaiting_ = false;
      last_activity_ = now;
    }

    /// 請求內容已經送進本機
    void on_request(clock::time_point now) {
      awaiting_ = local_open_;
      last_activity_ = now;
    }

    /// 從本機讀到回應。伺服器回完就關，所以繼續等到關閉為止
    void on_reply(clock::time_point now) {
      last_activity_ = now;
    }

    /// 本機連線關了（正常關閉或錯誤）
    void on_local_closed(clock::time_point now) {
      local_open_ = false;
      awaiting_ = false;
      last_activity_ = now;
    }

    [[nodiscard]] bool awaiting() const {
      return awaiting_;
    }

    [[nodiscard]] int ws_wait_ms() const {
      return awaiting_ ? k_ws_wait_awaiting_ms : k_ws_wait_ms;
    }

    [[nodiscard]] int local_wait_ms(got_e got) const {
      return awaiting_ && got != got_e::other ? k_local_wait_ms : 0;
    }

    [[nodiscard]] bool idle_expired(clock::time_point now) const {
      return now - last_activity_ >= k_idle_timeout;
    }

    /**
     * @brief 新的 tcp_tunnel_open 進來時，目前這一條可不可以讓出來。
     * @details client 交握完不會通知隧道結束，這一條會再留 30 秒；原本這段時間一律回絕新的開場，
     *          退出後馬上再開（或另一台接著開）就連不上。正在等回應的一律不換。
     */
    [[nodiscard]] bool replaceable(clock::time_point now) const {
      if (awaiting_) {
        return false;
      }
      return now - last_activity_ >= (local_open_ ? k_replace_after_unused : k_replace_after_closed);
    }

  private:
    bool local_open_ = false;
    bool awaiting_ = false;
    clock::time_point last_activity_;
  };

}  // namespace relay_tunnel
