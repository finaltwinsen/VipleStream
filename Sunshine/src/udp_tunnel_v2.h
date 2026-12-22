/**
 * @file src/udp_tunnel_v2.h
 * @brief §RELAY-UDP-V2：中繼隧道第二版封包的標頭、序號、重放視窗與丟棄 log 節流（純邏輯）。
 *
 * 為什麼要有第二版：第一版兩端共用同一把 token、沒有序號，錄下來的封包重送多少次都會被收下，任一端也能冒充另一端。
 * 第二版每個方向各一把金鑰（自己的 send_token 給中繼驗、recv_token 驗中繼轉來的），並帶遞增的序號。
 *
 * 封包（大端序）：
 *     offset 0 : magic 'V' 'Q'
 *     offset 2 : version = 0x02
 *     offset 3 : reserved = 0（收到非 0 就丟）
 *     offset 4 : flow_id  (uint16)
 *     offset 6 : src_port (uint16)
 *     offset 8 : dst_port (uint16)
 *     offset 10: seq      (uint48，從 1 起；0 不合法)
 *     offset 16: HMAC-SHA256(key, bytes[0:16] || payload)[:16]
 *     offset 32: payload
 *
 * 不依賴 OpenSSL、log、socket；HMAC 在 udp_tunnel.cpp。單元測試 tests/unit/test_udp_tunnel_v2.cpp。
 */
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace udp_tunnel::v2 {

  inline constexpr std::uint8_t MAGIC_0 = 'V';
  inline constexpr std::uint8_t MAGIC_1 = 'Q';
  inline constexpr std::uint8_t VERSION = 0x02;
  inline constexpr std::size_t TAG_OFFSET = 16;  ///< 標頭裡 HMAC 蓋到的部分有多長，也是 tag 的位置
  inline constexpr std::size_t HEADER_LEN = 32;
  inline constexpr std::size_t MAX_PACKET_LEN = 2048;  ///< 標頭＋酬載；中繼與兩端的接收緩衝都是這個大小
  inline constexpr std::size_t MAX_PAYLOAD_LEN = MAX_PACKET_LEN - HEADER_LEN;
  inline constexpr std::uint64_t SEQ_MAX = (std::uint64_t {1} << 48) - 1;

  /// register 訊息的 caps 裡宣告的字串
  inline constexpr const char *CAP_NAME = "udp-side-token-v2";

  struct header_t {
    std::uint16_t flow_id = 0;
    std::uint16_t src_port = 0;
    std::uint16_t dst_port = 0;
    std::uint64_t seq = 0;
  };

  /// 寫標頭的前 16 bytes（tag 之前的部分）
  inline void write_header(std::uint8_t *out, const header_t &h) {
    out[0] = MAGIC_0;
    out[1] = MAGIC_1;
    out[2] = VERSION;
    out[3] = 0;
    out[4] = static_cast<std::uint8_t>(h.flow_id >> 8);
    out[5] = static_cast<std::uint8_t>(h.flow_id);
    out[6] = static_cast<std::uint8_t>(h.src_port >> 8);
    out[7] = static_cast<std::uint8_t>(h.src_port);
    out[8] = static_cast<std::uint8_t>(h.dst_port >> 8);
    out[9] = static_cast<std::uint8_t>(h.dst_port);
    for (int i = 0; i < 6; ++i) {
      out[10 + i] = static_cast<std::uint8_t>(h.seq >> (40 - 8 * i));
    }
  }

  enum class header_result_e {
    ok,
    not_v2,  ///< 太短或 magic 不是 'VQ'
    malformed,  ///< 是 'VQ' 但長度超過上限、版本不認得、reserved 非 0 或序號是 0
  };

  /// 讀標頭並檢查固定欄位。magic 對了就會填 out（含 malformed），呼叫端可以拿 flow_id 判斷是不是自己的
  inline header_result_e read_header(const std::uint8_t *data, std::size_t len, header_t &out) {
    if (len < HEADER_LEN || data[0] != MAGIC_0 || data[1] != MAGIC_1) {
      return header_result_e::not_v2;
    }
    const auto be16 = [data](std::size_t at) {
      return static_cast<std::uint16_t>((data[at] << 8) | data[at + 1]);
    };
    out.flow_id = be16(4);
    out.src_port = be16(6);
    out.dst_port = be16(8);
    out.seq = 0;
    for (int i = 0; i < 6; ++i) {
      out.seq = (out.seq << 8) | data[10 + i];
    }
    if (len > MAX_PACKET_LEN || data[2] != VERSION || data[3] != 0 || out.seq == 0) {
      return header_result_e::malformed;
    }
    return header_result_e::ok;
  }

  /**
   * 送出序號：每條 flow 一個，UDP 與 WebSocket 兩種載體共用，影像、音訊、ENet 橋接三條執行緒同時取。
   * 從 1 起每包加 1。48 位元實際上用不完；真的用完就回 0（不合法的序號，編碼會拒絕），不繞回重用。
   */
  class seq_counter_t {
  public:
    explicit seq_counter_t(std::uint64_t last_used = 0):
        last_ {last_used} {}

    std::uint64_t next() {
      const auto seq = last_.fetch_add(1, std::memory_order_relaxed) + 1;
      return seq <= SEQ_MAX ? seq : 0;
    }

    /// 新的 flow（新的金鑰）才可以呼叫：同一把金鑰重用序號會被對方當成重放
    void reset() {
      last_.store(0, std::memory_order_relaxed);
    }

    std::uint64_t last() const {
      return last_.load(std::memory_order_relaxed);
    }

  private:
    std::atomic<std::uint64_t> last_;
  };

  /**
   * 重放視窗：收過的、或比目前最大序號舊 2048 以上的就不收。
   * HMAC 驗過才可以呼叫 accept()，否則偽造的大序號會把視窗推走。不是執行緒安全的，呼叫端自己上鎖。
   */
  class replay_window_t {
  public:
    static constexpr std::uint64_t SIZE = 2048;

    /// @return true＝新的，已記下；false＝重複、太舊或不合法
    bool accept(std::uint64_t seq) {
      if (seq == 0 || seq > SEQ_MAX) {
        return false;
      }
      if (seq > max_) {
        if (seq - max_ >= SIZE) {
          bits_.fill(0);
        } else {
          for (std::uint64_t s = max_ + 1; s < seq; ++s) {
            word(s) &= ~mask(s);
          }
        }
        max_ = seq;
        word(seq) |= mask(seq);
        return true;
      }
      if (max_ - seq >= SIZE || (word(seq) & mask(seq))) {
        return false;
      }
      word(seq) |= mask(seq);
      return true;
    }

    void reset() {
      bits_.fill(0);
      max_ = 0;
    }

    std::uint64_t max_seq() const {
      return max_;
    }

  private:
    std::uint64_t &word(std::uint64_t seq) {
      return bits_[(seq % SIZE) / 64];
    }

    static std::uint64_t mask(std::uint64_t seq) {
      return std::uint64_t {1} << (seq % 64);
    }

    std::array<std::uint64_t, SIZE / 64> bits_ {};
    std::uint64_t max_ = 0;
  };

  /**
   * 接收端丟棄的計數與 log 節流：第一次丟馬上印，之後最多每 10 秒印一行、帶這段期間累積的數字。
   * 不是執行緒安全的，和重放視窗共用呼叫端的同一把鎖。
   */
  class rx_drop_stats_t {
  public:
    using clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds LOG_INTERVAL {10};

    struct report_t {
      bool should_log = false;
      std::uint64_t replayed = 0;  ///< 上一次印完之後的數字（含這一包）
      std::uint64_t rejected = 0;
    };

    /// @param replay true＝重複或太舊；false＝格式不對、版本不符或 HMAC 不符
    report_t note(bool replay, clock::time_point now) {
      ++(replay ? replayed_total_ : rejected_total_);
      ++(replay ? pending_.replayed : pending_.rejected);
      if (logged_ && now - last_log_ < LOG_INTERVAL) {
        return {};
      }
      logged_ = true;
      last_log_ = now;
      report_t out = pending_;
      out.should_log = true;
      pending_ = {};
      return out;
    }

    std::uint64_t replayed_total() const {
      return replayed_total_;
    }

    std::uint64_t rejected_total() const {
      return rejected_total_;
    }

  private:
    report_t pending_;
    std::uint64_t replayed_total_ = 0;
    std::uint64_t rejected_total_ = 0;
    clock::time_point last_log_ {};
    bool logged_ = false;
  };

}  // namespace udp_tunnel::v2
