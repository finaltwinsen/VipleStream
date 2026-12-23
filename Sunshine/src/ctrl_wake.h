/**
 * @file src/ctrl_wake.h
 * @brief §REVIEW-1224 P3-2：主機往 client 的回饋（震動、燈號、扳機）一產生就叫醒控制迴圈。
 *
 * ENet 不能多執行緒使用，回饋只能由控制執行緒送，別的執行緒只排進佇列。原本沒有人叫醒控制執行緒：它等在 enet_host_service 裡，
 * 要到 client 剛好送東西來、或自己的等待到期（2D 150 ms；VR 設 4 ms，當時 Windows 實際約 16 ms）才會去看佇列。沒有輸入時
 * 2D 的震動平均晚約 50 ms；短震動的開始與停止落在同一次等待裡就連著送出，馬達等於沒動。
 *
 * 控制執行緒等的是 ENet 的 socket，所以從本機送一個帶權杖的小封包給控制埠：ENet 的 intercept 回呼認出來之後讓
 * enet_host_service 立刻返回，控制迴圈馬上再跑一輪。送出仍然只在控制執行緒。喚醒封包掉了也只是退回原本的等待。
 *
 * 只依賴系統的 socket 標頭，單元測試在 tests/unit/test_ctrl_wake.cpp。
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <fcntl.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <unistd.h>
#endif

namespace ctrl_wake {

#ifdef _WIN32
  using native_socket_t = SOCKET;
  constexpr native_socket_t k_no_socket = INVALID_SOCKET;
#else
  using native_socket_t = int;
  constexpr native_socket_t k_no_socket = -1;
#endif

  using token_t = std::array<std::uint8_t, 16>;

  inline std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  struct target_t {
    sockaddr_storage addr {};
    int len = 0;
  };

  /**
   * @brief 控制埠綁在 bound（getsockname 的結果）時，本機要送到哪個位址。
   * @details 綁全部位址時走 127.0.0.1；ENet 的 IPv6 socket 是雙協定的，也收得到（系統停用 IPv6、沒有 ::1 時一樣能用）。
   *          綁指定位址時就送到那個位址。
   */
  inline std::optional<target_t> target_for(const sockaddr *bound) {
    target_t t;
    auto as_v4 = [&t](const void *addr4, std::uint16_t port_be) {
      auto &v4 = reinterpret_cast<sockaddr_in &>(t.addr);
      v4.sin_family = AF_INET;
      v4.sin_port = port_be;
      std::memcpy(&v4.sin_addr, addr4, 4);
      if (v4.sin_addr.s_addr == htonl(INADDR_ANY)) {
        v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      }
      t.len = sizeof(sockaddr_in);
    };
    if (bound->sa_family == AF_INET) {
      const auto &v4 = *reinterpret_cast<const sockaddr_in *>(bound);
      as_v4(&v4.sin_addr, v4.sin_port);
      return t;
    }
    if (bound->sa_family == AF_INET6) {
      const auto &v6 = *reinterpret_cast<const sockaddr_in6 *>(bound);
      const auto *bytes = reinterpret_cast<const std::uint8_t *>(&v6.sin6_addr);
      if (IN6_IS_ADDR_UNSPECIFIED(&v6.sin6_addr) || IN6_IS_ADDR_V4MAPPED(&v6.sin6_addr)) {
        as_v4(bytes + 12, v6.sin6_port);
        return t;
      }
      std::memcpy(&t.addr, &v6, sizeof(v6));
      t.len = sizeof(sockaddr_in6);
      return t;
    }
    return std::nullopt;
  }

  class waker_t {
  public:
    // 刻意沒有解構子：它是行程層級的物件，別的執行緒在程式結束途中還可能呼叫 wake()；socket 交給 close() 或系統收
    waker_t() = default;
    waker_t(const waker_t &) = delete;
    waker_t &operator=(const waker_t &) = delete;

    /// 控制埠綁好之後、控制執行緒開始之前呼叫。失敗時 wake() 沒有作用，控制迴圈照原本的等待跑
    bool open(const sockaddr *bound, const token_t &token) {
      close();
      const auto target = target_for(bound);
      if (!target) {
        return false;
      }
      const native_socket_t s = ::socket(target->addr.ss_family, SOCK_DGRAM, IPPROTO_UDP);
      if (s == k_no_socket) {
        return false;
      }
      // 自己也綁在同一個本機位址（埠由系統給），不要多開一個對外的埠
      auto self = target->addr;
      if (self.ss_family == AF_INET) {
        reinterpret_cast<sockaddr_in &>(self).sin_port = 0;
      } else {
        reinterpret_cast<sockaddr_in6 &>(self).sin6_port = 0;
      }
#ifdef _WIN32
      u_long on = 1;
      ::ioctlsocket(s, FIONBIO, &on);
#else
      ::fcntl(s, F_SETFL, ::fcntl(s, F_GETFL, 0) | O_NONBLOCK);
      ::fcntl(s, F_SETFD, FD_CLOEXEC);
#endif
      if (::bind(s, reinterpret_cast<const sockaddr *>(&self), target->len) != 0 ||
          ::connect(s, reinterpret_cast<const sockaddr *>(&target->addr), target->len) != 0) {
        close_socket(s);
        return false;
      }
      std::lock_guard lk {_mtx};
      _token = token;
      _sock = s;
      _since_ns.store(0);
      _woken = false;
      _armed = true;
      return true;
    }

    /// 控制執行緒結束之後呼叫
    void close() {
      std::lock_guard lk {_mtx};
      _armed = false;
      if (_sock != k_no_socket) {
        close_socket(_sock);
        _sock = k_no_socket;
      }
    }

    /**
     * @brief 任何執行緒：先把東西放進佇列，再呼叫這個。
     * @details 上一次的要求控制迴圈還沒看到（_since_ns 不是 0）就不再送：它看到之後一定會重新抽一次佇列，
     *          佇列自己的鎖保證那一次看得到這一筆。
     */
    void wake() {
      std::int64_t none = 0;
      if (!_since_ns.compare_exchange_strong(none, now_ns())) {
        return;
      }
      std::lock_guard lk {_mtx};
      if (_sock != k_no_socket) {
        (void) ::send(_sock, reinterpret_cast<const char *>(_token.data()), static_cast<int>(_token.size()), 0);
      }
    }

    /// 控制執行緒（ENet 的 intercept）：是喚醒封包就記下並回 true。內容要完全等於這次啟動隨機產生的權杖；沒開成功就不認
    bool intercept(const void *data, std::size_t len) {
      if (!_armed || len != _token.size() || std::memcmp(data, _token.data(), len) != 0) {
        return false;
      }
      _woken = true;
      ++_wakes;
      return true;
    }

    /// 控制執行緒：enet_host_service 是不是被喚醒封包叫回來的。是的話那個 ENetEvent 沒有 peer，不可以往下處理
    bool take_woken() {
      return std::exchange(_woken, false);
    }

    /// 控制執行緒：每一輪抽佇列之前呼叫。回傳最早一個還沒服務的要求的時刻（steady clock ns），0＝沒有
    std::int64_t begin_round() {
      return _since_ns.exchange(0);
    }

    /// 控制執行緒：收到的喚醒封包數（讀完歸零）
    std::uint64_t take_wakes() {
      return std::exchange(_wakes, 0);
    }

  private:
    static void close_socket(native_socket_t s) {
#ifdef _WIN32
      ::closesocket(s);
#else
      ::close(s);
#endif
    }

    std::mutex _mtx;  // 只包開關與送出（非阻塞），不會跟控制執行緒的其他鎖交錯
    native_socket_t _sock = k_no_socket;
    bool _armed = false;  ///< 開成功才認喚醒封包；只在控制執行緒沒在跑的時候改
    token_t _token {};  // 只在控制執行緒沒在跑的時候改
    std::atomic<std::int64_t> _since_ns {0};
    bool _woken = false;
    std::uint64_t _wakes = 0;
  };

  /// 排進佇列到交給 ENet 花多久（只有控制執行緒用）
  class latency_t {
  public:
    struct summary_t {
      std::uint64_t n = 0;
      std::int64_t p50_us = 0;
      std::int64_t p95_us = 0;
      std::int64_t max_us = 0;
    };

    void add(std::int64_t us) {
      ++_n;
      _max = std::max(_max, us);
      if (_samples.size() < k_max_samples) {
        _samples.push_back(us);
      }
    }

    [[nodiscard]] bool empty() const {
      return _n == 0;
    }

    /// 取出統計並歸零。樣本太多時百分位只看前 k_max_samples 筆，次數與最大值是全部的
    summary_t take() {
      summary_t s {_n, 0, 0, _max};
      if (!_samples.empty()) {
        std::sort(_samples.begin(), _samples.end());
        s.p50_us = _samples[_samples.size() / 2];
        s.p95_us = _samples[std::min(_samples.size() - 1, _samples.size() * 95 / 100)];
      }
      _samples.clear();
      _n = 0;
      _max = 0;
      return s;
    }

  private:
    static constexpr std::size_t k_max_samples = 4096;
    std::vector<std::int64_t> _samples;
    std::uint64_t _n = 0;
    std::int64_t _max = 0;
  };

}  // namespace ctrl_wake
