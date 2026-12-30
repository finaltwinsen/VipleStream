/**
 * @file src/host_stall.h
 * @brief §HOST-STALL（2026-12-24）：主機各段 40～60 ms 停頓的輕量記錄器（純邏輯，不依賴 Qt／SDL／網路）。
 *
 * 背景：雙顯卡 VR、144 Hz 每場 0～2 次整段停 40～60 ms。既有的 10 秒統計只看得到 p50／p95（50 ms 的單張
 * 尖峰被分位數稀釋）、[VIPLE-BCAST-STALL] 只看單一路徑送出 ≥ 100 ms、各行又沒有逐幀對齊各階段。
 * 這裡在每個影格記下 present→ready→convert→encode→廣播入列→首包→送完的時間點，固定大小環狀緩衝、
 * 熱路徑只寫 atomic、不加鎖、不配置記憶體、不格式化字串；只有相鄰新影格間隔超過 30 ms 且超過 3 個影格週期，
 * 而且 present 時間本身沒有跟著停（排除靜止桌面／遊戲載入）時，才由呼叫端格式化一行 [VIPLE-HOST-STALL]。
 *
 * 判斷（算不算停頓、歸到哪一段）與每場 20 行的上限都在這裡，單元測試直接 include。
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace host_stall {
  using clock = std::chrono::steady_clock;

  /// 相鄰影格間隔至少要超過這麼久才可能是停頓（嚴格大於）
  constexpr std::int64_t k_min_gap_ns = 30'000'000;
  /// 而且還要超過這麼多個影格週期（同時滿足才記；30 fps 的 3 個週期是 100 ms）
  constexpr int k_min_periods = 3;
  /// 每場最多印幾行停頓（場次結束的總數行不計）
  constexpr std::size_t k_max_lines = 20;
  /// 編碼端→廣播端的固定環狀緩衝槽數（144 fps 約 1.8 秒；廣播落後超過一圈就查不到而中斷相鄰鏈）
  constexpr std::size_t k_ring_slots = 256;
  static_assert((k_ring_slots & (k_ring_slots - 1)) == 0, "ring size must be a power of two");

  constexpr std::uint32_t k_flag_new_image = 1u << 0;  ///< 真的 pop 到新影像（重複幀沒有這個旗標）
  constexpr std::uint32_t k_flag_bitrate_changed = 1u << 1;  ///< 這一張編碼前成功套用了碼率調整
  constexpr std::uint32_t k_flag_pose_fallback = 1u << 2;  ///< VR 這一張沒有有效 pose（走 fallback）

  /// 廣播端送出前會把重複幀的 frame_timestamp 補成 ratecontrol_next_frame_start；是不是新影像要看補之前有沒有時間戳
  inline bool new_image_from_packet_timestamp(bool had_timestamp_before_fill) {
    return had_timestamp_before_fill;
  }

  /// 停在哪一段（依 pipeline 順序）
  enum class stage_e: std::uint8_t {
    none,
    capture,    ///< Present→影像可用（驅動 fence／複製／相機佇列等）
    convert,    ///< image convert
    pre_encode, ///< convert 完到 encode() 之間（pose、wave、事件處理）
    encode,     ///< encode() 本身
    queue,      ///< encode 完→廣播執行緒 pop（編碼→廣播佇列等待）
    packetize,  ///< 廣播 pop→首包送出（封包標頭、FEC、前置加密、pace 等待）
    send,       ///< 首包→整張送完（實際送出／阻塞）
  };

  inline const char *stage_name(stage_e stage) {
    switch (stage) {
      case stage_e::capture:
        return "capture";
      case stage_e::convert:
        return "convert";
      case stage_e::pre_encode:
        return "pre_encode";
      case stage_e::encode:
        return "encode";
      case stage_e::queue:
        return "queue";
      case stage_e::packetize:
        return "packetize";
      case stage_e::send:
        return "send";
      default:
        return "none";
    }
  }

  /// steady_clock 時間點換算成單調遞增的奈秒整數
  inline std::int64_t to_ns(clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
  }

  /// >0 的奈秒時間點轉回 time_point；0＝沒有這個時間點（封包用它帶可選的擷取／轉色時間）
  inline std::optional<clock::time_point> optional_time_point(std::int64_t ns) {
    if (ns <= 0) {
      return std::nullopt;
    }
    return clock::time_point {std::chrono::nanoseconds {ns}};
  }

  /// 可選時間點換成奈秒，缺的就是 0（廣播端後備填值用）
  inline std::int64_t optional_to_ns(const std::optional<clock::time_point> &tp) {
    return tp ? to_ns(*tp) : 0;
  }

  /// 依串流（或半速分頻後）的實際輸出幀率算一格週期；0＝算不出來（此時不判停頓）
  constexpr std::int64_t frame_period_ns(int framerate, int framerate_x100, int div) {
    const int fps_x100 = framerate_x100 > 0 ? framerate_x100 : framerate * 100;
    if (fps_x100 <= 0 || div < 1) {
      return 0;
    }
    return static_cast<std::int64_t>(100'000'000'000LL) * div / fps_x100;
  }

  /// 一個影格的時間點與事件（判停頓只需要時間點；事件欄位給輸出用）
  struct frame_record_t {
    std::int64_t frame_index = -1;
    std::int64_t present_ns = 0;
    std::int64_t ready_ns = 0;
    std::int64_t convert_end_ns = 0;
    std::int64_t encode_start_ns = 0;
    std::int64_t encode_end_ns = 0;
    std::int64_t pop_ns = 0;
    std::int64_t first_send_ns = 0;
    std::int64_t send_end_ns = 0;
    std::int64_t period_ns = 0;
    bool new_image = false;
    bool idr = false;
    bool bitrate_changed = false;
    bool pose_fallback = false;
    std::int32_t bitrate_kbps = 0;
    std::uint32_t rscale_epoch = 0;
  };

  struct verdict_t {
    bool stall = false;
    stage_e stage = stage_e::none;  ///< 確定歸屬的階段；uncertain 時為 none
    bool uncertain = false;         ///< 有階段時間點缺失，只能說可能落在 stage_first..stage_last
    stage_e stage_first = stage_e::none;  ///< 可能的階段範圍（含首尾）；確定時等於 stage
    stage_e stage_last = stage_e::none;
    std::int64_t gap_ns = 0;
    std::int64_t limit_ns = 0;
  };

  /**
   * @brief 判斷相鄰兩張新影格之間是否算一次停頓，以及停在哪一段。
   *
   * 規則：
   *   1. 兩張都必須是真的新影像（重複幀 break，靜止桌面／載入中的重送不算），而且幀號連續。
   *   2. 兩張都有完整送完時間；間隔 > max(30 ms, 3 × 影格週期)。
   *   3. 每個階段邊界相對於 Present 多延遲的量才算主機管線停頓：邊界跨幀間隔 > 門檻，而且扣掉 present 間隔
   *      後仍超過 (門檻 − 一個影格週期)；畫面本身停超過門檻時，要多延遲完整一個門檻才報。
   *      因此靜止桌面、遊戲載入、內容停頓（present 自己晚到）不會誤報。
   *   4. 由前到後找第一個符合的階段邊界，回報該階段（例如 encode_end 突然變晚＝encode 段停住）。
   *      若在它之前有任何階段的時間點缺漏（像是廣播端退回封包時間戳、沒有 ready／convert），
   *      就不能確定停在那一段：回報 uncertain，並列出 stage_first..stage_last 的可能範圍。
   */
  inline verdict_t classify(const frame_record_t &prev, const frame_record_t &cur) {
    verdict_t out;
    if (!prev.new_image || !cur.new_image) {
      return out;
    }
    if (prev.frame_index < 0 || cur.frame_index != prev.frame_index + 1) {
      return out;
    }
    if (prev.send_end_ns <= 0 || cur.send_end_ns <= 0) {
      return out;
    }
    const std::int64_t period = cur.period_ns > 0 ? cur.period_ns : prev.period_ns;
    if (period <= 0) {
      return out;
    }
    const std::int64_t limit = std::max(k_min_gap_ns, period * k_min_periods);
    const std::int64_t gap = cur.send_end_ns - prev.send_end_ns;
    if (gap <= limit) {
      return out;
    }
    // present 時間的跨幀間隔代表畫面本身有沒有更新（靜止桌面／遊戲載入）。下游邊界相對於 present 多延遲的部分
    // 才是主機管線造成的停頓；沒有 present 時間時退回以一個影格週期當基準。
    std::int64_t present_gap = period;
    if (prev.present_ns > 0 && cur.present_ns > 0) {
      present_gap = cur.present_ns - prev.present_ns;
      if (present_gap < 0) {
        return out;
      }
    }
    // 正常情況下主機某一段多花了 (limit - period) 就會讓影格間隔跨過門檻；畫面本身已停超過門檻時
    // （present_gap > limit），要另外多有完整一個門檻的延遲才報，避免把載入中的輕微抖動算成停頓。
    const std::int64_t extra_limit = present_gap > limit ? limit : limit - period;

    struct boundary_t {
      std::int64_t prev;
      std::int64_t cur;
      stage_e stage;
    };
    const boundary_t boundaries[] = {
      {prev.ready_ns, cur.ready_ns, stage_e::capture},
      {prev.convert_end_ns, cur.convert_end_ns, stage_e::convert},
      {prev.encode_start_ns, cur.encode_start_ns, stage_e::pre_encode},
      {prev.encode_end_ns, cur.encode_end_ns, stage_e::encode},
      {prev.pop_ns, cur.pop_ns, stage_e::queue},
      {prev.first_send_ns, cur.first_send_ns, stage_e::packetize},
      {prev.send_end_ns, cur.send_end_ns, stage_e::send},
    };
    stage_e first_missing = stage_e::none;
    for (const auto &b : boundaries) {
      if (b.prev <= 0 || b.cur <= 0) {
        if (first_missing == stage_e::none) {
          first_missing = b.stage;
        }
        continue;
      }
      const std::int64_t delta = b.cur - b.prev;
      if (delta > limit && delta - present_gap > extra_limit) {
        out.stall = true;
        out.gap_ns = gap;
        out.limit_ns = limit;
        if (first_missing != stage_e::none) {
          out.uncertain = true;
          out.stage = stage_e::none;
          out.stage_first = first_missing;
          out.stage_last = b.stage;
        } else {
          out.stage = b.stage;
          out.stage_first = b.stage;
          out.stage_last = b.stage;
        }
        return out;
      }
    }
    // send_end 邊界一定有值；走到這裡只可能是時間倒退等異常值，不報
    return out;
  }

  class recorder_t;

  /// 取到新影像時的三個編碼端時間點；沒有新影像（重複幀、重送、補關鍵幀沿用上一張已轉好的圖）
  /// 時三者都要是 0，不可以沿用上一張。
  struct capture_stage_t {
    std::int64_t present_ns = 0;
    std::int64_t ready_ns = 0;
    std::int64_t convert_end_ns = 0;
  };

  inline capture_stage_t capture_stage(bool new_image, std::int64_t present_ns, std::int64_t ready_ns, std::int64_t convert_end_ns) {
    if (!new_image) {
      return {};
    }
    return {present_ns, ready_ns, convert_end_ns};
  }

  /// encode_run 每次呼叫 encode() 前暫存的本幀資訊（thread_local；不配置記憶體）
  struct encode_pending_t {
    recorder_t *log = nullptr;
    std::int64_t present_ns = 0;
    std::int64_t ready_ns = 0;
    std::int64_t convert_end_ns = 0;
    std::int64_t period_ns = 0;
    std::int32_t applied_kbps = 0;
    std::uint32_t flags = 0;
    bool published = false;
    bool age_noted_by_worker = false;  ///< §VR-DUAL-AUTO：encode() 只是交出工作，姿態年齡由工作執行緒在真的編完時記
  };

  /// 目前編碼執行緒這一張的待發布資料：video.cpp 在呼叫 encode() 前填、各編碼路徑在封包進佇列前發布。
  /// 放標頭讓 Linux VR／PyroWave 等另一編譯單元也在同一條執行緒讀到，不必逐層傳參數。
  inline thread_local encode_pending_t current_encode;

  /// 給管線工作執行緒的複本（Linux 一卡一眼）：值要跟呼叫端當下那張一致，之後主執行緒換下一張也不受影響。
  inline encode_pending_t copy_pending_for_worker(const encode_pending_t &src) {
    encode_pending_t out = src;
    out.published = false;
    return out;
  }

  /// 各編碼路徑共用：把擷取端時間點與事件組成 pending（沒有新影像時三個時間點一律 0）
  inline encode_pending_t make_encode_pending(recorder_t *log, bool new_image, std::int64_t present_ns, std::int64_t ready_ns,
                                              std::int64_t convert_end_ns, std::int64_t period_ns, std::int32_t applied_kbps,
                                              bool bitrate_changed, bool pose_fallback) {
    encode_pending_t out;
    out.log = log;
    const auto stage = capture_stage(new_image, present_ns, ready_ns, convert_end_ns);
    out.present_ns = stage.present_ns;
    out.ready_ns = stage.ready_ns;
    out.convert_end_ns = stage.convert_end_ns;
    out.period_ns = period_ns;
    out.applied_kbps = applied_kbps;
    out.flags = (new_image ? k_flag_new_image : 0u) |
                (bitrate_changed ? k_flag_bitrate_changed : 0u) |
                (pose_fallback ? k_flag_pose_fallback : 0u);
    return out;
  }

  /// 把 pending 的 ready／convert 時間點放進封包；沒有新影像時一律清成空（不沿用上一張）
  template <typename Packet>
  inline void fill_packet_stage_times(Packet &packet, const encode_pending_t &pending) {
    packet.ready_timestamp = optional_time_point(pending.ready_ns);
    packet.convert_end_timestamp = optional_time_point(pending.convert_end_ns);
  }

  /// 每場的記錄器。編碼執行緒只寫 publish_encode（slot 用 release 發布），廣播執行緒只讀 load_encode 並 observe；
  /// 控制執行緒用 note_rscale_seq 推算圖比例事件。廣播端的鏈狀態與 gate 只在廣播執行緒碰。
  class recorder_t {
  public:
    struct encode_values_t {
      std::int64_t present_ns = 0;
      std::int64_t ready_ns = 0;
      std::int64_t convert_end_ns = 0;
      std::int64_t encode_start_ns = 0;
      std::int64_t encode_end_ns = 0;
      std::int64_t period_ns = 0;
      std::int32_t applied_kbps = 0;
      std::uint32_t flags = 0;
    };

    struct observation_t {
      bool stall = false;
      bool print = false;
      stage_e stage = stage_e::none;
      bool uncertain = false;  ///< 有階段缺時間點：只知道落在 stage_first..stage_last
      stage_e stage_first = stage_e::none;
      stage_e stage_last = stage_e::none;
      std::int64_t gap_ns = 0;
      std::int64_t limit_ns = 0;
      std::uint32_t line_number = 0;
      frame_record_t prev {};
      frame_record_t cur {};
    };

    /// 編碼執行緒：記下一張已編完（含重複幀）的時間點；重複幀也寫，讓廣播端知道相鄰新影格鏈斷了
    /// 版本號奇數＝寫入中，偶數＝穩定；欄位維持 relaxed，靠前後 fence／release 排序
    void publish(std::int64_t frame_index, std::int64_t present_ns, std::int64_t ready_ns, std::int64_t convert_end_ns,
                 std::int64_t encode_start_ns, std::int64_t encode_end_ns, std::int64_t period_ns, std::int32_t applied_kbps,
                 std::uint32_t flags) {
      auto &s = slots_[static_cast<std::size_t>(frame_index) & (k_ring_slots - 1)];
      const std::uint32_t version = s.seq.load(std::memory_order_relaxed);
      s.seq.store(version + 1, std::memory_order_relaxed);  // 奇數：開始覆寫，讀的人看到就放棄
      std::atomic_thread_fence(std::memory_order_release);
      s.present_ns.store(present_ns, std::memory_order_relaxed);
      s.ready_ns.store(ready_ns, std::memory_order_relaxed);
      s.convert_end_ns.store(convert_end_ns, std::memory_order_relaxed);
      s.encode_start_ns.store(encode_start_ns, std::memory_order_relaxed);
      s.encode_end_ns.store(encode_end_ns, std::memory_order_relaxed);
      s.period_ns.store(period_ns, std::memory_order_relaxed);
      s.applied_kbps.store(applied_kbps, std::memory_order_relaxed);
      s.flags.store(flags, std::memory_order_relaxed);
      s.frame.store(frame_index, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_release);
      s.seq.store(version + 2, std::memory_order_release);  // 偶數：寫完才發布
    }

    /// 廣播執行緒：用幀號找出編碼端的紀錄；被覆寫、寫入中或還沒發布回 false（呼叫端可退回封包裡的舊時間戳）
    bool load_encode(std::int64_t frame_index, encode_values_t &out) const {
      const auto &s = slots_[static_cast<std::size_t>(frame_index) & (k_ring_slots - 1)];
      const std::uint32_t version = s.seq.load(std::memory_order_acquire);
      if ((version & 1u) != 0 || s.frame.load(std::memory_order_relaxed) != frame_index) {
        return false;
      }
      out.present_ns = s.present_ns.load(std::memory_order_relaxed);
      out.ready_ns = s.ready_ns.load(std::memory_order_relaxed);
      out.convert_end_ns = s.convert_end_ns.load(std::memory_order_relaxed);
      out.encode_start_ns = s.encode_start_ns.load(std::memory_order_relaxed);
      out.encode_end_ns = s.encode_end_ns.load(std::memory_order_relaxed);
      out.period_ns = s.period_ns.load(std::memory_order_relaxed);
      out.applied_kbps = s.applied_kbps.load(std::memory_order_relaxed);
      out.flags = s.flags.load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      // 讀的期間被同一槽的新影格覆寫（廣播落後超過一圈）就當作沒有
      return s.seq.load(std::memory_order_relaxed) == version;
    }

    /// 控制執行緒：rscale 快照序號變了才呼叫；第一次只建立基準，不記成一次變動
    void note_rscale_seq(std::uint64_t seq) {
      if (!rscale_have_.exchange(true, std::memory_order_relaxed)) {
        rscale_seq_.store(seq, std::memory_order_relaxed);
        return;
      }
      const std::uint64_t prev = rscale_seq_.exchange(seq, std::memory_order_relaxed);
      if (seq != prev) {
        rscale_epoch_.fetch_add(1, std::memory_order_relaxed);
      }
    }

    std::uint32_t rscale_epoch() const {
      return rscale_epoch_.load(std::memory_order_relaxed);
    }

    /// 廣播執行緒：廣播佇列整批清掉、丟幀或例外之後呼叫，下一個新影格重新起算相鄰鏈
    void reset_chain() {
      have_prev_ = false;
      prev_ = {};
    }

    /// 廣播執行緒：一張影格送完後呼叫。內容停頓（非新影像、幀號跳號）會清掉前一個；超過門檻時經 gate 限 20 行
    observation_t observe(const frame_record_t &cur) {
      observation_t out;
      frames_.fetch_add(1, std::memory_order_relaxed);
      if (!cur.new_image) {
        reset_chain();
        return out;
      }
      if (have_prev_) {
        const auto verdict = classify(prev_, cur);
        if (verdict.stall) {
          out.stall = true;
          out.stage = verdict.stage;
          out.uncertain = verdict.uncertain;
          out.stage_first = verdict.stage_first;
          out.stage_last = verdict.stage_last;
          out.gap_ns = verdict.gap_ns;
          out.limit_ns = verdict.limit_ns;
          out.prev = prev_;
          out.cur = cur;
          out.print = allow_line(out.line_number);
        }
      }
      prev_ = cur;
      have_prev_ = true;
      return out;
    }

    std::uint32_t total_stalls() const {
      return total_stalls_.load(std::memory_order_relaxed);
    }

    std::uint32_t printed_lines() const {
      return printed_lines_.load(std::memory_order_relaxed);
    }

    std::uint32_t frames_observed() const {
      return frames_.load(std::memory_order_relaxed);
    }

  private:
    struct enc_slot_t {
      std::atomic<std::uint32_t> seq {0};
      std::atomic<std::int64_t> frame {-1};
      std::atomic<std::int64_t> present_ns {0};
      std::atomic<std::int64_t> ready_ns {0};
      std::atomic<std::int64_t> convert_end_ns {0};
      std::atomic<std::int64_t> encode_start_ns {0};
      std::atomic<std::int64_t> encode_end_ns {0};
      std::atomic<std::int64_t> period_ns {0};
      std::atomic<std::int32_t> applied_kbps {0};
      std::atomic<std::uint32_t> flags {0};
    };

    /// 只有廣播執行緒呼叫：總數一律加，前 k_max_lines 行才印
    bool allow_line(std::uint32_t &line_number) {
      const auto n = total_stalls_.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n <= k_max_lines) {
        line_number = n;
        printed_lines_.fetch_add(1, std::memory_order_relaxed);
        return true;
      }
      return false;
    }

    std::array<enc_slot_t, k_ring_slots> slots_ {};
    std::atomic<std::uint32_t> rscale_epoch_ {0};
    std::atomic<std::uint64_t> rscale_seq_ {0};
    std::atomic<bool> rscale_have_ {false};
    std::atomic<std::uint32_t> total_stalls_ {0};
    std::atomic<std::uint32_t> printed_lines_ {0};
    std::atomic<std::uint32_t> frames_ {0};
    // 以下只在 videoBroadcastThread 存取
    bool have_prev_ = false;
    frame_record_t prev_ {};
  };

  /// 廣播端查到編碼端環狀紀錄時，把紀錄的欄位套進本幀
  inline void apply_encode_values(frame_record_t &cur, const recorder_t::encode_values_t &enc) {
    cur.present_ns = enc.present_ns;
    cur.ready_ns = enc.ready_ns;
    cur.convert_end_ns = enc.convert_end_ns;
    cur.encode_start_ns = enc.encode_start_ns;
    cur.encode_end_ns = enc.encode_end_ns;
    cur.period_ns = enc.period_ns;
    cur.new_image = (enc.flags & k_flag_new_image) != 0;
    cur.bitrate_changed = (enc.flags & k_flag_bitrate_changed) != 0;
    cur.pose_fallback = (enc.flags & k_flag_pose_fallback) != 0;
    if (cur.bitrate_kbps <= 0 && enc.applied_kbps > 0) {
      cur.bitrate_kbps = enc.applied_kbps;
    }
  }

  /// 廣播端查不到編碼端紀錄時要的封包時間點（缺的欄位是 0）
  struct packet_stage_t {
    bool had_timestamp = false;
    bool pose_fallback = false;
    std::int64_t present_ns = 0;
    std::int64_t ready_ns = 0;
    std::int64_t convert_end_ns = 0;
    std::int64_t encode_start_ns = 0;
    std::int64_t encode_end_ns = 0;
    std::int64_t period_ns = 0;
  };

  /// 用封包自帶的時間點填本幀：新影像看送出前有沒有時間戳（重複幀送出時才補排程時刻，不算新影像）；
  /// 封包也帶 ready／convert，真的缺的欄位才是 0，分類時才可能回 uncertain。
  inline void apply_packet_stage(frame_record_t &cur, const packet_stage_t &p) {
    cur.new_image = new_image_from_packet_timestamp(p.had_timestamp);
    cur.bitrate_changed = false;
    cur.pose_fallback = p.pose_fallback;
    cur.present_ns = p.present_ns;
    cur.ready_ns = p.ready_ns;
    cur.convert_end_ns = p.convert_end_ns;
    cur.encode_start_ns = p.encode_start_ns;
    cur.encode_end_ns = p.encode_end_ns;
    cur.period_ns = p.period_ns;
  }

  /// 取得場次的記錄器（stream.cpp 定義；channel_data 為 stream::session_t*）
  recorder_t *for_channel(void *channel_data);

  /// 編碼端在 packet 進佇列之前呼叫；會標記 pending.published 避免 fallback 重複寫
  inline void publish_encode(encode_pending_t &pending, std::int64_t frame_index, std::int64_t encode_start_ns,
                             std::int64_t encode_end_ns) {
    pending.published = true;
    if (!pending.log) {
      return;
    }
    pending.log->publish(frame_index, pending.present_ns, pending.ready_ns, pending.convert_end_ns, encode_start_ns,
                         encode_end_ns, pending.period_ns, pending.applied_kbps, pending.flags);
  }

}  // namespace host_stall
