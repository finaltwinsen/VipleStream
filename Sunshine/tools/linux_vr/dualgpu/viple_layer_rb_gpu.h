// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-READBACK：GPU 寫過的內容改由顯示卡抄到暫存、再從暫存讀回（純邏輯，不依賴 Vulkan）。
// 這個標頭放可以獨立測試的部分：範圍合併、暫存環的配置與回收、抄寫範圍切塊、
// 舊快照的切除，以及影子／last 的位元組融合規則。
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

namespace viple_dual_rb {

  /// 整筆送出要讀的量小於這個值時直接走 CPU，不值得多錄一段命令。
  inline constexpr uint64_t kMinStageBytes = 4096;
  /// 每張卡的暫存環有幾個槽、每個槽多大（HOST_VISIBLE｜HOST_CACHED）。
  inline constexpr uint32_t kSlotCount = 8;
  inline constexpr uint64_t kSlotBytes = 1ull << 20;
  /// vkCmdCopyBuffer 的位移與長度對齊（保守用 4 位元組；整合端會把範圍往外對齊）。
  inline constexpr uint64_t kCopyAlign = 4;

  enum class Fallback : uint8_t {
    None = 0,
    Disabled,    ///< VIPLE_MIRROR_RB_GPU=0
    Cached,      ///< 記憶體本來就 HOST_CACHED，CPU 讀即可
    Small,       ///< 整筆送出要讀的量太小
    NoBuffer,    ///< 找不到涵蓋範圍的應用程式 buffer，別名 buffer 也建不出來
    Dedicated,   ///< 找不到應用程式 buffer，而記憶體是 dedicated allocation，不能別名
    NoTransfer,  ///< 佇列沒有 transfer 能力，或 layer 沒有 copy／barrier 進入點
    RingFull,    ///< 暫存環的空槽不夠
    AllocFail,   ///< 暫存 buffer／記憶體配置失敗
    RecordFail,  ///< layer 自己的 command buffer 錄製失敗
    Unaligned,   ///< 範圍往 4 位元組對齊後超出 buffer／記憶體
    Count
  };

  inline const char *fallback_name(Fallback f) {
    switch (f) {
      case Fallback::None: return "none";
      case Fallback::Disabled: return "disabled";
      case Fallback::Cached: return "cached";
      case Fallback::Small: return "small";
      case Fallback::NoBuffer: return "no_buffer";
      case Fallback::Dedicated: return "dedicated";
      case Fallback::NoTransfer: return "no_transfer";
      case Fallback::RingFull: return "ring_full";
      case Fallback::AllocFail: return "alloc_fail";
      case Fallback::RecordFail: return "record_fail";
      case Fallback::Unaligned: return "unaligned";
      case Fallback::Count: break;
    }
    return "?";
  }

  /// 一個要由 GPU 抄進暫存的記憶體範圍。src／src_base 是不透明的來源 buffer 鍵與它綁在記憶體上的位移；
  /// 只有同一個 mem、同一個來源與位移的相鄰範圍才合併（不同 buffer 不能合成一段 copy）。
  struct CopyRange {
    uint64_t mem = 0;
    uint64_t off = 0;
    uint64_t size = 0;
    uint64_t src = 0;
    uint64_t src_base = 0;
  };

  struct CopyPiece {
    uint64_t mem = 0;
    uint64_t off = 0;       ///< 記憶體內的位元組位移
    uint64_t size = 0;
    uint64_t src = 0;
    uint64_t src_base = 0;
    uint32_t local_slot = 0;  ///< plan 內的槽編號（0..slots_used-1），整合端再對到實體槽
    uint64_t slot_off = 0;    ///< 暫存槽 buffer 內的位移
  };

  inline uint64_t piece_src_off(const CopyPiece &p) { return p.off >= p.src_base ? p.off - p.src_base : 0; }

