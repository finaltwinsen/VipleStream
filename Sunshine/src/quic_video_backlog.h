/**
 * @file src/quic_video_backlog.h
 * @brief §Q-STALE-RATE：QUIC 影像佇列要堆多深才算「過時、該丟」（純邏輯，單元測試在 tests/unit/test_quic_video_backlog.cpp）。
 */
#pragma once

#include <algorithm>
#include <cstdint>

namespace quic_video_backlog {
  /// 線路塞住（cwnd 滿）時，低碼率場次的下限：約 4 張 × 14 個 datagram
  constexpr std::int64_t BLOCKED_FLOOR = 60;
  /// 不看 cwnd、單憑佇列深度就丟的下限
  constexpr std::int64_t STARVED_FLOOR = 240;
  /// 上面兩個換成時間：佇列裡超過這麼久份量的影像才丟
  constexpr std::int64_t BLOCKED_MS = 100;
  constexpr std::int64_t STARVED_MS = 200;
  /// 換路寬限期間（含開場選定路徑）不照上面的門檻丟新的影像，讓完整畫面過得去；但佇列還是要有上限
  constexpr std::int64_t GRACE_FLOOR = 360;
  constexpr std::int64_t GRACE_MS = 300;
  constexpr std::uint64_t WINDOW_US = 200000;

  /**
   * 影像 datagram 的產出速率，換算成丟棄門檻。
   *
   * 原本的門檻是固定個數（60／240），照每張約 14 個 datagram 定的。40 Mbps、60 fps 加上 4+2 的補償之後一張就有 80～90 個，
   * 於是 cwnd 一滿，連正在送的那一張都放不下：手機背景掃描 Wi-Fi 時無線電離開 0.1 秒，同樣的線路純 UDP 一張都沒掉，
   * QUIC 卻把每張切掉一截、剩 40 fps（2026-12-23 實測）。產出速率與線路無關，線路停住時編碼照常，所以量得準。
   *
   * 只有 IO 執行緒會碰，不加鎖。
   */
  class limits_t {
  public:
    /// 這一輪要送的影像 datagram 個數（含補償），丟棄之前的
    void on_batch(std::int64_t video_datagrams, std::uint64_t now_us) {
      if (_window_start_us == 0 || now_us < _window_start_us) {
        _window_start_us = now_us;
        _count = 0;
      }
      const std::uint64_t elapsed = now_us - _window_start_us;
      if (elapsed >= WINDOW_US) {
        const auto rate = static_cast<std::int64_t>(static_cast<std::uint64_t>(_count) * 1000000 / elapsed);
        // 變快馬上跟，變慢慢慢降：畫面剛靜下來時佇列裡還是先前的大張
        _per_second = rate >= _per_second ? rate : (_per_second * 3 + rate) / 4;
        _window_start_us = now_us;
        _count = 0;
      }
      _count += video_datagrams;
    }

    /// §Q-DUP：逐路徑複本上限照產出速率換算（quic_dup_policy::cap_for_rate 共用這一個速率）
    [[nodiscard]] std::int64_t per_second() const {
      return _per_second;
    }

    [[nodiscard]] std::int64_t blocked() const {
      return std::max(BLOCKED_FLOOR, _per_second * BLOCKED_MS / 1000);
    }

    [[nodiscard]] std::int64_t starved() const {
      return std::max(STARVED_FLOOR, _per_second * STARVED_MS / 1000);
    }

    /**
     * §Q-GRACE-BOUND：寬限期間佇列最多堆這麼多，超過就不再收新的（完整畫面除外，見 §Q-KEYFRAME-FIRST）。
     *
     * 開場選定路徑也會開寬限（約 9 秒），以前這段時間完全不限：手機走行動網路、碼率高過線路時堆到 2.2 萬個，
     * 使用者看到的是十幾秒前的畫面；延遲量的是線路，看不到主機自己的佇列，自動碼率因此 9 秒沒有降（2026-12-25 實測）。
     */
    [[nodiscard]] std::int64_t grace_cap() const {
      return std::max(GRACE_FLOOR, _per_second * GRACE_MS / 1000);
    }

  private:
    std::uint64_t _window_start_us = 0;
    std::int64_t _count = 0;
    std::int64_t _per_second = 0;
  };

  /**
   * §ABR-DELIVERED：對方實際收到的速率。輸入是各路徑累計送達的位元組數（picoquic 的 delivered）。
   * 每 WINDOW_US 算一次，取最近兩段的大者——ACK 會成批到，單看一段會偏低。
   */
  class delivery_rate_t {
  public:
    static constexpr std::uint64_t WINDOW_US = 300'000;

    /// @return 有新的一段算出來
    bool on_total(std::uint64_t total_bytes, std::uint64_t now_us) {
      if (_start_us == 0 || now_us < _start_us || total_bytes < _start_bytes) {
        // 第一次，或路徑被刪掉讓總和變小：重新開始，這一段不算
        _start_us = now_us;
        _start_bytes = total_bytes;
        return false;
      }
      const std::uint64_t elapsed = now_us - _start_us;
      if (elapsed < WINDOW_US) {
        return false;
      }
      _previous = _latest;
      _latest = static_cast<int>((total_bytes - _start_bytes) * 8'000 / elapsed);
      _start_us = now_us;
      _start_bytes = total_bytes;
      return true;
    }

    [[nodiscard]] int kbps() const {
      return std::max(_latest, _previous);
    }

  private:
    std::uint64_t _start_us = 0;
    std::uint64_t _start_bytes = 0;
    int _latest = 0;
    int _previous = 0;
  };

