/**
 * @file admission.h
 * @brief 誰可以連進來：每個來源的連線數與速率、總量、滿了要請誰走。純邏輯：時間由呼叫端給，不碰 socket，可單元測試。
 *
 * 這個埠可能直接對著公網，還沒登入的人不可以把名額佔光。原則是「新來的優先」：滿了就請走佔最多的那個來源裡
 * 最舊的未登入連線，而不是拒絕新的——拒絕的話，先佔住的人就贏了。
 */
#pragma once

#include <boost/asio/ip/address.hpp>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace gw {
  /// 位址 → 限額用的來源。IPv6 以 /64 計（一個用戶通常整段都是他的）；v4-mapped 當 IPv4。
  std::string source_key(const boost::asio::ip::address &address);

  bool is_loopback(const boost::asio::ip::address &address);

  /// source_key 之外更大的範圍，共用的額度也要看這一層
  struct source_scope_t {
    bool shared {};  ///< 內網位址又沒有代理標頭：後面可能是一個人，也可能是做了 SNAT 的路由器後面的所有人
    std::string network;  ///< IPv6 的 /48；IPv4 是空的
    std::string region;  ///< IPv6 的 /32、IPv4 的 /24：同一家業者的很多用戶，上限要比 network 寬
  };

  /// source 是 source_key／client_source 的結果；看不懂的（含空字串）全部留空
  source_scope_t source_scope(std::string_view source);

  /**
   * @brief 瀏覽器自己的位址，不確定時是空的（從本機來，或中間有代理）。給 localize_candidate 用。
   */
  std::string direct_address(const boost::asio::ip::address &peer, bool forwarded);

  /**
   * @brief 瀏覽器為了不洩漏區網位址，會把 ICE 候選寫成「亂數.local」（mDNS）。換成它連進來的位址，不必查名稱。
   *
   * Linux 的閘道不能開 UNIX socket（browser_sandbox.h），走不到 systemd-resolved／Avahi，查這種名稱只會等到逾時。
   * @return 要交給 ICE 的候選；空的＝這個候選用不上。不是 .local 的原樣傳回
   */
  std::string localize_candidate(const std::string &candidate, const std::string &address);

  /**
   * @brief ICE 候選是哪一種，給 log 用：`host4`、`srflx6`、`hostname`（mDNS）…。不含位址；看不懂的與 TCP 的回空字串。
   */
  std::string candidate_kind(std::string_view candidate);

  /**
   * @brief 這個要求真正的來源（配對限次用）。認不出來回空字串。
   *
   * 只有從本機或內網來的連線（通道程式、反向代理）才看代理加的標頭，直接從公網連進來的人自己寫的不算。
   * 先看 X-Forwarded-For 最右邊那一個，因為那是最後一層代理自己加的；CF-Connecting-IP 會被一般的代理原樣轉過來，
   * 攻擊者可以亂填，所以只在前者不是公網位址時才用。
   */
  std::string client_source(const boost::asio::ip::address &peer, std::string_view forwarded_for, std::string_view cf_connecting_ip);

  class token_bucket_t {
  public:
    token_bucket_t(double burst_size, double refill_per_second):
        burst {burst_size},
        rate {refill_per_second},
        tokens {burst_size} {
    }

    bool available(uint64_t now);
    void take() {
      tokens -= 1;
    }

    bool full(uint64_t now) {
      available(now);
      return tokens >= burst;
    }

  private:
    double burst;
    double rate;
    double tokens;
    uint64_t last {};
  };

  class admission_t {
  public:
    /// 兩個加起來是規格的 64 條。分開算，滿載的 HTTP 才不會讓正在看的人重連不回來
    static constexpr size_t max_http = 48;
    static constexpr size_t max_websocket = 16;
    static constexpr size_t max_per_source = 16;  ///< 與 server 自己的 HTTP 埠相同
    /// 沒登入的 keep-alive 連線能用多久、送幾個要求。一頁的檔案分到六條連線上，用不到這麼多
    static constexpr uint64_t untrusted_ms = 30000;
    static constexpr int untrusted_requests = 20;

    struct slot_t {
      std::string source;
      std::string group;  ///< 滿了要請誰走時用這個算：IPv6 以 /48 計
      bool local {};
      uint64_t since {};  ///< 連上的時間；帶有效 cookie 的要求會重算
      int requests {};
      bool trusted {};  ///< 上一個要求有有效的 cookie
      bool busy {};  ///< 正在處理要求（不是在等下一個）
      std::function<void()> cut;  ///< 立刻斷線

      bool expired(uint64_t now) const {
        return !trusted && (requests >= untrusted_requests || now - since >= untrusted_ms);
      }
    };

    /// 回 nullptr＝不收。回傳的東西跟連線同生共死。
    std::shared_ptr<slot_t> admit(const boost::asio::ip::address &peer, uint64_t now);
    std::shared_ptr<void> admit_websocket();
    /// 這條連線剛收到一個要求
    void on_request(slot_t &slot, bool logged_in, uint64_t now);

    size_t http_count() const {
      return book->slots.size();
    }

    uint64_t refused {};  ///< 只拿來寫 log

  private:
    /// 連線可能比 admission_t 晚解構（行程結束時），所以名冊用共享的
    struct book_t {
      std::list<slot_t *> slots;
      size_t websockets {};
    };

    bool make_room(const std::string &source, bool only_source);
    bool take_rate(const std::string &source, bool shared, uint64_t now);

    std::shared_ptr<book_t> book {std::make_shared<book_t>()};
    // 一次 TLS 交握約占主執行緒 1 毫秒，影音也在那條執行緒上：每個來源一秒 5 次、全部一秒 40 次，最多用掉 4% 左右。
    // 本機的代理是所有人共用的，不能用單一來源的額度算。
    token_bucket_t everyone {80, 40};
    token_bucket_t proxies {200, 100};  ///< 內網與本機來的（可能是代理）
    std::map<std::string, token_bucket_t> rates;  ///< 來源與它所在的較大範圍（source_scope）
    std::map<std::string, uint64_t> known;  ///< 最近登入過的來源：總量用完時仍然放行，被攻擊時自己人還進得來
  };
}  // namespace gw