  /// 把範圍排序、合併同來源且重疊或相鄰的段。輸出依 (mem, off) 排序。
  inline void merge_ranges(std::vector<CopyRange> &v) {
    std::sort(v.begin(), v.end(), [](const CopyRange &a, const CopyRange &b) {
      if (a.mem != b.mem) return a.mem < b.mem;
      if (a.off != b.off) return a.off < b.off;
      if (a.src != b.src) return a.src < b.src;
      if (a.src_base != b.src_base) return a.src_base < b.src_base;
      return a.size < b.size;
    });
    std::vector<CopyRange> o;
    o.reserve(v.size());
    for (const CopyRange &r : v) {
      if (r.size == 0) continue;
      if (!o.empty()) {
        CopyRange &last = o.back();
        if (last.mem == r.mem && last.src == r.src && last.src_base == r.src_base && r.off <= last.off + last.size) {
          const uint64_t end = std::max(last.off + last.size, r.off + r.size);
          last.size = end - last.off;
          continue;
        }
      }
      o.push_back(r);
    }
    v.swap(o);
  }

  /// 把 [off, off+size) 往外對齊到 kCopyAlign。回傳 false＝已經超出 limit 或溢位（要退回 CPU）。
  /// lo 會落在 limit 前、hi 不超過 limit；不能對齊的範圍不硬做。
  inline bool align_range(uint64_t off, uint64_t size, uint64_t limit, uint64_t &lo, uint64_t &hi) {
    if (size == 0 || off > limit || size > limit - off) return false;
    lo = off / kCopyAlign * kCopyAlign;
    const uint64_t end = off + size;
    hi = (end + (kCopyAlign - 1)) / kCopyAlign * kCopyAlign;
    if (hi < end || hi > limit || hi <= lo) return false;
    return true;
  }

  struct CopyPlan {
    bool ok = false;
    Fallback why = Fallback::None;
    uint32_t slots_used = 0;
    std::vector<CopyPiece> pieces;
  };

  /// 把範圍合併後盡量塞進 max_slots 個 slot_bytes 的槽；一個範圍可以跨槽切成多塊。
  /// 空間不夠回 ok=false、why=RingFull（呼叫端整筆退回 CPU）。
  inline CopyPlan plan_copies(std::vector<CopyRange> v, uint64_t slot_bytes = kSlotBytes, uint32_t max_slots = kSlotCount) {
    CopyPlan out;
    merge_ranges(v);
    if (v.empty()) {
      out.ok = true;
      return out;
    }
    if (slot_bytes == 0 || max_slots == 0) {
      out.why = Fallback::RingFull;
      return out;
    }
    uint32_t slot = 0;
    uint64_t used = 0;
    for (const CopyRange &r : v) {
      uint64_t done = 0;
      while (done < r.size) {
        if (used >= slot_bytes) {
          slot++;
          used = 0;
        }
        if (slot >= max_slots) {
          out.pieces.clear();
          out.why = Fallback::RingFull;
          return out;
        }
        const uint64_t n = std::min<uint64_t>(r.size - done, slot_bytes - used);
        CopyPiece p;
        p.mem = r.mem;
        p.off = r.off + done;
        p.size = n;
        p.src = r.src;
        p.src_base = r.src_base;
        p.local_slot = slot;
        p.slot_off = used;
        out.pieces.push_back(p);
        used += n;
        done += n;
      }
    }
    out.slots_used = slot + (used > 0 ? 1u : 0u);
    out.ok = true;
    return out;
  }

  /// 暫存槽的佔用表：owner 為 0 表示空閒，否則是一次送出的 token（整合端用提交序號）。
  /// 回收不要求照配置順序：後面那筆先做完先還、前面那筆晚做完再還都可以。
  class Ring {
   public:
    explicit Ring(uint32_t n = kSlotCount) : owner_(n, 0), next_(0) {}

    uint32_t count() const { return static_cast<uint32_t>(owner_.size()); }
    bool is_free(uint32_t i) const { return i < owner_.size() && owner_[i] == 0; }
    uint32_t free_count() const {
      uint32_t n = 0;
      for (uint64_t o : owner_) n += o == 0 ? 1u : 0u;
      return n;
    }
    uint32_t owned_by(uint64_t token) const {
      uint32_t n = 0;
      for (uint64_t o : owner_) n += o == token && token != 0 ? 1u : 0u;
      return n;
    }

