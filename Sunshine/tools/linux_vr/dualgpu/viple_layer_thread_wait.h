// SPDX-License-Identifier: GPL-3.0-only
// §THREAD-WAIT：每條應用程式執行緒在等什麼（純邏輯，不依賴 Vulkan；只需要標準標頭）。
//
// 表是固定的 32 格專用列加最後一格 other（超過 32 條執行緒都記到 other），
// 每一列 × 每一種等待：累計奈秒、次數、單次最大值，全部是 relaxed 原子累加。
// 執行緒第一次用到時以原子序號佔一格（格子不回收，和 §DUAL-WD 的 WdSlot 同一原則）。
//
// 分兩層互斥，各自計時、可以重疊：
//   外層 API（Submit／Present／Fence／Sem／Query／Acquire／Idle／Map）：巢狀時只算最外層那一種。
//   內層原因（Lock／Bq／WaitB）：巢狀時只算最外層那一種。
// 所以「Submit 6 ms 裡有 2 ms 在等外層鎖」會同時出現在 submit 與 lock 兩格，這是刻意的。
// 深度計數放在列裡（只有自己那條執行緒讀寫專用列；other 列是多條執行緒共用，
// 深度共用時只盡力而為：用原子計數不會壞格子，但並行巢狀時可能少算外層以外的部分）。
//
// 熱路徑的預算：啟用時兩次 now_ns、一次表查詢（TLS 指標加 owner 比對）、
// 深度原子加一與最後的累加；不拿鎖、不配置記憶體。關閉時只讀一個 enabled 布林。
// TLS 只新增一個指標大小的 thread_local（指向自己那一列）：Linux 的 layer 用 dlopen
// 載入、TLS 是 initial-exec，額度只有約 1 KB，不可以放陣列。
// 本表沒有需要等人的解構子（目的地陣列與原子欄位都是 trivial 的）。
//
// 使用方式：全域只有一張表（layer 在 viple_layer.cpp 用函式靜態建一張、
// 以 rptime_cfg() 的結果決定 enabled），Table 物件必須活得比用它的執行緒久——
// TLS 指標靠列裡的 owner 回指辨認是不是同一張表，表销毁後舊列就不能再碰。
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace viple_dual_thread_wait {

  inline constexpr int kMaxThreads = 32;              // 專用列的條數
  inline constexpr int kOtherSlot = kMaxThreads;      // 超過 32 條都記到這格
  inline constexpr int kSlots = kMaxThreads + 1;      // 含 other 的總列數

  enum class Kind : uint8_t {
    Submit = 0,  // vkQueueSubmit／vkQueueSubmit2
    Present,     // vkQueuePresentKHR
    Fence,       // vkWaitForFences
    Sem,         // vkWaitSemaphores
    Query,       // vkGetQueryPoolResults（見 ScopedQuery）
    Acquire,     // vkAcquireNextImage(2)KHR
    Idle,        // vkQueueWaitIdle／vkDeviceWaitIdle
    Map,         // vkMapMemory 家族（Map／Unmap／Flush／Invalidate）
    Lock,        // 內：等 g.mu 外層鎖（DevMu::lock_outer）
    Bq,          // 內：等第二張卡錄製佇列（Bq::wait）
    WaitB,       // 內：等第二張卡做完（s1b_wait_b／s1b_drain_b）
    Count,
  };
  inline constexpr int kKindCount = static_cast<int>(Kind::Count);

  inline constexpr bool is_inside(Kind k) {
    return k == Kind::Lock || k == Kind::Bq || k == Kind::WaitB;
  }
  inline constexpr bool is_outer(Kind k) {
    return k != Kind::Count && !is_inside(k);
  }

  inline constexpr const char *kind_name(Kind k) {
    switch (k) {
      case Kind::Submit: return "submit";
      case Kind::Present: return "present";
      case Kind::Fence: return "fence";
      case Kind::Sem: return "sem";
      case Kind::Query: return "query";
      case Kind::Acquire: return "acquire";
      case Kind::Idle: return "idle";
      case Kind::Map: return "map";
      case Kind::Lock: return "lock";
      case Kind::Bq: return "bq";
      case Kind::WaitB: return "waitB";
      case Kind::Count: return "?";
    }
    return "?";
  }

  class Table;
  class ScopedWait;
  class ScopedQuery;

  struct Cell {
    std::atomic<uint64_t> ns {0};
    std::atomic<uint64_t> count {0};
    std::atomic<uint64_t> max_ns {0};
  };

  struct alignas(64) Row {
    std::atomic<Table *> owner {nullptr};    // 這一列屬於哪張表（TLS 辨認用）
    std::atomic<long> tid {0};               // other 列是 0；專用列在第一次佔格時寫
    std::atomic<int> outer_depth {0};        // 外層 API 巢狀深度
    std::atomic<int> inside_depth {0};       // 內層原因巢狀深度
    std::array<Cell, kKindCount> cells {};
    std::atomic<uint64_t> query_calls {0};   // vkGetQueryPoolResults 全部呼叫次數
    std::atomic<uint64_t> query_notready {0};  // 其中不帶 WAIT、回 NOT_READY 的次數
  };

  // 這個執行緒在（唯一那張）表裡的列。全行程只此一個 thread_local：一個指標。
  inline thread_local Row *t_cur_row = nullptr;

  class Table {
   public:
    using ClockFn = uint64_t (*)();
    using TidFn = long (*)();

    Table() : Table(nullptr, nullptr, false) {}
    Table(ClockFn clock, TidFn tid, bool enabled) : clock_(clock), tid_fn_(tid), enabled_(enabled) {}
    Table(const Table &) = delete;
    Table &operator=(const Table &) = delete;

    bool enabled() const { return enabled_.load(std::memory_order_relaxed); }
    void set_enabled(bool v) { enabled_.store(v, std::memory_order_relaxed); }

    uint64_t now_ns() const { return clock_ ? clock_() : 0; }
    long tid_now() const { return tid_fn_ ? tid_fn_() : 0; }

    /// 佔格數（不回收；other 列不計進專用列的序號之外，序號只增不減）
    int allocated_slots() const { return next_slot_.load(std::memory_order_relaxed); }

    /// 這條執行緒的列：第一次呼叫用原子序號佔專用列，32 之後都回 other 列
    Row *me() {
      Row *r = t_cur_row;
      if (r && r->owner.load(std::memory_order_relaxed) == this) return r;
      const int i = next_slot_.fetch_add(1, std::memory_order_relaxed);
      r = (i >= 0 && i < kMaxThreads) ? &rows_[(size_t) i] : &rows_[(size_t) kOtherSlot];
      if (i >= 0 && i < kMaxThreads) r->tid.store(tid_now(), std::memory_order_relaxed);
      r->owner.store(this, std::memory_order_relaxed);
      t_cur_row = r;
      return r;
    }

    int slot_of(const Row *r) const {
      if (!r) return -1;
      const auto *p = rows_.data();
      if (r < p || r >= p + kSlots) return -1;
      return (int) (r - p);
    }

    /// 直接把一段已知時間記到某一格（給 DevMu::lock_outer 這種「函式內量測」用）：
    /// 同一層已經有人在量（深度大於 0）就不記，只算最外層那一段
    void add_to_row(Row *r, Kind kind, uint64_t ns) {
      if (!r || !enabled() || kind == Kind::Count) return;
      const int depth = is_inside(kind) ? r->inside_depth.load(std::memory_order_relaxed) : r->outer_depth.load(std::memory_order_relaxed);
      if (depth > 0) return;
      commit_cell(r, kind, ns);
    }

    void add(Kind kind, uint64_t ns) {
      if (!enabled()) return;
      add_to_row(me(), kind, ns);
    }

    struct RowData {
      int slot = -1;
      bool other = false;
      long tid = 0;
      struct CellData {
        uint64_t ns = 0;
        uint64_t count = 0;
        uint64_t max_ns = 0;
      };
      std::array<CellData, kKindCount> cells {};
      uint64_t query_calls = 0;
      uint64_t query_notready = 0;

      uint64_t ns_of(Kind k) const { return cells[(size_t) k].ns; }
      uint64_t count_of(Kind k) const { return cells[(size_t) k].count; }
      uint64_t outer_ns() const {
        uint64_t s = 0;
        for (int i = 0; i <= (int) Kind::Map; i++) s += cells[(size_t) i].ns;
        return s;
      }
      uint64_t inside_ns() const {
        uint64_t s = 0;
        for (int i = (int) Kind::Lock; i < kKindCount; i++) s += cells[(size_t) i].ns;
        return s;
      }
      /// 全部格子的總和（兩層重疊的部分會算兩次：外層總時間加內層子時間）
      uint64_t total_ns() const { return outer_ns() + inside_ns(); }
    };

    struct Snapshot {
      std::array<RowData, kSlots> rows {};
    };

    Snapshot snapshot() const {
      Snapshot s;
      for (int i = 0; i < kSlots; i++) {
        const Row &r = rows_[(size_t) i];
        RowData &o = s.rows[(size_t) i];
        o.slot = i;
        o.other = (i == kOtherSlot);
        o.tid = (i == kOtherSlot) ? 0 : r.tid.load(std::memory_order_relaxed);
        for (int k = 0; k < kKindCount; k++) {
          o.cells[(size_t) k].ns = r.cells[(size_t) k].ns.load(std::memory_order_relaxed);
          o.cells[(size_t) k].count = r.cells[(size_t) k].count.load(std::memory_order_relaxed);
          o.cells[(size_t) k].max_ns = r.cells[(size_t) k].max_ns.load(std::memory_order_relaxed);
        }
        o.query_calls = r.query_calls.load(std::memory_order_relaxed);
        o.query_notready = r.query_notready.load(std::memory_order_relaxed);
      }
      return s;
    }

   private:
    friend class ScopedWait;
    friend class ScopedQuery;

    void commit_cell(Row *r, Kind kind, uint64_t ns) {
      Cell &c = r->cells[(size_t) kind];
      c.ns.fetch_add(ns, std::memory_order_relaxed);
      c.count.fetch_add(1, std::memory_order_relaxed);
      uint64_t cur = c.max_ns.load(std::memory_order_relaxed);
      while (ns > cur && !c.max_ns.compare_exchange_weak(cur, ns, std::memory_order_relaxed, std::memory_order_relaxed)) {
      }
    }

    ClockFn clock_ = nullptr;
    TidFn tid_fn_ = nullptr;
    std::atomic<bool> enabled_ {false};
    std::atomic<int> next_slot_ {0};
    std::array<Row, (size_t) kSlots> rows_ {};
  };

  /// 兩次快照相減（同一列對同一列；負數夾成 0）。max_ns 沒有「視窗最大值」的減法意義，
  /// 直接取後一側的累計最大值（窗內的單次最大值不大於它，但不保證等於它）。
  inline Table::Snapshot diff_snapshots(const Table::Snapshot &a, const Table::Snapshot &b) {
    Table::Snapshot d;
    auto sub = [](uint64_t x, uint64_t y) { return y >= x ? y - x : 0; };
    for (int i = 0; i < kSlots; i++) {
      const auto &ra = a.rows[(size_t) i];
      const auto &rb = b.rows[(size_t) i];
      auto &o = d.rows[(size_t) i];
      o.slot = rb.slot;
      o.other = rb.other;
      o.tid = rb.tid ? rb.tid : ra.tid;
      for (int k = 0; k < kKindCount; k++) {
        o.cells[(size_t) k].ns = sub(ra.cells[(size_t) k].ns, rb.cells[(size_t) k].ns);
        o.cells[(size_t) k].count = sub(ra.cells[(size_t) k].count, rb.cells[(size_t) k].count);
        o.cells[(size_t) k].max_ns = rb.cells[(size_t) k].max_ns;
      }
      o.query_calls = sub(ra.query_calls, rb.query_calls);
      o.query_notready = sub(ra.query_notready, rb.query_notready);
    }
    return d;
  }

  /// 全部列依總等待時間大到小排（同分照列號小到大，結果穩定）；取前幾名由呼叫端決定
  inline std::array<int, kSlots> sorted_slots_by_total(const Table::Snapshot &d) {
    std::array<int, kSlots> idx {};
    for (int i = 0; i < kSlots; i++) idx[(size_t) i] = i;
    std::sort(idx.begin(), idx.end(), [&d](int a, int b) {
      const uint64_t ta = d.rows[(size_t) a].total_ns(), tb = d.rows[(size_t) b].total_ns();
      if (ta != tb) return ta > tb;
      return a < b;
    });
    return idx;
  }

  /// RAII 計時一段等待。同一層巢狀時只算最外層；enabled 關閉時建構只讀一個布林，
  /// 不查表、不取時間（析構也什麼都不做）
  class ScopedWait {
   public:
    ScopedWait(Kind kind, Table &table) : table_(&table), kind_(kind) {
      if (kind_ == Kind::Count || !table_->enabled()) return;
      row_ = table_->me();
      std::atomic<int> &depth = is_inside(kind_) ? row_->inside_depth : row_->outer_depth;
      if (depth.fetch_add(1, std::memory_order_relaxed) != 0) return;  // 巢狀：只算最外層
      active_ = true;
      t0_ = table_->now_ns();
    }
    ScopedWait(const ScopedWait &) = delete;
    ScopedWait &operator=(const ScopedWait &) = delete;
    ~ScopedWait() {
      if (!row_) return;
      std::atomic<int> &depth = is_inside(kind_) ? row_->inside_depth : row_->outer_depth;
      const int prev = depth.fetch_sub(1, std::memory_order_relaxed);
      if (active_ && prev == 1) {
        const uint64_t now = table_->now_ns();
        table_->commit_cell(row_, kind_, now >= t0_ ? now - t0_ : 0);
      }
    }

   private:
    Table *table_ = nullptr;
    Row *row_ = nullptr;
    Kind kind_ = Kind::Count;
    uint64_t t0_ = 0;
    bool active_ = false;
  };

  /// vkGetQueryPoolResults 專用：帶 WAIT 的呼叫、或 layer 在裡面開始等第二張卡
  /// （promote）才把時間記到 Query 格；不帶 WAIT 也沒等到 B 的就只記呼叫次數，
  /// 並在回 NOT_READY 時另記一筆 notready（finish 的第二個參數）。
  /// 巢狀在另一種外層 API 裡時整段不記（外層互斥，和 ScopedWait 同一規則）
  class ScopedQuery {
   public:
    ScopedQuery(Table &table, bool wait_flag) : table_(&table), timed_(wait_flag) {
      if (!table_->enabled()) return;
      row_ = table_->me();
      if (row_->outer_depth.fetch_add(1, std::memory_order_relaxed) != 0) return;  // 巢狀在別的外層裡
      active_ = true;
      if (timed_) t0_ = table_->now_ns();
    }
    ScopedQuery(const ScopedQuery &) = delete;
    ScopedQuery &operator=(const ScopedQuery &) = delete;

    /// layer 在裡面等第二張卡了：從這一刻起算 Query 的時間，前面的輪詢不算
    void promote() {
      if (active_ && !timed_) {
        timed_ = true;
        t0_ = table_->now_ns();
      }
    }

    /// 回傳值原樣遞出去，順手記下這一筆是不是 NOT_READY
    template <class R>
    R finish(R r, bool not_ready) {
      not_ready_ = not_ready;
      return r;
    }

    ~ScopedQuery() {
      if (!row_) return;
      const int prev = row_->outer_depth.fetch_sub(1, std::memory_order_relaxed);
      if (!active_ || prev != 1) return;
      if (timed_) {
        const uint64_t now = table_->now_ns();
        table_->commit_cell(row_, Kind::Query, now >= t0_ ? now - t0_ : 0);
      } else if (not_ready_) {
        row_->query_notready.fetch_add(1, std::memory_order_relaxed);
      }
      row_->query_calls.fetch_add(1, std::memory_order_relaxed);
    }

   private:
    Table *table_ = nullptr;
    Row *row_ = nullptr;
    uint64_t t0_ = 0;
    bool timed_ = false;
    bool active_ = false;
    bool not_ready_ = false;
  };

}  // namespace viple_dual_thread_wait
