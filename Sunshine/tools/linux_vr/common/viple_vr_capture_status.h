// §VR-CAP-WAIT（2026-12-24）：一卡一眼時，雙卡 Vulkan layer 與 OpenXR runtime 共用的「第 N 幀兩張卡的擷取完成了沒」狀態。
//
// 為什麼不在 layer 裡等：xrWaitFrame 要等第 k−2 幀的兩個擷取 fence（左、右各一），但一卡一眼的擷取由
// libVkLayer_viple_dualgpu 在遊戲的 Vulkan 呼叫上做，runtime 拿不到它的 fence。layer 在每幀兩張卡的拷貝都送出後
// 公布這一幀的 tick 與兩個完成位元，runtime 只讀這塊共享記憶體、不拿 layer 的鎖；layer 的背景執行緒各等自己那張卡的
// fence 完成後再標上完成位元。被丟掉的幀沒有 fence，狀態是 Dropped（或根本沒有紀錄），runtime 不等。
//
// 共用介面（同一個行程、同一個位址空間；Linux 與 Windows 的 layer 匯出 C 函式，runtime 用 find_dual_layer_export 找）：
//   viple_vr_capture::Status *viple_dualgpu_capture_status(uint32_t caller_size, uint32_t caller_version, uint32_t enable);
//   - caller_size／caller_version 要等於 runtime 自己編譯的 sizeof(Status)／kVersion，否則 layer 回 nullptr；
//     舊層沒有這個匯出（查不到就不等），舊 runtime 不會呼叫（新 layer 的 enabled 保持 0，完全不多做）。
//   - enable=1：清空資料、epoch +1、記下版面常數後才設 enabled=1，回傳指標。enable=0：清 active、epoch +1、
//     enabled=0（回 nullptr）。關閉時 layer 的擷取路徑只多讀一次 enabled（0），不寫狀態、不加鎖、不改 Vulkan 指令與 FrameMsg。
//
// 誰寫什麼：
//   - layer 寫 header（struct_size／version／magic／enabled／active／epoch／tick_source）、frames[] 的 tick／epoch／state。
//   - runtime 只寫 waits[]（這一幀在 xrWaitFrame 等了多少 ns，layer 送 FrameMsg 時從 t_submit 扣回，避免自動算圖比例誤判）。
// 所有欄位用 __atomic 存取，runtime 讀的時候不會拿到寫到一半的資料。
//
// epoch：每次 enable／disable／layer 擷取失敗或停分眼／環重建都 +1；frames[] 的紀錄帶著當時的 epoch，舊紀錄永遠對不到新的一場。
#pragma once

#include <cstddef>
#include <cstdint>

namespace viple_vr_capture {

  inline constexpr uint32_t kMagic = 0x31535256u;  // 'VRS1'
  inline constexpr uint32_t kVersion = 1;
  inline constexpr uint32_t kRing = 64;  // tick % kRing；第 k−2 幀與送出最多晚幾幀都還對得到，舊的靠 tick 欄位分辨
  inline constexpr uint32_t kTickSourceFrameTick = 1;  // layer 的 tick 就是 eye_state.frame_tick（runtime 的 xrBeginFrame 序號）

  /// frames[].state 的位元
  enum FrameStateBits : uint32_t {
    kFrameSubmitted = 1u << 0,  ///< 左右兩張卡的拷貝都已送出，有兩個 fence
    kFrameDropped = 1u << 1,    ///< 這一幀被丟掉（沒有 fence，或送出／等待失敗）：不可以等
    kFrameLeftDone = 1u << 2,   ///< 使用者的左眼的擷取 fence 完成（§DUAL-SWAP-EYES 對調時在第二張卡上）
    kFrameRightDone = 1u << 3,  ///< 使用者的右眼的擷取 fence 完成（§DUAL-SWAP-EYES 對調時在第一張卡上）
  };

  struct FrameStatus {
    uint64_t tick;
    uint32_t epoch;
    uint32_t state;  ///< FrameStateBits
  };

  /// runtime → layer：這一幀在 xrWaitFrame 等了多少 ns（只由 runtime 寫；layer 在 send_cap 依 tick 讀）
  struct WaitStatus {
    uint64_t tick;
    int64_t wait_ns;
  };

  struct Status {
    uint32_t struct_size;  ///< sizeof(Status)
    uint32_t version;      ///< kVersion
    uint32_t magic;        ///< kMagic
    uint32_t enabled;      ///< layer 的追蹤是否開啟（關閉時都是 0）
    uint32_t active;       ///< layer 目前是不是有效的兩張卡分眼擷取（停分眼、裝置遺失、重建時立刻變 0）
    uint32_t epoch;        ///< 上面說明的世代編號
    uint32_t tick_source;  ///< kTickSourceFrameTick；其他值 runtime 不對幀、不等
    uint32_t reserved;
    FrameStatus frames[kRing];
    WaitStatus waits[kRing];
  };

  inline constexpr const char *kExportName = "viple_dualgpu_capture_status";
  using StatusFn = Status *(*)(uint32_t caller_size, uint32_t caller_version, uint32_t enable);

  static_assert(sizeof(FrameStatus) == 16, "FrameStatus 版面要固定");
  static_assert(sizeof(WaitStatus) == 16, "WaitStatus 版面要固定");
  static_assert(offsetof(Status, frames) == 32, "Status header 版面要固定");
  static_assert(offsetof(Status, waits) == 32 + 16 * kRing, "Status waits 位置要固定");
  static_assert(sizeof(Status) == 32 + 32 * kRing, "Status 大小要固定；改版面要加 kVersion 並保持舊版檢查會拒絕");

