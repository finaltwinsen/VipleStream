/**
 * @file src/input_dup_filter.h
 * @brief §Q-DUP-INPUT：dup 場次中鍵盤／滑鼠／手把輸入「先到先用、只執行一次」的純邏輯。
 *
 * 單元測試在 tests/unit/test_input_dup_filter.cpp。沒有協商 quicDupInput 的場次
 * 根本不會建立這個 filter，行為與以前逐項相同。
 *
 * 背景與既有機制：
 *   - client 每則加密控制訊息都有一個 seq（整場只增不歸零，ENet 與 QUIC 接著數），
 *     同一份密文（同一個 seq、同一組 bytes）現在有兩條路到 host：ENet（可靠、有序）
 *     與 QUIC datagram（每條可用路徑一份，會掉、會亂序）。host 既有的
 *     §CTRL-REPLAY 視窗（control_replay_window.h）已經在解密前擋下「seq 看過」的
 *     重播：check() 不改狀態，mark() 只在 GCM 認證成功之後呼叫，所以偽造封包
 *     推不動視窗。本 filter 接在解密成功之後，只處理「值得跨路徑去重＋重排」的
 *     輸入訊息，並彌補兩件事：非 V2 加密（replay 視窗不啟用）時同一份密文的
 *     第二次解密成功也要擋下；以及 QUIC 先到造成的亂序要排回來。
 *
 * 呼叫端契約（stream.cpp 的 IDX_ENCRYPTED handler）：
 *   1. admit() 只能在 GCM 認證成功之後呼叫。解密失敗的封包只可以呼叫
 *      already_seen()（不記錄），不可呼叫 admit()——先記 seq 再驗證的話，
 *      偽造封包就能把真封包擠掉。
 *   2. outcome.release 裡的 seq 是「現在按順序執行」的意思（含本次剛好補上缺號
 *      而被一起放行的先前緩衝封包，順序已排好）；decision==buffered 表示本次
 *      還在等缺號，之後由 poll() 或補上缺號的 admit() 放出。
 *   3. 同一個 seq 的密文重送沒有 IV 問題：client 是同一份密文（同一個 seq 決定
 *      IV）原樣重送，沒有用同一個 IV 去加密不同明文。
 *
 * 順序模型：seq 是所有控制訊息共用的，所以缺號不一定是遺失的輸入——可能是
 *   一則還沒到的 ping／loss stats。因此 filter 會收到全部三種 kind
 *   （other＝非輸入，立即執行，只幫忙把「連續已見」的範圍往前推）；真正的
 *   缺號才會讓有序輸入（按下／放開、文字、滾輪、滑鼠相對位移…）等最多
 *   kHoldUs（300 ms，涵蓋遠端線路上 ENet 重傳一次），逾時就跳過缺號放行。
 *   逾時跳過之後才到的非放開有序輸入照舊當過舊丟掉；但放開事件
 *   （late_e::execute，按鍵、滑鼠鍵、觸控的放開）例外，仍要執行——寧可多放開一次，
 *   也不可讓按鍵一直按著。同一個鍵在它之後已經有更新的按下被執行時也一樣。
 *   狀態型輸入（絕對座標、累計位移、觸控／筆…）在緩衝是空的時候不等缺號
 *   立即執行；緩衝裡已有東西（例如點擊在等缺號）時，後來的狀態型也進
 *   緩衝照 seq 順序放出，否則座標會先到、點擊點錯位置。比已執行的狀態
 *   還舊的一律丟掉，後到的舊資料不會蓋掉新的。
 *
 * 執行緒：不是執行緒安全的，呼叫端必須持同一把鎖（stream.cpp 的
 *   control.dupInputMutex），且在鎖內完成 admit()＋依 release 清單執行，
 *   兩個執行緒才不會把順序倒過來。
 */