    /// 一次要 need 個槽；不夠就完全不動既有佔用。成功回傳的 out 是實體槽編號（與 plan 的 local_slot 對應）。
    bool reserve(uint64_t token, uint32_t need, std::vector<uint32_t> &out) {
      out.clear();
      if (need == 0) return true;
      if (token == 0 || need > free_count() || owner_.empty()) return false;
      std::vector<uint32_t> got;
      got.reserve(need);
      for (uint32_t k = 0; k < owner_.size() && got.size() < need; k++) {
        const uint32_t i = static_cast<uint32_t>((next_ + k) % owner_.size());
        if (owner_[i] == 0) got.push_back(i);
      }
      if (got.size() < need) return false;
      for (uint32_t i : got) owner_[i] = token;
      next_ = static_cast<uint32_t>((got.back() + 1) % owner_.size());
      out.swap(got);
      return true;
    }

    /// 釋放 token 的所有槽（可重複呼叫）；回傳釋放了幾個。
    uint32_t release(uint64_t token) {
      if (token == 0) return 0;
      uint32_t n = 0;
      for (uint64_t &o : owner_) {
        if (o == token) {
          o = 0;
          n++;
        }
      }
      return n;
    }

    void reset() {
      std::fill(owner_.begin(), owner_.end(), 0ull);
      next_ = 0;
    }

   private:
    std::vector<uint64_t> owner_;
    uint32_t next_;
  };

  /// 暫存是「那一筆送出做完當時」的快照。[lo,hi) 之後又被更新過（CPU 上傳、查詢結果、比較新的送出已經讀回）就把這段從
  /// 清單切掉：沒有暫存涵蓋的部分由 CPU 讀映射的現值，一定不會比較舊。保持原本的順序。回傳有沒有切到。
  template<class Piece>
  bool cut_pieces(std::vector<Piece> &v, uint64_t mem, uint64_t lo, uint64_t hi) {
    if (lo >= hi) return false;
    bool hit = false;
    for (size_t i = 0; i < v.size();) {
      const uint64_t a = v[i].off, b = v[i].off + v[i].size;
      if (v[i].mem != mem || b <= lo || a >= hi) {
        i++;
        continue;
      }
      hit = true;
      Piece tail = v[i];
      const bool has_head = a < lo, has_tail = b > hi;
      if (has_tail) {
        tail.off = hi;
        tail.size = b - hi;
        tail.slot_off += hi - a;
      }
      if (has_head) {
        v[i].size = lo - a;
        i++;
        if (has_tail) v.insert(v.begin() + (std::ptrdiff_t) i, tail), i++;
      } else if (has_tail) {
        v[i] = tail;
        i++;
      } else {
        v.erase(v.begin() + (std::ptrdiff_t) i);
      }
    }
    return hit;
  }

  /// 讀回時把一段 GPU 內容融合進影子與 last，保留應用程式（CPU）在送出之後改過的位元組。
  /// 跟原來的 s1b_pull 每一塊的規則相同：
  ///   - 這一塊影子與 last 相同（沒有人改過影子）：內容有變才整塊寫進 last 與影子；
  ///   - 兩者不同（應用程式改過影子）：只更新兩邊相同（應用程式沒改）的位元組，其餘不動並計入 kept。
  inline void fuse_block(uint8_t *sh, uint8_t *ls, const uint8_t *src, size_t n, uint64_t *kept = nullptr) {
    if (std::memcmp(sh, ls, n) == 0) {
      if (n < 4096 || std::memcmp(ls, src, n) != 0) {
        std::memcpy(ls, src, n);
        std::memcpy(sh, src, n);
      }
    } else {
      uint64_t k = 0;
      for (size_t i = 0; i < n; i++) {
        if (sh[i] == ls[i]) sh[i] = ls[i] = src[i];
        else k++;
      }
      if (kept) *kept += k;
    }
  }

}  // namespace viple_dual_rb
