/**
 * @file src/flat_pace.h
 * @brief §PACE-2D（2026-12-23）：平面（2D）場次的「尾段遺失」——分類、自動分散送出的開關、每一張要分散多久、碼率天花板（純邏輯）。
 *
 * 只依賴標準函式庫，單元測試直接 include（tests/unit/test_flat_pace.cpp）。
 *
 * 尾段遺失是什麼：無線網路的接收端每隔一下就短暫離開頻道幾毫秒（掃描、省電、和別的無線電共用天線），路由器替它暫存；
 * 暫存只有一百個封包上下，主機把一張畫面在 1～2 ms 內一口氣送完，後面的就放不下。掉的一定是整段尾巴，保護封包排在最後，
 * 跟著一起掉——FEC 加到 50% 也救不回來，只是讓這一張更長。以前的反應是降碼（一張少幾個封包，剛好塞得進暫存）再快速回升，
 * 於是約 4 秒一次循環，碼率與流暢度一直在跳（實測每分鐘掉 30 張、降碼 21 次）。
 *
 * 做法（只在偵測到的時候）：
 *   1. 把一張畫面分散到幾毫秒送，離開期間進暫存的封包就少了；離開結束後才送的那一段照樣收得到。
 *   2. 純尾段遺失的視窗不加 FEC，並讓它照常降回去；中間缺一段的（後面還有收到）FEC 補得回來，照舊升。
 *   3. 每次尾段遺失只降一小階，並記一個「天花板」：之後慢慢放寬（每 8 秒 5%），不像平常 1.5 秒就爬 15% 回到剛才掉的地方。
 *
 * 參數怎麼定：用離開（泊松，每秒 3～12 次、平均 2～8 ms）＋暫存約 105 個封包的模型跑過，現況的模型輸出與實測相符。
 * 每分鐘掉的張數／降碼次數／平均碼率（離開每秒 5 次、平均 4 ms；上限 92 Mbps、每秒 40 張）：
 *   現況                                22.3／23.2／38 Mbps
 *   只分散 8 ms                         16.9／22.3／55 Mbps  碼率一路爬到又掉為止，掉的張數降不了多少
 *   天花板（降 8%、每 8 秒放寬 5%）不分散  4.2／1.6／22 Mbps
 *   天花板＋分散（上限 4／6／8／10 ms）    4.5／1.7／25、4.6／1.7／27、4.6／1.6／29、4.7／1.6／31 Mbps
 *   天花板＋分散 8 ms，放寬每 5／10 秒     6.9／2.4／33、3.9／1.4／28 Mbps
 * 所以：天花板決定多久掉一張，分散決定同樣的遺失率撐得住多高的碼率。取 8 ms、80 µs／封包、每 8 秒放寬 5%。
 *
 * 和 VR 的 vr_pace_auto.h 不共用：那邊看 10 秒視窗的救不回 block 數與補包請求數，等待在多連線的送出執行緒裡逐包做；
 * 平面場次沒有補包、送影像的執行緒是所有場次共用的（所以別的畫面在等的時候要讓開），而且要先分得出是不是尾段。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace flat_pace {
  using clock = std::chrono::steady_clock;

  // ── 一張要分散多久 ──────────────────────────────────────────────
  constexpr int k_free_packets = 48;  ///< 不到這麼多封包的畫面不分散：暫存一定放得下，分散只是多延遲
  constexpr int64_t k_packet_gap_us = 80;  ///< 每個封包的間隔。約 12 個／ms，比線路慢得多，離開的那幾毫秒只累積幾十個
  constexpr int64_t k_max_spread_us = 8000;  ///< 絕對上限
  constexpr int k_interval_div = 3;  ///< 最多佔一張畫面間隔的幾分之一（每秒 60 張 → 5.5 ms、120 張 → 2.8 ms）

  /**
   * @brief 這一張要分散多久。0＝照原本的速度送。
   * @param packets 這一張大約幾個封包（資料＋保護）
   * @param fps 串流的每秒張數；0＝不知道，只看絕對上限
   */
  constexpr int64_t spread_us(int packets, int fps) {
    if (packets <= k_free_packets) {
      return 0;
    }
    int64_t us = std::min<int64_t>(packets * k_packet_gap_us, k_max_spread_us);
    if (fps > 0) {
      us = std::min<int64_t>(us, 1000000 / fps / k_interval_div);
    }
    return us;
  }

  /**
   * @brief 分散 spread 時每 1 ms 送幾個封包。不超過原本的速度 line_rate；不分散、或分散不會比較慢時回 line_rate。
   */
  constexpr std::size_t packets_per_ms(int packets, int64_t spread, std::size_t line_rate) {
    if (packets <= 0 || spread <= 0) {
      return line_rate;
    }
    const auto rate = (std::size_t) (((int64_t) packets * 1000 + spread - 1) / spread);
    return std::min(std::max<std::size_t>(rate, 1), line_rate);
  }

  // ── client 的回報（SS_FRAME_FEC_STATUS，每個欄位都是大端）──────────────────
  /// 分類用得到的欄位。協定沒有改，舊版 client 與上游 moonlight 的回報都能用
  struct report_t {
    std::uint32_t frame = 0;
    std::uint16_t highest = 0;  ///< 收到的最大序號
    std::uint16_t next_contig = 0;  ///< 第一個沒收到的序號
    int missing = 0;  ///< 最大序號之前缺幾個
    int total_data = 0;
    int total_parity = 0;
    int recv_data = 0;
    int recv_parity = 0;

    constexpr int total() const {
      return total_data + total_parity;
    }

    constexpr int received() const {
      return recv_data + recv_parity;
    }
  };

  /// @param p 至少 18 個位元組（呼叫端已檢查）
  constexpr report_t parse(const std::uint8_t *p) {
    const auto u16 = [p](int at) {
      return (std::uint16_t) ((p[at] << 8) | p[at + 1]);
    };
    report_t r;
    r.frame = ((std::uint32_t) u16(0) << 16) | u16(2);
    r.highest = u16(4);
    r.next_contig = u16(6);
    r.missing = u16(8);
    r.total_data = u16(10);
    r.total_parity = u16(12);
    r.recv_data = u16(14);
    r.recv_parity = u16(16);
    return r;
  }

  enum class loss_e {
    recovered,  ///< 補回來了（或資訊不足）。這時後面的封包可能還在路上，不能拿來判斷尾段
    tail,  ///< 尾巴整段沒到：加 FEC 沒有用
    gap,  ///< 中間連續缺一段、後面又收到：同一種短暫離開，但在這一張送完之前就結束了
    scattered,  ///< 零散地缺，或這一張小到不會分散
    whole,  ///< 整張都沒到（client 估的，沒有明細）
  };

  /**
   * @brief 一筆回報屬於哪一種。
   *
   * 尾巴缺幾個＝總數 − 收到的 − 最大序號之前缺的。佔總缺包的 3/4 以上就是尾段。中間的洞看密度：從第一個缺的到最大序號之間
   * 缺了 1/3 以上＝連續的一段（零散遺失要到三分之一才會這麼密，區網上不會有）。
   */
  constexpr loss_e classify(const report_t &r) {
    const int total = r.total();
    const int received = r.received();
    if (r.total_data <= 0) {
      return loss_e::recovered;
    }
    if (received == 0) {
      return r.missing > 0 ? loss_e::whole : loss_e::recovered;
    }
    if (received >= r.total_data) {
      return loss_e::recovered;
    }
    if (total <= k_free_packets) {
      return loss_e::scattered;
    }
    const int lost = total - received;
    const int tail = std::max(0, lost - r.missing);
    if (tail * 4 >= lost * 3) {
      return loss_e::tail;
    }
    const int span = (std::uint16_t) (r.highest - r.next_contig) + 1;
    if (r.missing * 3 >= span) {
      return tail > r.missing ? loss_e::tail : loss_e::gap;
    }
    return loss_e::scattered;
  }

  // ── 自動開關 ────────────────────────────────────────────────
  /// 掉的張數（依種類）
  struct counts_t {
    std::uint32_t tail = 0;
    std::uint32_t gap = 0;
    std::uint32_t scattered = 0;
    std::uint32_t whole = 0;
  };

  enum class change_e {
    none,
    on,
    off_clean,  ///< 好了一段時間
    off_path,  ///< 影像不再走單一的區網 UDP
  };

  /**
   * @brief 一個平面場次的狀態。所有函式都要在同一把鎖裡呼叫（stream.cpp 用 video.abrMutex）。
   */
  class auto_t {
  public:
    static constexpr int k_on_events = 3;  ///< 這麼多次尾段遺失就開
    static constexpr std::chrono::seconds k_on_window {10};  ///< 在這段時間內
    static constexpr std::chrono::milliseconds k_event_gap {200};  ///< 相隔不到這麼久的算同一次（一次長中斷會連掉幾張）
    static constexpr std::chrono::seconds k_hold {120};  ///< 這麼久最多一次才關
    static constexpr std::chrono::seconds k_hold_max {960};
    static constexpr std::chrono::seconds k_reopen {300};  ///< 關掉之後這麼快又開＝關得太早，下一次撐兩倍久
    static constexpr std::chrono::seconds k_before_window {60};  ///< log 的「開之前」看多久

    static constexpr int k_cut_pct = 92;  ///< 開著時一次尾段遺失降到幾 %（平常的隨機掉包是 85）
    static constexpr int k_ceiling_pct = 92;  ///< 天花板＝掉的時候的碼率的幾 %
    static constexpr int k_climb_pct = 105;  ///< 天花板每隔 k_climb_every 放寬成幾 %
    static constexpr std::chrono::seconds k_climb_every {8};

    /**
     * @brief 收到一筆回報。
     * @param usable 影像現在走單一的區網 UDP（其他路徑有自己的節流或補包；外地線路不動）
     * @param congested 延遲正在上升＝真的塞車。那也會掉尾巴，但該做的是降碼，不算在開的次數裡
     */
    change_e note(const report_t &r, bool usable, bool congested, clock::time_point now) {
      const loss_e kind = classify(r);
      if (first_at_ == clock::time_point {}) {
        first_at_ = now;
      }
      if (kind == loss_e::recovered) {
        return change_e::none;
      }
      if (kind == loss_e::whole) {
        // client 換到下一張時，用「上一張的封包數 × 不見的張數」估一筆，回報的幀號是最後不見的那一張。剛分類過的那一張
        // 也可能算在裡面：不能再數一次，而且它的缺包數要歸給尾段（settle 用）
        const auto frames = (std::uint32_t) std::max(1, r.missing / std::max(1, r.total()));
        const bool again = have_last_ && r.frame - last_frame_ < frames;
        if (again && (last_kind_ == loss_e::tail || last_kind_ == loss_e::gap)) {
          const int one = std::min(r.missing, r.total());
          burst_lost_ += one;
          tail_lost_ += last_kind_ == loss_e::tail ? one : 0;
        }
        have_last_ = false;
        counts_.whole += frames - (again ? 1 : 0);
        return change_e::none;
      }
      if (have_last_ && last_frame_ == r.frame) {
        return change_e::none;  // 同一張的另一個 FEC block
      }
      have_last_ = true;
      last_frame_ = r.frame;
      last_kind_ = kind;
      if (kind == loss_e::scattered) {
        ++counts_.scattered;
        return change_e::none;
      }
      ++(kind == loss_e::tail ? counts_.tail : counts_.gap);
      burst_lost_ += r.missing;
      recent_[recent_at_++ % recent_.size()] = now;
      if (!usable || congested) {
        return change_e::none;
      }
      if (events_[0] == clock::time_point {} || now - events_[0] >= k_event_gap) {
        for (std::size_t i = events_.size() - 1; i > 0; --i) {
          events_[i] = events_[i - 1];
        }
        events_[0] = now;
      }
      if (on_ || events_.back() == clock::time_point {} || now - events_.back() > k_on_window) {
        return change_e::none;
      }
      hold_ = clean_off_at_ != clock::time_point {} && now - clean_off_at_ < k_reopen ? std::min<std::chrono::seconds>(hold_ * 2, k_hold_max) : k_hold;
      const auto before = std::min<clock::duration>(now - first_at_, k_before_window);
      before_s_ = std::chrono::duration_cast<std::chrono::seconds>(before).count();
      before_per_min_ = per_min((std::uint32_t) std::ranges::count_if(recent_, [now](const auto &t) {
                                  return t != clock::time_point {} && now - t <= k_before_window;
                                }),
                                before);
      on_ = true;
      on_at_ = now;
      counts_ = {};
      logged_ = {};
      return change_e::on;
    }

    /**
     * @brief 定時檢查要不要關（ping tick，約每 500 ms）。
     */
    change_e tick(bool usable, clock::time_point now) {
      if (!on_) {
        return change_e::none;
      }
      if (!usable) {
        turn_off(now);
        clean_off_at_ = {};
        return change_e::off_path;
      }
      // events_[1]＝倒數第二次。它也在 hold_ 之前＝這段時間最多一次
      if (now - on_at_ >= hold_ && now - events_[1] >= hold_) {
        turn_off(now);
        clean_off_at_ = now;
        return change_e::off_clean;
      }
      return change_e::none;
    }

    /**
     * @brief 一個碼率視窗結束：這個視窗的缺包裡，加 FEC 補不回來的（純尾段）有幾個。
     * @param lost 這個視窗採用的缺包數（已夾過上限）
     * @return FEC 該看的缺包數（扣掉純尾段的）。沒開的時候原樣傳回
     */
    int settle(int lost) {
      const int tail = tail_lost_;
      const int burst = burst_lost_;
      tail_lost_ = 0;
      burst_lost_ = 0;
      window_burst_ = on_ && lost > 0 && burst * 2 >= lost;
      return on_ ? std::max(0, lost - tail) : lost;
    }

    /// 剛結算的視窗，缺包是不是主要來自尾段或連續的洞（開著才算）
    bool window_burst() const {
      return window_burst_;
    }

    /// 尾段遺失讓碼率降了一階：記下天花板
    int note_cut(int applied_kbps, clock::time_point now) {
      ceiling_ = applied_kbps * k_ceiling_pct / 100;
      ceiling_at_ = now;
      return ceiling_;
    }

    /**
     * @brief 現在的碼率天花板；0＝沒有。
     * @param max_kbps 這一場的上限；天花板放寬到這裡就取消
     */
    int ceiling_kbps(int max_kbps, clock::time_point now) {
      while (ceiling_ > 0 && ceiling_ < max_kbps && now - ceiling_at_ >= k_climb_every) {
        ceiling_ = std::max(ceiling_ + 1, (int) ((long long) ceiling_ * k_climb_pct / 100));
        ceiling_at_ += k_climb_every;
      }
      if (ceiling_ >= max_kbps) {
        ceiling_ = 0;
      }
      return ceiling_;
    }

    bool on() const {
      return on_;
    }

    std::chrono::seconds hold() const {
      return hold_;
    }

    /// 這次開著以來，上一次取走之後掉的張數（log 的定時那一行用）
    counts_t take_counts() {
      const counts_t d {counts_.tail - logged_.tail, counts_.gap - logged_.gap, counts_.scattered - logged_.scattered,
                        counts_.whole - logged_.whole};
      logged_ = counts_;
      return d;
    }

    /// 開之前（最多 60 秒）每分鐘掉幾張（尾段＋連續的洞）
    double before_per_min() const {
      return before_per_min_;
    }

    /// 上面那個數字是看多久算的（場次一開始就在掉時只有幾秒，準度有限）
    long long before_s() const {
      return before_s_;
    }

    /// 這次開著以來每分鐘掉幾張（同上）；關掉之後是那一次的結果
    double after_per_min(clock::time_point now) const {
      return per_min(counts_.tail + counts_.gap, (on_ ? now : off_at_) - on_at_);
    }

    long long on_for_s(clock::time_point now) const {
      return std::chrono::duration_cast<std::chrono::seconds>((on_ ? now : off_at_) - on_at_).count();
    }

  private:
    static double per_min(std::uint32_t n, clock::duration d) {
      const double s = std::max(10.0, std::chrono::duration<double>(d).count());
      return n * 60.0 / s;
    }

    void turn_off(clock::time_point now) {
      on_ = false;
      off_at_ = now;
      ceiling_ = 0;
      window_burst_ = false;
      events_ = {};
    }

    bool on_ = false;
    std::chrono::seconds hold_ {k_hold};
    clock::time_point first_at_ {};  ///< 第一筆回報
    clock::time_point on_at_ {};
    clock::time_point off_at_ {};
    clock::time_point clean_off_at_ {};  ///< 因為乾淨而關的時刻（換路徑關的不算，不影響下一次撐多久）
    std::array<clock::time_point, k_on_events> events_ {};  ///< 最近幾次（新的在前）
    std::array<clock::time_point, 64> recent_ {};  ///< 最近掉的每一張（只給 log 算「開之前」）
    std::size_t recent_at_ = 0;

    bool have_last_ = false;
    std::uint32_t last_frame_ = 0;
    loss_e last_kind_ = loss_e::recovered;

    int tail_lost_ = 0;  ///< 這個視窗的缺包裡屬於純尾段的
    int burst_lost_ = 0;  ///< 同上，加上連續的洞
    bool window_burst_ = false;

    int ceiling_ = 0;
    clock::time_point ceiling_at_ {};

    double before_per_min_ = 0;
    long long before_s_ = 0;
    counts_t counts_ {};  ///< 這次開著以來（沒開時只是累加、不用）
    counts_t logged_ {};
  };

  // ── 碼率執行緒與送影像執行緒之間 ────────────────────────────────
  /// 送影像的執行緒每一張讀一次、寫一次；碼率那邊開關並取走統計
  struct shared_t {
    std::atomic<bool> on {false};
    std::atomic<bool> single_udp {false};  ///< 上一張走單一 UDP（不是 QUIC、中繼通道或多連線）
    std::atomic<std::uint32_t> frames {0};  ///< 開著時送了幾張
    std::atomic<std::uint32_t> paced {0};  ///< 其中真的分散送完的
    std::atomic<std::uint32_t> yielded {0};  ///< 佇列裡有別的畫面在等，改回原本速度送完的
    std::atomic<std::uint32_t> sum_us {0};  ///< paced 那幾張從第一包到最後一包的時間
    std::atomic<std::uint32_t> max_us {0};
    std::atomic<int> fps {0};  ///< client 中途要求的每秒張數（例如停補之後改收完整幀率）；0＝沒改過

    /// 現在的每秒張數。用開場的幀率算的話，40 改成 120 之後一張會攤掉將近整個間隔
    int fps_or(int opening) const {
      const int now = fps.load(std::memory_order_relaxed);
      return now > 0 ? now : opening;
    }

    void note_paced(std::int64_t us) {
      const auto v = (std::uint32_t) std::clamp<std::int64_t>(us, 0, 1000000);
      paced.fetch_add(1, std::memory_order_relaxed);
      sum_us.fetch_add(v, std::memory_order_relaxed);
      if (v > max_us.load(std::memory_order_relaxed)) {  // 只有送影像的執行緒會調高；另一邊只歸零
        max_us.store(v, std::memory_order_relaxed);
      }
    }
  };
}  // namespace flat_pace