  /**
   * §Q-SELF-IDR：佇列塞住丟影像時，什麼時候由主機自己補一張完整畫面。
   *
   * 丟幾個封包 FEC 可能補得回來；這時補完整畫面反而把剛好夠用的線路塞滿，再丟、再補（2026-12-25 限速實測：
   * 碼率爬到上限只丟 4 個，補完之後 10 秒掉到 44 fps）。要丟得夠多、確定補不回來才算斷掉。
   */
  class broken_t {
  public:
    static constexpr int DROPS = 48;
    static constexpr std::uint64_t RETRY_US = 1'500'000;  ///< 補過還在丟，隔這麼久才再補（跟 client 的重要間隔一樣）
    static constexpr std::uint64_t EPISODE_US = 500'000;  ///< 隔這麼久沒丟就重新數

    /// 丟了一個影像。回 true＝現在要補完整畫面
    bool on_drop(std::uint64_t now_us) {
      if (_count > 0 && now_us - _last_drop_us > EPISODE_US) {
        _count = 0;
      }
      _last_drop_us = now_us;
      if (++_count < DROPS || (_raised_us != 0 && now_us - _raised_us < RETRY_US)) {
        return false;
      }
      _raised_us = now_us;
      _count = 0;
      return true;
    }

    /// 新的完整畫面排進來了
    void on_key_frame() {
      _count = 0;
    }

  private:
    int _count = 0;
    std::uint64_t _last_drop_us = 0;
    std::uint64_t _raised_us = 0;
  };

  /**
   * §Q-PARITY-HOLD：每 4 個影像封包附 2 個補償封包，要不要先不附。
   *
   * 自動碼率降到下限（設定值的 8%，約 2.1 Mbps）之後，加上補償與標頭要 3.4 Mbps 以上；線路只有 4 Mbps 時佇列一直排不完，
   * 主機接著丟的是整段影像，補償也救不回來（2026-12-27 限速重現：30 秒 RTT 停在 300 ms、剩 36～47 張）。
   * 主機最近因為佇列塞滿而丟過影像、線路本身又幾乎沒有掉封包時就不附；真的在掉封包的線路照附。
   *
   * 只有 IO 執行緒會碰，不加鎖。
   */
  class parity_hold_t {
  public:
    static constexpr std::uint64_t HOLD_US = 10'000'000;  ///< 最後一次丟影像之後這麼久才恢復：馬上恢復會再塞住，來回擺盪
    static constexpr std::uint64_t WINDOW_US = 1'000'000;
    static constexpr std::uint64_t LOSSY_US = 5'000'000;  ///< 量到掉封包之後這麼久都照附
    static constexpr std::uint64_t MIN_PACKETS = 50;  ///< 這一段送得太少就看不出來，沿用先前的結論

    /**
     * @param last_drop_us 主機上次因為佇列塞滿而丟影像的時刻，0＝沒有
     * @param sent 這條連線累計送出的封包數
     * @param lost 累計判定遺失、扣掉事後發現是誤判的
     * @return 現在不要附補償封包
     */
    bool update(std::uint64_t last_drop_us, std::uint64_t sent, std::uint64_t lost, std::uint64_t now_us) {
      if (_start_us == 0 || now_us < _start_us || sent < _sent) {
        _start_us = now_us;
        _sent = sent;
        _lost = lost;
      } else if (now_us - _start_us >= WINDOW_US && sent - _sent >= MIN_PACKETS) {
        // 誤判是事後才扣掉的，累計值可能變小
        if (lost > _lost && (lost - _lost) * 200 >= sent - _sent) {
          _lossy_until_us = now_us + LOSSY_US;
        }
        _start_us = now_us;
        _sent = sent;
        _lost = lost;
      }
      return last_drop_us != 0 && now_us - std::min(now_us, last_drop_us) < HOLD_US && now_us >= _lossy_until_us;
    }

  private:
    std::uint64_t _start_us = 0;
    std::uint64_t _sent = 0;
    std::uint64_t _lost = 0;
    std::uint64_t _lossy_until_us = 0;
  };

  /**
   * §Q-AUDIO-FIRST：剛排到佇列最後面的那一個（音訊）移到第一個影像之前。
   *
   * 音訊跟影像共用一條先進先出的佇列，線路塞住時音訊排在幾百到幾萬個影像後面，還沒輪到就被當成過期修掉
   * （2026-12-25：行動網路上 23 秒沒有聲音）。音訊每秒不到 0.5 Mbps，先送不影響影像。每個音訊都這樣移，
   * 所以它們連續排在最前面、彼此順序不變；走訪的長度就是前面那幾個音訊。
   *
   * @tparam Node 雙向串列節點（next_misc_frame、previous_misc_frame）
   * @return 有移動
   */
  template<class Node, class IsVideo>
  bool move_last_before_first_video(Node *&first, Node *&last, IsVideo is_video) {
    Node *node = last;
    Node *pos = first;
    while (pos != nullptr && pos != node && !is_video(pos)) {
      pos = pos->next_misc_frame;
    }
    if (node == nullptr || pos == nullptr || pos == node) {
      return false;
    }
    last = node->previous_misc_frame;
    last->next_misc_frame = nullptr;
    node->previous_misc_frame = pos->previous_misc_frame;
    node->next_misc_frame = pos;
    if (pos->previous_misc_frame != nullptr) {
      pos->previous_misc_frame->next_misc_frame = node;
    } else {
      first = node;
    }
    pos->previous_misc_frame = node;
    return true;
  }
}  // namespace quic_video_backlog
