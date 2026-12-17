/**
 * @file src/relay_tx_queue.h
 * @brief §WS-LOSS-1214：host 經 relay WebSocket 送隧道封包的送出佇列（純邏輯，可獨立測試）。
 *
 * 為什麼要有：原本 relay::send_tunnel_binary 用 try_lock 搶 g_send_mtx，搶不到就把封包丟掉。影像執行緒一次連送
 * 一整幀的 shard，音訊執行緒、ENet 控制橋接執行緒也同時在送；任何一條正持鎖寫 socket（本機迴路一次也要數十 µs），
 * 別條這時送的封包就被丟。實測本機迴路 1500 kbps：host 記 tx_binary dropped≈0.6～1%，relay 收到多少就轉多少（0 丟），
 * client 卻每 10 秒 networkDropped 數十到 650 幀——一幀少一兩個 shard 就整幀作廢，strictIdrFrameWait 再等 IDR，
 * IDR 又大、又更容易撞上，越滾越大。丟包的原因是「同時有別人在送」，不是網路塞。
 *
 * 規則：
 *   - 入列只拿一把很短的鎖（不碰 socket），不會因為別條執行緒正在送就丟；
 *   - 專用的送出執行緒整批取出、一次寫出（多個 WebSocket 訊框接在同一個 send），寫 socket 才持 g_send_mtx；
 *   - 只有真的塞住（TCP 背壓讓送出執行緒卡在 send）才丟：佇列超過 max_bytes 時新的丟掉（overflow），
 *     排隊超過 max_age 的在取出時丟掉（expired）——延遲有上限，跟原本「寧丟不排」的取捨一致；
 *   - 每批至少取一個，最多 max_batch_bytes（避免一次 send 太大、拖住其他文字訊框）。
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace relay_txq {

  using clock = std::chrono::steady_clock;

  struct limits_t {
    std::size_t max_bytes = 512 * 1024;  ///< 佇列裡最多幾個位元組（1080p IDR 在 5 Mbps 約 100 KB，留餘裕）
    clock::duration max_age = std::chrono::milliseconds(250);  ///< 排隊超過這麼久就不送了（畫面早就等不到它）
    std::size_t max_batch_bytes = 64 * 1024;  ///< 一次 send 最多帶幾個位元組的酬載
  };

  struct counters_t {
    std::uint64_t queued = 0;  ///< 成功入列
    std::uint64_t overflow = 0;  ///< 佇列滿，新的丟掉
    std::uint64_t expired = 0;  ///< 排太久，取出時丟掉
    std::uint64_t cleared = 0;  ///< 連線斷了，整個佇列清掉
  };

  /**
   * @brief §REVIEW-1214 TX-STATS：送出統計的累計值（relay.cpp 每 10 秒印一次兩個快照的差）。
   *
   * 原本每條連線新建一個全 0 的快照再呼叫「印出並更新」取基準：重連後第一行印的是行程開始以來的累計（dropped 含上一條
   * 連線斷線時清掉的），還把 max_wait／max_queue 歸零。現在取基準只讀不印（relay.cpp 的 read_tx_stats），差值由這裡算。
   */
  struct totals_t {
    std::uint64_t sent = 0;  ///< 寫出去的隧道封包
    std::uint64_t send_fail = 0;  ///< send 失敗（連線已壞）
    std::uint64_t no_link = 0;  ///< 沒有連線就送
    std::uint64_t batches = 0;  ///< send 次數
    std::uint64_t queued = 0;
    std::uint64_t overflow = 0;
    std::uint64_t expired = 0;
    std::uint64_t cleared = 0;

    std::uint64_t dropped() const {
      return send_fail + no_link + overflow + expired + cleared;
    }

    bool operator==(const totals_t &) const = default;
  };

  /// 兩個快照的差（cur 在後）；計數器只增不減
  inline totals_t diff(const totals_t &prev, const totals_t &cur) {
    totals_t d;
    d.sent = cur.sent - prev.sent;
    d.send_fail = cur.send_fail - prev.send_fail;
    d.no_link = cur.no_link - prev.no_link;
    d.batches = cur.batches - prev.batches;
    d.queued = cur.queued - prev.queued;
    d.overflow = cur.overflow - prev.overflow;
    d.expired = cur.expired - prev.expired;
    d.cleared = cur.cleared - prev.cleared;
    return d;
  }

  /**
   * @brief §RELAY-WS-RATE：這一刻還沒交給系統的量（碼率控制每 20 ms 取樣一次，只讀）。
   *
   * 為什麼不用 relay.cpp 的 max_wait：它只在取出一批時更新，送出執行緒卡在 send 裡的那段時間不會動——正好是塞住的時候；
   * 而且每 10 秒印完統計就歸零。這裡把正在 send 的那一批也算進來，卡住時 oldest 會一直長。
   */
  struct backlog_t {
    std::size_t bytes = 0;  ///< 佇列裡的＋正在 send、系統還沒全部收下的那一批
    clock::duration oldest {};  ///< 其中最舊的那一個等了多久；沒有積壓＝0
    std::uint64_t dropped = 0;  ///< 累計：因為塞住而丟的封包（overflow＋expired；斷線清掉的不算塞車）
  };

  struct item_t {
    std::vector<std::uint8_t> data;
    clock::time_point t {};
  };

  /// 不是執行緒安全的：呼叫端用自己的鎖保護（relay.cpp 的 g_txq_mtx）
  class queue_t {
  public:
    explicit queue_t(limits_t lim = {}):
        _lim(lim) {}

    bool empty() const {
      return _q.empty();
    }

    std::size_t bytes() const {
      return _bytes;
    }

    std::size_t size() const {
      return _q.size();
    }

    const counters_t &counters() const {
      return _c;
    }

    const limits_t &limits() const {
      return _lim;
    }

    /// 入列（複製一份）。佇列滿了回 false（記 overflow）。
    bool push(const std::uint8_t *data, std::size_t len, clock::time_point now) {
      if (_bytes + len > _lim.max_bytes) {
        ++_c.overflow;
        return false;
      }
      item_t it;
      if (!_pool.empty()) {
        it.data = std::move(_pool.back());
        _pool.pop_back();
      }
      it.data.assign(data, data + len);
      it.t = now;
      _q.push_back(std::move(it));
      _bytes += len;
      ++_c.queued;
      return true;
    }

    /**
     * @brief 取出一批送出：先丟掉排太久的，再從頭取到 max_batch_bytes（至少一個）。
     * @param out 取出的項目接在後面（呼叫端送完後交給 recycle()）
     * @param oldest_wait 有取到時，這批裡最早一個排了多久（觀察延遲用）
     * @return 取出幾個
     */
    std::size_t take(clock::time_point now, std::vector<item_t> &out, clock::duration *oldest_wait = nullptr) {
      while (!_q.empty() && now - _q.front().t > _lim.max_age) {
        drop_front();
        ++_c.expired;
      }
      std::size_t n = 0;
      std::size_t batch = 0;
      if (!_q.empty() && oldest_wait) {
        *oldest_wait = now - _q.front().t;
      }
      if (!_q.empty()) {
        _inflight_t = _q.front().t;
      }
      while (!_q.empty()) {
        const std::size_t len = _q.front().data.size();
        if (n > 0 && batch + len > _lim.max_batch_bytes) {
          break;
        }
        batch += len;
        _bytes -= len;
        out.push_back(std::move(_q.front()));
        _q.pop_front();
        ++n;
      }
      _inflight_bytes = batch;
      return n;
    }

    /// 送完的項目還回來，緩衝區留著給下一次 push 用（省每個封包一次配置）
    void recycle(std::vector<item_t> &done) {
      _inflight_bytes = 0;
      for (auto &it : done) {
        if (_pool.size() < k_pool_max) {
          it.data.clear();
          _pool.push_back(std::move(it.data));
        }
      }
      done.clear();
    }

    /// 這一刻的積壓（規則見 backlog_t）
    backlog_t backlog(clock::time_point now) const {
      backlog_t b;
      b.bytes = _bytes + _inflight_bytes;
      if (_inflight_bytes > 0) {
        b.oldest = now - _inflight_t;  // 正在送的那一批一定比佇列裡的舊
      } else if (!_q.empty()) {
        b.oldest = now - _q.front().t;
      }
      if (b.oldest < clock::duration::zero()) {
        b.oldest = clock::duration::zero();
      }
      b.dropped = _c.overflow + _c.expired;
      return b;
    }

    /// 連線斷了：排著的都作廢（記 cleared），回傳清掉幾個
    std::size_t clear() {
      const std::size_t n = _q.size();
      while (!_q.empty()) {
        drop_front();
      }
      _c.cleared += n;
      return n;
    }

  private:
    static constexpr std::size_t k_pool_max = 512;

    void drop_front() {
      _bytes -= _q.front().data.size();
      if (_pool.size() < k_pool_max) {
        _q.front().data.clear();
        _pool.push_back(std::move(_q.front().data));
      }
      _q.pop_front();
    }

    limits_t _lim;
    std::deque<item_t> _q;
    std::size_t _bytes = 0;
    std::size_t _inflight_bytes = 0;  ///< 已經取出、還沒 recycle 的那一批
    clock::time_point _inflight_t {};  ///< 那一批裡最舊的入列時刻
    counters_t _c;
    std::vector<std::vector<std::uint8_t>> _pool;
  };

}  // namespace relay_txq
