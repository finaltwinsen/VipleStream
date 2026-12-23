/**
 * @file src/platform/windows/proc_list_win.h
 * @brief §REVIEW-1224 P11-8：用最便宜的查詢列出「行程編號＋執行檔名稱」（不含 Windows 標頭，單元測試直接 include）。
 *
 * VR 的常駐檢查每 2 秒要看一次有沒有某幾個行程在跑。Toolhelp 的快照會把每個行程的執行緒清單也收一份，
 * 四百多個行程要將近 30 毫秒的 CPU，閒置的主機因此一直有 1% 多的單核負載。
 * NtQuerySystemInformation 只要名稱時便宜得多，依序試：
 *   1. 類別 252（SystemBasicProcessInformation，Windows 11 24H2 起）：只有編號、父行程與名稱。
 *   2. 類別 5（SystemProcessInformation，所有版本）：和 Toolhelp 內部查的是同一份，但省掉複製成快照與逐筆取出。
 *   3. 都不行才由呼叫端用 Toolhelp。
 * 這兩個類別不在公開文件的保證範圍內，所以每一筆都檢查邊界，也確認清單裡找得到自己；對不上就當作不能用、改走下一個。
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <string_view>
#include <vector>

namespace platf::proclist {
  static_assert(sizeof(void *) == 8, "the record layouts below are the 64-bit ones");

  enum class method_e : int {
    basic,  ///< 類別 252
    full,  ///< 類別 5
    toolhelp,  ///< 兩個類別都不能用
  };

  /// 一筆紀錄裡要讀的欄位在哪（64 位元）
  struct layout_t {
    unsigned info_class;
    std::size_t record;  ///< 固定欄位至少要這麼長
    std::size_t pid;  ///< HANDLE UniqueProcessId
    std::size_t name;  ///< UNICODE_STRING ImageName（USHORT 長度、USHORT 容量、4 位元組對齊、指標）
  };

  constexpr layout_t layout_of(method_e m) {
    return m == method_e::basic ? layout_t {252, 48, 8, 32} : layout_t {5, 256, 80, 56};
  }

  constexpr std::int32_t k_length_mismatch = static_cast<std::int32_t>(0xC0000004);

  namespace detail {
    template<class T>
    T load(const std::byte *p) {
      T v;
      std::memcpy(&v, p, sizeof(v));
      return v;
    }
  }  // namespace detail

  /**
   * @brief 走訪一份查回來的清單。
   * @param f `void(std::uint32_t pid, std::wstring_view name)`；名稱沒有結尾的 0，閒置行程的名稱是空的
   * @return 整份都讀得通才是 true；格式對不上（邊界外的位移或名稱）時 false，已經走過的紀錄可能呼叫過 f
   */
  template<class F>
  bool walk(const std::byte *buf, std::size_t size, const layout_t &layout, F &&f) {
    std::size_t at = 0;
    for (;;) {
      if (size < layout.record || at > size - layout.record) {
        return false;
      }
      const auto *rec = buf + at;
      const auto next = detail::load<std::uint32_t>(rec);
      const auto pid = detail::load<std::uint64_t>(rec + layout.pid);
      const auto name_bytes = detail::load<std::uint16_t>(rec + layout.name);
      const auto name_at = detail::load<std::uint64_t>(rec + layout.name + 8);

      std::wstring_view name;
      if (name_bytes != 0) {
        const auto base = reinterpret_cast<std::uintptr_t>(buf);
        if (name_bytes % sizeof(char16_t) != 0 || name_at % sizeof(char16_t) != 0 || name_at < base || name_at - base > size || size - (name_at - base) < name_bytes) {
          return false;
        }
        name = {reinterpret_cast<const wchar_t *>(name_at), name_bytes / sizeof(char16_t)};
      }
      if (pid > UINT32_MAX) {
        return false;
      }
      f(static_cast<std::uint32_t>(pid), name);

      if (next == 0) {
        return true;
      }
      if (next < layout.record || next % 8 != 0 || next > size - at) {
        return false;
      }
      at += next;
    }
  }

  /**
   * @brief 查一份清單，記住哪個類別能用。可以多條執行緒同時用（緩衝區是呼叫端自己的）。
   */
  class source_t {
  public:
    struct list_t {
      std::vector<std::uint64_t> buf;  ///< 8 位元組對齊
      std::size_t size = 0;
      method_e method = method_e::toolhelp;

      template<class F>
      void for_each(F &&f) const {
        walk(reinterpret_cast<const std::byte *>(buf.data()), size, layout_of(method), f);
      }
    };

    /**
     * @param query `std::int32_t(unsigned 類別, void *緩衝區, std::uint32_t 大小, std::uint32_t &需要或寫入的大小)`，回傳 NTSTATUS
     * @param self_pid 自己的行程編號
     * @return true＝out 可以走訪；false＝呼叫端用 Toolhelp
     */
    template<class Query>
    bool query(Query &&query_fn, std::uint32_t self_pid, list_t &out) {
      for (auto m = method_.load(std::memory_order_relaxed); m != method_e::toolhelp; m = next(m)) {
        switch (try_one(m, query_fn, self_pid, out)) {
          case result_e::ok:
            return true;
          case result_e::unusable: {
            // 這個 Windows 上不會好：以後直接從下一個開始。別的執行緒可能已經記到更後面，不要往回改
            auto expected = m;
            method_.compare_exchange_strong(expected, next(m), std::memory_order_relaxed);
            break;
          }
          case result_e::transient:
            break;  // 只有這一次改用下一個
        }
      }
      out.method = method_e::toolhelp;
      return false;
    }

    /// 下一次會從哪個開始
    [[nodiscard]] method_e preferred() const {
      return method_.load(std::memory_order_relaxed);
    }

  private:
    enum class result_e {
      ok,
      unusable,
      transient,
    };

    static constexpr std::size_t k_first_bytes = 64 * 1024;
    static constexpr std::size_t k_slack_bytes = 16 * 1024;  ///< 兩次呼叫之間多出來的行程
    static constexpr std::size_t k_max_bytes = 16 * 1024 * 1024;
    static constexpr int k_attempts = 5;

    static constexpr method_e next(method_e m) {
      return m == method_e::basic ? method_e::full : method_e::toolhelp;
    }

    template<class Query>
    result_e try_one(method_e m, Query &query_fn, std::uint32_t self_pid, list_t &out) {
      const auto layout = layout_of(m);
      auto &hint = hint_[static_cast<int>(m)];
      std::size_t want = std::max(hint.load(std::memory_order_relaxed), k_first_bytes);
      for (int i = 0; i < k_attempts; ++i) {
        want = std::min(want, k_max_bytes);
        try {
          out.buf.resize((want + 7) / 8);
        } catch (const std::bad_alloc &) {
          return result_e::transient;
        }
        const auto bytes = out.buf.size() * 8;
        std::uint32_t got = 0;
        const auto status = query_fn(layout.info_class, out.buf.data(), static_cast<std::uint32_t>(bytes), got);
        if (status == k_length_mismatch) {
          if (bytes >= k_max_bytes) {
            return result_e::transient;
          }
          want = std::max<std::size_t>(got, bytes) + k_slack_bytes;
          continue;
        }
        // 系統資源一時不足（STATUS_INSUFFICIENT_RESOURCES、STATUS_NO_MEMORY）不代表這個類別不能用：只有這一次改用下一個
        if (status == static_cast<std::int32_t>(0xC000009A) || status == static_cast<std::int32_t>(0xC0000017)) {
          return result_e::transient;
        }
        if (status < 0) {
          return result_e::unusable;
        }
        hint.store(bytes, std::memory_order_relaxed);
        out.size = std::min<std::size_t>(got, bytes);
        out.method = m;
        bool found_self = false;
        const bool readable = walk(reinterpret_cast<const std::byte *>(out.buf.data()), out.size, layout, [&](std::uint32_t pid, std::wstring_view name) {
          found_self = found_self || (pid == self_pid && !name.empty());
        });
        return readable && found_self ? result_e::ok : result_e::unusable;
      }
      return result_e::transient;
    }

    std::atomic<method_e> method_ {method_e::basic};
    std::atomic<std::size_t> hint_[2] {};
  };
}  // namespace platf::proclist