#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace input_dup {

  /// 訊息種類（由呼叫端依解密後的內層 type／magic 分類）
  enum class kind_e {
    ordered,  ///< 有順序語意的事件：按鍵／滑鼠按鈕的按下與放開、文字、滾輪、相對位移
    state,    ///< 狀態快照：絕對座標、手把狀態、觸控／筆、控制器動態、累計位移
    other,    ///< 非輸入控制訊息（ping、loss stats、IDR 要求…）：照舊立即執行
  };

  /// 這一封先從哪條路到
  enum class via_e { enet, quic };

  enum class decision_e {
    execute,         ///< 本次立即執行（release 清單中含本次 seq）
    buffered,        ///< 本次缺號，先緩衝（payload 由呼叫端留在佇列裡）
    drop_duplicate,  ///< seq 已認證收過
    drop_stale,      ///< 比已執行的還舊（逾時跳過的缺號、舊狀態…）
  };

  /// §Q-DUP-INPUT 10 秒彙總 log 的計數（take_counters 取走並歸零）
  struct counters_t {
    std::uint64_t quic_first = 0;       ///< QUIC 先到（第一次被接受）的輸入數
    std::uint64_t enet_first = 0;       ///< ENet 先到的輸入數
    std::uint64_t dup_drop = 0;         ///< 丟掉的重複（含 §CTRL-REPLAY 先擋下來的補計數）
    std::uint64_t stale_drop = 0;       ///< 丟掉的過舊輸入
    std::uint64_t timeout_release = 0;  ///< 逾時（或緩衝上限）跳過缺號放行的輸入數
  };

  /// 缺號逾時跳過之後才到的有序輸入怎麼辦
  enum class late_e {
    drop,              ///< 按下、文字、滾輪、相對位移：丟掉，不倒著執行
    execute,           ///< 放開類：仍要執行，不可卡住
    newest_of_source,  ///< 整份狀態（多手把）：同一個來源沒有更新的才執行，否則最後一次放開會遺失
  };

  struct outcome_t {
    decision_e decision = decision_e::drop_stale;
    /// 現在要依序執行的 seq（含已被本次補上缺號的先前緩衝封包），順序已排好
    std::vector<std::uint32_t> release;
  };

  class filter_t {
  public:
    /// 去重視窗（則數），與 §CTRL-REPLAY 同一個量級：滑鼠每秒最多約三千則，
    /// 65536 則有 20 秒以上的寬度；每場佔兩份 bitset（seen 與 seen_input）各 8 KB
    static constexpr std::uint32_t k_seen_window = 65536;
    /// 重排緩衝上限（則）：超過就跳過缺號強制放行，不可無限等、不可無限堆。
    /// 256 則約是 150 ms 內滑鼠／手把輸入的量，再多代表真的有缺口要跳過
    static constexpr std::size_t k_max_buffered = 256;
    /// 缺號等待上限（µs）：ENet 的另一份可靠重傳要等一個 RTT（遠端約
    /// 70～190 ms，加上重傳逾時的餘裕），等滿這麼久還沒補上就當真的遺失、跳過缺號放行
    static constexpr std::uint64_t k_hold_us = 300000;

    /// 這個 seq 認證收過了沒。不改狀態：解密失敗的（偽造）封包只能走這條。
    [[nodiscard]] bool already_seen(std::uint32_t seq) const {
      return check(seq) == verdict_e::duplicate;
    }

    /**
     * @brief 收一則「已認證成功」的訊息。
     * @param seq 加密標頭的 seq（所有控制訊息共用）
     * @param kind 呼叫端分類好的種類
     * @param via 先從哪條路到
     * @param now_us 單調時鐘（µs），由呼叫端傳入
     * @param late 缺號逾時跳過之後才到時怎麼辦（見 late_e）
     * @param source 整份狀態的來源（手把編號＋1），0＝不分
     */
    outcome_t admit(std::uint32_t seq, kind_e kind, via_e via, std::uint64_t now_us, late_e late = late_e::drop, std::uint32_t source = 0) {
      outcome_t out;
      poll_locked(now_us, out.release);

      const verdict_e v = check(seq);
      if (v == verdict_e::duplicate) {
        if (kind != kind_e::other) {
          counters_.dup_drop++;
        }
        out.decision = decision_e::drop_duplicate;
        return out;
      }
      if (v == verdict_e::stale) {
        if (kind != kind_e::other) {
          counters_.stale_drop++;
        }
        out.decision = decision_e::drop_stale;
        return out;
      }

      // 認證成功才記 seq（呼叫端契約）：偽造封包到不了這裡
      expire_old_gap(now_us, out.release);  // 要在登記本次之前：不可把自己當成已處理而跳過
      mark_seen(seq, kind != kind_e::other);

      if (kind == kind_e::state) {
        if (have_state_ && diff(seq, newest_state_) <= 0) {
          counters_.stale_drop++;  // 後到的舊狀態不可蓋掉新的
          out.decision = decision_e::drop_stale;
          resolve_loop(out.release);
          return out;
        }
        if (!buffered_.empty()) {
          // 緩衝裡有東西（例如點擊在等缺號）：後來的狀態型也進緩衝照
          // seq 順序放出，否則座標會先執行、點擊點到錯誤的位置。
          // 已經被逾時跳過的水位蓋過去的舊狀態進緩衝也永遠放不出來，
          // 跟有序輸入同一條判斷直接丟掉。
          if (passed_watermark(seq)) {
            counters_.stale_drop++;
            out.decision = decision_e::drop_stale;
            resolve_loop(out.release);
            return out;
          }
          buffered_.push_back({seq, now_us, kind});
          count_first(via);
          resolve_loop(out.release);  // 本次剛好是缺號時會連同後面整串放出
          out.decision = contains(out.release, seq) ? decision_e::execute : decision_e::buffered;
          while (buffered_.size() > k_max_buffered && buffered_front_index() >= 0) {
            force_release_oldest_gap(out.release);
          }
          if (contains(out.release, seq)) {
            out.decision = decision_e::execute;
          }
          return out;
        }
        // 緩衝是空的：狀態型不等缺號，立刻執行（值本身有新舊判斷，
        // 舊的後到不會蓋掉新的）
        newest_state_ = seq;
        have_state_ = true;
        count_first(via);
        out.decision = decision_e::execute;
        resolve_loop(out.release);  // 本次的 seq 已見，可能剛好補上別人的缺號
        return out;
      }

      if (kind == kind_e::other) {
        out.decision = decision_e::execute;
        resolve_loop(out.release);
        return out;
      }

      // ordered：已經被已執行的水位蓋過去＝逾時跳過缺號之後才到，不可以
      // 倒著執行。例外是放開事件：按下可能已經被當遺失跳過（或同一個鍵
      // 之後更新的按下已經執行），放開晚到仍要執行，寧可多放開、不可卡住。
      // 放開也不推水位（seq 比水位還小），只把本次 seq 放進 release 清單
      // 按到的順序執行；同一個 seq 的第二份會在上面的 duplicate 判斷丟掉。
      if (passed_watermark(seq)) {
        if (late == late_e::execute || (late == late_e::newest_of_source && newer_than_source(source, seq))) {
          note_source(source, seq);
          count_first(via);
          out.decision = decision_e::execute;
          out.release.push_back(seq);
          return out;
        }
        counters_.stale_drop++;
        out.decision = decision_e::drop_stale;
        resolve_loop(out.release);
        return out;
      }

      buffered_.push_back({seq, now_us, kind, source});
      count_first(via);
      resolve_loop(out.release);
      out.decision = contains(out.release, seq) ? decision_e::execute : decision_e::buffered;

      // 緩衝上限：超過就跳過最前面的缺號強制放行（計入 timeout_release）
      while (buffered_.size() > k_max_buffered && buffered_front_index() >= 0) {
        force_release_oldest_gap(out.release);
      }
      if (contains(out.release, seq)) {
        out.decision = decision_e::execute;
      }
      return out;
    }

    /// 逾時放行檢查（沒有新封包到達時由呼叫端的週期路徑呼叫）。回現在該執行的 seq。
    std::vector<std::uint32_t> poll(std::uint64_t now_us) {
      std::vector<std::uint32_t> out;
      poll_locked(now_us, out);
      return out;
    }

    /// §CTRL-REPLAY 已先擋下重複（連解密都沒做）的副本：補計數，不改任何 seq 狀態。
    /// 只有「先前是輸入訊息」的 seq 才計入 dup_drop；偽造的舊 seq 在這裡計到也無害
    /// （只是 log 數字），狀態不會被它推走。
    void note_seen_drop(std::uint32_t seq) {
      if (!started_) {
        return;
      }
      const std::uint32_t behind = newest_ - seq;
      if (behind > 0x80000000u || behind >= k_seen_window) {
        return;  // 比最大的還新（不可能是副本）或比視窗還舊（分不出）
      }
      if (seen_input_[seq % k_seen_window]) {
        counters_.dup_drop++;
      }
    }

    [[nodiscard]] bool has_buffered() const {
      return !buffered_.empty();
    }

    [[nodiscard]] std::size_t buffered_count() const {
      return buffered_.size();
    }

    [[nodiscard]] const counters_t &counters() const {
      return counters_;
    }

    counters_t take_counters() {
      counters_t c = counters_;
      counters_ = {};
      return c;
    }

  private:
    enum class verdict_e { fresh, duplicate, stale };

    /// a 在 b 之後為正、之前為負（uint32 減法再轉 int32，跨 2^32 迴繞也成立）
    static std::int32_t diff(std::uint32_t a, std::uint32_t b) {
      return static_cast<std::int32_t>(a - b);
    }

    static bool contains(const std::vector<std::uint32_t> &v, std::uint32_t seq) {
      return std::find(v.begin(), v.end(), seq) != v.end();
    }

    /// 這個 seq 是不是已經被已執行／已跳過的水位蓋過去（逾時跳過缺號之後
    /// 才到、或比場次第一則還舊）。這種 seq 進緩衝也永遠放不出來（resolve
    /// 只往 contiguous_ 之後走），必須在這裡判定，不可讓它卡在緩衝裡。
    [[nodiscard]] bool passed_watermark(std::uint32_t seq) const {
      if (diff(seq, contiguous_) <= 0) {
        return true;
      }
      return have_ordered_exec_ && diff(seq, last_ordered_exec_) <= 0;
    }

    void count_first(via_e via) {
      if (via == via_e::quic) {
        counters_.quic_first++;
      } else {
        counters_.enet_first++;
      }
    }

    /// 只讀判斷（與 control_replay_window.h 的 window_t::check 同一規則）
    [[nodiscard]] verdict_e check(std::uint32_t seq) const {
      if (!started_) {
        return verdict_e::fresh;
      }
      const std::uint32_t behind = newest_ - seq;
      if (behind > 0x80000000u) {
        return verdict_e::fresh;  // 比目前最大的還新
      }
      if (behind >= k_seen_window) {
        return verdict_e::stale;
      }
      return seen_[seq % k_seen_window] ? verdict_e::duplicate : verdict_e::fresh;
    }

    /// 認證成功之後才呼叫：記下這個 seq，並把視窗往前移（同 §CTRL-REPLAY 的 mark）
    void mark_seen(std::uint32_t seq, bool is_input) {
      if (!started_) {
        started_ = true;
        newest_ = seq;
        seen_.reset();
        seen_input_.reset();
        seen_[seq % k_seen_window] = true;
        if (is_input) {
          seen_input_[seq % k_seen_window] = true;
        }
        contiguous_ = seq - 1;  // 第一則之前的不等（場次剛開始，沒有缺號要等）
        return;
      }
      const std::uint32_t ahead = seq - newest_;
      if (ahead != 0 && ahead < 0x80000000u) {
        if (ahead >= k_seen_window) {
          seen_.reset();
          seen_input_.reset();
        } else {
          for (std::uint32_t s = newest_ + 1; s != seq; ++s) {
            seen_[s % k_seen_window] = false;
            seen_input_[s % k_seen_window] = false;
          }
        }
        newest_ = seq;
      }
      seen_[seq % k_seen_window] = true;
      if (is_input) {
        seen_input_[seq % k_seen_window] = true;
      }
    }

    [[nodiscard]] int buffered_index_of(std::uint32_t seq) const {
      for (std::size_t i = 0; i < buffered_.size(); ++i) {
        if (buffered_[i].seq == seq) {
          return static_cast<int>(i);
        }
      }
      return -1;
    }

    [[nodiscard]] bool newer_than_source(std::uint32_t source, std::uint32_t seq) const {
      return source == 0 || source >= source_seq_.size() || !source_known_[source] || diff(seq, source_seq_[source]) > 0;
    }

    void note_source(std::uint32_t source, std::uint32_t seq) {
      if (source != 0 && source < source_seq_.size() && newer_than_source(source, seq)) {
        source_seq_[source] = seq;
        source_known_[source] = true;
      }
    }

    /// 沒有東西在等的時候，缺太久的號就放棄：狀態型不等缺號，缺的那一則若永遠不來，
    /// 之後的第一次點擊會為了一個早就該放棄的號白等一次
    void expire_old_gap(std::uint64_t now_us, std::vector<std::uint32_t> &out) {
      if (!buffered_.empty()) {
        return;
      }
      resolve_loop(out);
      if (contiguous_ == newest_) {
        gap_since_us_ = 0;
        return;
      }
      if (gap_since_us_ == 0 || gap_at_ != contiguous_) {
        gap_since_us_ = now_us;
        gap_at_ = contiguous_;
        return;
      }
      if (now_us >= gap_since_us_ && now_us - gap_since_us_ >= k_hold_us) {
        contiguous_ = newest_;  // 緩衝是空的：已到的都執行過了，缺的都放棄
        gap_since_us_ = 0;
      }
    }

    /// 緩衝中排在最前面的（離 contiguous_ 最近、方向在之後的那則）
    [[nodiscard]] int buffered_front_index() const {
      int best = -1;
      std::int32_t best_diff = 0;
      for (std::size_t i = 0; i < buffered_.size(); ++i) {
        const std::int32_t d = diff(buffered_[i].seq, contiguous_);
        if (d > 0 && (best < 0 || d < best_diff)) {
          best = static_cast<int>(i);
          best_diff = d;
        }
      }
      return best;
    }

    /// 把「連續已見」的範圍往前推，順便放行排在範圍頭的緩衝封包（有序事件
    /// 與排在它們後面的狀態型都在同一條緩衝裡），依序加進 out。
    /// 緩衝中的封包也算已見，所以補上缺號的那一則進來時，後面整串會一起放出
    void resolve_loop(std::vector<std::uint32_t> &out) {
      while (started_) {
        const std::uint32_t nxt = contiguous_ + 1;
        const int bi = buffered_index_of(nxt);
        if (bi >= 0) {
          const kind_e buf_kind = buffered_[bi].kind;
          const std::uint32_t buf_source = buffered_[bi].source;
          buffered_.erase(buffered_.begin() + bi);
          out.push_back(nxt);
          note_source(buf_source, nxt);
          contiguous_ = nxt;
          last_ordered_exec_ = nxt;  // 緩衝放行的水位，有序與狀態都算
          have_ordered_exec_ = true;
          if (buf_kind == kind_e::state) {
            newest_state_ = nxt;  // 狀態在真正執行（放行）的這一刻才更新
            have_state_ = true;
          }
          continue;
        }
        // nxt 還沒有真正見過時，它的 bit 可能是一個視窗週期以前的紀錄：
        // 只信「不大於目前最大 seq」的
        if (diff(nxt, newest_) <= 0 && seen_[nxt % k_seen_window]) {
          contiguous_ = nxt;
          continue;
        }
        break;
      }
    }

    /// 跳過最前面那個缺號（把連續範圍推到緩衝最前面那則的上一號），放行後面的
    void skip_gap_to_buffered_front(std::vector<std::uint32_t> &out) {
      const int fi = buffered_front_index();
      if (fi < 0) {
        return;
      }
      contiguous_ = buffered_[fi].seq - 1;
      const std::size_t before = out.size();
      resolve_loop(out);
      counters_.timeout_release += static_cast<std::uint64_t>(out.size() - before);
    }

    void force_release_oldest_gap(std::vector<std::uint32_t> &out) {
      skip_gap_to_buffered_front(out);
    }

    void poll_locked(std::uint64_t now_us, std::vector<std::uint32_t> &out) {
      while (!buffered_.empty()) {
        bool expired = false;
        for (const auto &b : buffered_) {
          if (now_us >= b.arrival_us && now_us - b.arrival_us >= k_hold_us) {
            expired = true;
            break;
          }
        }
        if (!expired) {
          break;
        }
        if (buffered_front_index() < 0) {
          break;  // 已被水位蓋過去的殘留項不該進緩衝；就算有也不可在這裡空轉
        }
        skip_gap_to_buffered_front(out);
      }
    }

    bool started_ = false;
    std::uint32_t newest_ = 0;       ///< 認證收過的最大 seq
    std::uint32_t contiguous_ = 0;   ///< 連續已見（或已跳過）的範圍上界
    std::bitset<k_seen_window> seen_;
    std::bitset<k_seen_window> seen_input_;  ///< seen_ 中哪些是輸入（補計數用）
    bool have_state_ = false;
    std::uint32_t newest_state_ = 0;  ///< 已執行的最大狀態 seq
    bool have_ordered_exec_ = false;
    std::uint32_t last_ordered_exec_ = 0;  ///< 緩衝放行的最後一則 seq（有序與狀態皆計）

    struct buffered_t {
      std::uint32_t seq;
      std::uint64_t arrival_us;
      kind_e kind = kind_e::ordered;  ///< 放行時才知道要不要更新 newest_state_
      std::uint32_t source = 0;       ///< 0＝不分來源；手把是編號＋1
    };
    std::vector<buffered_t> buffered_;
    std::uint64_t gap_since_us_ = 0;   ///< 目前最前面那個缺號從何時開始缺（0＝沒有缺號）
    std::uint32_t gap_at_ = 0;
    std::array<std::uint32_t, 33> source_seq_ {};  ///< 各來源已執行的最大 seq
    std::bitset<33> source_known_;
    counters_t counters_;
  };

}  // namespace input_dup