  struct HeaderView {
    bool ok = false;
    uint32_t epoch = 0;
    uint32_t tick_source = 0;
  };

  struct FrameView {
    bool valid = false;
    bool submitted = false;
    bool dropped = false;
    uint8_t done_mask = 0;  ///< bit0 左眼完成、bit1 右眼完成
    bool complete() const {
      return valid && submitted && !dropped && (done_mask & 3u) == 3u;
    }
  };

  inline bool status_header_ok(const Status *s) {
    return s && __atomic_load_n(&s->struct_size, __ATOMIC_ACQUIRE) == sizeof(Status) && __atomic_load_n(&s->version, __ATOMIC_ACQUIRE) == kVersion &&
           __atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == kMagic && __atomic_load_n(&s->enabled, __ATOMIC_ACQUIRE) != 0;
  }

  /// layer 公布 active／tick_source 之後，runtime 用這個讀一致的標頭快照（active=0、版本不合或版面不合回 ok=false）
  inline HeaderView read_header(const Status *s) {
    HeaderView h;
    if (!status_header_ok(s)) return h;
    for (int i = 0; i < 4; i++) {
      const uint32_t e1 = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
      const uint32_t active = __atomic_load_n(&s->active, __ATOMIC_ACQUIRE);
      const uint32_t src = __atomic_load_n(&s->tick_source, __ATOMIC_ACQUIRE);
      const uint32_t e2 = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
      if (e1 != e2) continue;
      if (!active) return h;
      h.ok = true;
      h.epoch = e1;
      h.tick_source = src;
      return h;
    }
    return h;
  }

  /// layer 公布一幀的狀態（新的 tick 先寫 epoch/state、最後才放 tick，runtime 才不會看到半套）
  inline void publish_frame(Status *s, uint32_t epoch, uint64_t tick, uint32_t state) {
    if (!s || tick == 0) return;
    FrameStatus &f = s->frames[tick % kRing];
    __atomic_store_n(&f.tick, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&f.epoch, epoch, __ATOMIC_RELAXED);
    __atomic_store_n(&f.state, state, __ATOMIC_RELAXED);
    __atomic_store_n(&f.tick, tick, __ATOMIC_RELEASE);
  }

  /// 只在這格還是同一個 tick／epoch 時加上位元（完成、丟掉）；找不到回 false
  inline bool update_frame_state(Status *s, uint32_t epoch, uint64_t tick, uint32_t add_bits) {
    if (!s || tick == 0) return false;
    FrameStatus &f = s->frames[tick % kRing];
    if (__atomic_load_n(&f.tick, __ATOMIC_ACQUIRE) != tick || __atomic_load_n(&f.epoch, __ATOMIC_ACQUIRE) != epoch) return false;
    __atomic_fetch_or(&f.state, add_bits, __ATOMIC_RELEASE);
    return true;
  }

  inline void mark_frame_dropped(Status *s, uint32_t epoch, uint64_t tick) {
    if (!s || tick == 0) return;
    if (!update_frame_state(s, epoch, tick, kFrameDropped)) publish_frame(s, epoch, tick, kFrameDropped);
  }

  inline FrameView read_frame(const Status *s, uint64_t tick, uint32_t epoch) {
    FrameView v;
    if (!s || tick == 0) return v;
    const FrameStatus &f = s->frames[tick % kRing];
    const uint64_t t1 = __atomic_load_n(&f.tick, __ATOMIC_ACQUIRE);
    if (t1 != tick) return v;
    const uint32_t e = __atomic_load_n(&f.epoch, __ATOMIC_ACQUIRE);
    const uint32_t st = __atomic_load_n(&f.state, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&f.tick, __ATOMIC_ACQUIRE) != tick || e != epoch) return v;
    if (!(st & (kFrameSubmitted | kFrameDropped))) return v;
    v.valid = true;
    v.submitted = (st & kFrameSubmitted) != 0;
    v.dropped = (st & kFrameDropped) != 0;
    v.done_mask = 0;
    if (st & kFrameLeftDone) v.done_mask |= 1u;
    if (st & kFrameRightDone) v.done_mask |= 2u;
    return v;
  }

  /// runtime → layer：這一幀（tick）的等待時間。tick 最後寫（release），layer acquire 讀到 tick 才看得到 wait_ns。
  inline void publish_wait(Status *s, uint64_t tick, int64_t wait_ns) {
    if (!s || tick == 0) return;
    WaitStatus &w = s->waits[tick % kRing];
    __atomic_store_n(&w.wait_ns, wait_ns, __ATOMIC_RELAXED);
    __atomic_store_n(&w.tick, tick, __ATOMIC_RELEASE);
  }

  inline int64_t read_wait(const Status *s, uint64_t tick) {
    if (!s || tick == 0) return 0;
    const WaitStatus &w = s->waits[tick % kRing];
    if (__atomic_load_n(&w.tick, __ATOMIC_ACQUIRE) != tick) return 0;
    const int64_t ns = __atomic_load_n(&w.wait_ns, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&w.tick, __ATOMIC_ACQUIRE) != tick) return 0;
    return ns > 0 ? ns : 0;
  }

}  // namespace viple_vr_capture
