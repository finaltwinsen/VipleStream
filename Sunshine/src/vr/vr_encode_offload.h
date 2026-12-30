/**
 * @file src/vr/vr_encode_offload.h
 * @brief §VR-ENC-OFFLOAD（異色瞳第 2 期）：弱卡接手編碼與補幀向量的純邏輯。
 *
 * 只依賴標準函式庫，給 display_linux_vr.cpp 與單元測試共用：
 *   - dual-test.conf 的三個開發鍵（encode_offload／encode_offload_mv／encode_offload_fail_after）
 *   - 中繼記憶體的版面計算（NV12 的 pitch、列數、每格大小）
 *   - 中繼輪替的狀態機（至少兩格；搬運沒完成或失敗的格子不得重用）
 *   - 退回強卡的判斷（同一場只退一次）與 10 秒統計用的百分位
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace vr::encode_offload {

  /// 至少兩塊中繼輪流用（§VR-ENC-OFFLOAD）
  inline constexpr int kMinStagingSlots = 2;

  /// 單一階段（搬運到中繼、搬進第二張卡、第二張卡編碼）超過這麼久就當成第二張卡逾時，退回強卡
  inline constexpr double kStageTimeoutMs = 250.0;

  inline bool exceeded_timeout(double elapsed_ms, double limit_ms = kStageTimeoutMs) {
    return elapsed_ms > limit_ms;
  }

  /// dual-test.conf 的三個開發鍵。沒有這個檔或沒有這些鍵時全部保持關閉／預設值。
  struct config_t {
    std::optional<bool> force;  ///< encode_offload = 1／0：指定弱卡編右眼／一卡一眼；沒寫照 pick_two_gpu_way()
    bool mv_weak = true;        ///< encode_offload_mv = 0|1：向量由哪張卡算（1＝第二張卡，預設 1）
    int fail_after = 0;         ///< encode_offload_fail_after = N：第 N 幀假裝失敗（0＝不注入）

    /// read_dual_test 逐行解析時呼叫；認得這個鍵回 true（value 已經去掉前後空白）
    bool parse(const std::string &key, const std::string &value) {
      if (key == "encode_offload") {
        force = value == "1";
        return true;
      }
      if (key == "encode_offload_mv") {
        mv_weak = value == "1";
        return true;
      }
      if (key == "encode_offload_fail_after") {
        fail_after = std::max(0, std::atoi(value.c_str()));
        return true;
      }
      return false;
    }

    /// 這一幀（offload_frame_index 從 1 起算）要不要假裝失敗
    bool inject_failure(uint64_t offload_frame_index) const {
      return fail_after > 0 && offload_frame_index == static_cast<uint64_t>(fail_after);
    }
  };

  /// 開關的前置判斷（開場在 display 判斷用不用弱卡時呼叫）
  struct gate_t {
    bool ok = false;
    const char *reason = "";
  };

  inline gate_t gate(bool key_enabled, bool client_asked_on, bool dual_stream, int cuda_devices, bool ten_bit_p010) {
    if (!key_enabled) {
      return {false, "encode_offload is off"};
    }
    if (!client_asked_on) {
      return {false, "the client did not ask for two GPUs (vrDualGpu=on)"};
    }
    if (!dual_stream) {
      return {false, "this session does not send two pictures per frame"};
    }
    if (cuda_devices < 2) {
      return {false, "fewer than two CUDA devices"};
    }
    if (ten_bit_p010) {
      return {false, "10-bit (P010) is not supported by the NV12 offload path"};
    }
    return {true, ""};
  }

  /// NV12 中繼版面。pitch 是 host 中繼每一列的間隔；拷貝列數是 height×3/2（Y 平面＋UV 平面）。
  struct layout_t {
    bool ok = false;
    const char *error = "";
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t rows = 0;        ///< height × 3 / 2
    uint32_t src_pitch = 0;   ///< 強卡 NV12 pitch
    uint32_t dst_pitch = 0;   ///< 第二張卡 NV12 pitch
    uint32_t pitch = 0;       ///< 中繼每一列的間隔（≥ 兩邊 pitch，對齊 16）
    uint64_t y_bytes = 0;     ///< pitch × height
    uint64_t uv_bytes = 0;    ///< pitch × height / 2
    uint64_t slot_bytes = 0;  ///< 一整格中繼的位元組數
  };

  inline uint32_t align_up(uint32_t value, uint32_t align) {
    if (align == 0) {
      return value;
    }
    const uint64_t rounded = (static_cast<uint64_t>(value) + align - 1) / align * align;
    return rounded > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(rounded);
  }

  /// 算中繼版面；寬高必須是正偶數（NV12 的色度每兩個像素一組）、pitch 不可小於寬
  inline layout_t make_layout(uint32_t width, uint32_t height, uint32_t src_pitch, uint32_t dst_pitch) {
    layout_t l;
    if (width == 0 || height < 2 || (width & 1u) != 0 || (height & 1u) != 0) {
      l.error = "NV12 needs a positive even width and an even height of at least 2";
      return l;
    }
    if (src_pitch == 0) {
      src_pitch = align_up(width, 16);
    }
    if (dst_pitch == 0) {
      dst_pitch = align_up(width, 16);
    }
    if (src_pitch < width || dst_pitch < width) {
      l.error = "pitch is smaller than the width";
      return l;
    }
    const uint32_t pitch = align_up(std::max(src_pitch, dst_pitch), 16);
    if (pitch == 0) {
      l.error = "pitch overflow";
      return l;
    }
    const uint64_t rows64 = static_cast<uint64_t>(height) / 2u * 3u;
    if (rows64 > 0xffffffffull) {
      l.error = "height overflow";
      return l;
    }
    const uint64_t y_bytes = static_cast<uint64_t>(pitch) * height;
    const uint64_t uv_bytes = static_cast<uint64_t>(pitch) * (height / 2u);
    if (y_bytes + uv_bytes > (1ull << 40)) {
      l.error = "layout too large";
      return l;
    }
    l.width = width;
    l.height = height;
    l.rows = static_cast<uint32_t>(rows64);
    l.src_pitch = src_pitch;
    l.dst_pitch = dst_pitch;
    l.pitch = pitch;
    l.y_bytes = y_bytes;
    l.uv_bytes = uv_bytes;
    l.slot_bytes = y_bytes + uv_bytes;
    l.ok = true;
    return l;
  }

  /// 為什麼那一張卡的工作失敗、要退回強卡（給 log 與判斷用）
  enum class failure_e : uint8_t {
    none = 0,
    unsupported_format,  ///< 10-bit／P010 或版面不合
    weak_open,           ///< 第二張卡編碼器開不起來
    staging_alloc,       ///< 中繼記憶體配不出來
    copy_to_staging,     ///< 強卡 cuMemcpy2DAsync 到中繼失敗
    copy_to_weak,        ///< 中繼 cuMemcpy2DAsync 進第二張卡失敗
    weak_encode,         ///< 第二張卡 NVENC 編碼失敗
    weak_motion,         ///< 第二張卡向量估計失敗
    timeout,             ///< 等超過期限
  };

  inline const char *failure_name(failure_e f) {
    switch (f) {
      case failure_e::none:
        return "none";
      case failure_e::unsupported_format:
        return "unsupported format";
      case failure_e::weak_open:
        return "second GPU encoder open failed";
      case failure_e::staging_alloc:
        return "staging memory allocation failed";
      case failure_e::copy_to_staging:
        return "copy to staging failed";
      case failure_e::copy_to_weak:
        return "copy to second GPU failed";
      case failure_e::weak_encode:
        return "second GPU encode failed";
      case failure_e::weak_motion:
        return "second GPU motion estimate failed";
      case failure_e::timeout:
        return "second GPU timed out";
    }
    return "unknown";
  }

  /// 退回決策：第二張卡任何一步失敗都當場回強卡；同一場退過就不再試
  struct fallback_decision_t {
    bool fallback = false;
    bool disable_offload = false;  ///< 這一場之後不再用弱卡
    const char *reason = "";
  };

  inline fallback_decision_t decide_fallback(failure_e f, bool already_fell_back, bool offload_active) {
    if (f == failure_e::none || !offload_active) {
      return {false, false, ""};
    }
    if (already_fell_back) {
      return {false, false, "already fell back to the strong GPU in this session"};
    }
    return {true, true, failure_name(f)};
  }

  /// 中繼輪替：每一格一個狀態。只有 free 的格子可以給新的一幀；
  /// 填到一半、等著搬、搬不完或失敗的格子都不會被蓋掉。
  struct ring_slot_t {
    enum class state_e : uint8_t {
      free = 0,
      filling,  ///< 強卡正在抄到這一格（cuMemcpy2DAsync 還沒同步完）
      filled,   ///< 強卡抄完了，等著搬進第二張卡
      moving,   ///< 第二張卡正在從這一格讀（cuMemcpy2DAsync 還沒同步完）
      failed,   ///< 中途失敗，等 reset（同一場退回強卡或重開編碼器）
    };
    uint64_t frame = 0;
    state_e state = state_e::free;
  };

  struct staging_ring_t {
    int slot_count = 0;
    layout_t layout;
    uint64_t generation = 0;  ///< 每次改版面／重開編碼器 +1，舊格子的狀態不可跨世代沿用
    int next = 0;
    std::vector<ring_slot_t> slots;
    uint64_t acquired = 0;
    uint64_t released = 0;
    uint64_t failed = 0;
    uint64_t backpressure = 0;  ///< 想拿格子時全部在忙的次數

    bool valid() const {
      return slot_count >= kMinStagingSlots && layout.ok && static_cast<int>(slots.size()) == slot_count;
    }

    /// 設定新版面（換解析度時）：舊世代全部作廢、從第 0 格重新開始
    bool configure(const layout_t &l, int count = kMinStagingSlots) {
      if (!l.ok || count < kMinStagingSlots) {
        return false;
      }
      layout = l;
      slot_count = count;
      slots.assign(static_cast<size_t>(count), ring_slot_t {});
      next = 0;
      ++generation;
      return true;
    }

    /// 重開編碼器：在途／失敗的格子全部清成 free（呼叫端必須先等完在途工作）
    void reset_encoder() {
      for (ring_slot_t &s : slots) {
        s = ring_slot_t {};
      }
      next = 0;
      ++generation;
    }

    bool idx_ok(int index) const {
      return valid() && index >= 0 && index < slot_count;
    }

    /// 拿一格給這一幀；全部在忙回 -1（呼叫端要等前一格釋放，不可直接蓋掉）
    int acquire(uint64_t frame) {
      if (!valid()) {
        return -1;
      }
      for (int i = 0; i < slot_count; ++i) {
        const int index = (next + i) % slot_count;
        if (slots[static_cast<size_t>(index)].state == ring_slot_t::state_e::free) {
          ring_slot_t &s = slots[static_cast<size_t>(index)];
          s.frame = frame;
          s.state = ring_slot_t::state_e::filling;
          next = (index + 1) % slot_count;
          ++acquired;
          return index;
        }
      }
      ++backpressure;
      return -1;
    }

    bool mark_filled(int index) {
      if (!idx_ok(index)) {
        return false;
      }
      ring_slot_t &s = slots[static_cast<size_t>(index)];
      if (s.state != ring_slot_t::state_e::filling) {
        return false;
      }
      s.state = ring_slot_t::state_e::filled;
      return true;
    }

    bool begin_move(int index) {
      if (!idx_ok(index)) {
        return false;
      }
      ring_slot_t &s = slots[static_cast<size_t>(index)];
      if (s.state != ring_slot_t::state_e::filled) {
        return false;
      }
      s.state = ring_slot_t::state_e::moving;
      return true;
    }

    bool finish_move(int index) {
      if (!idx_ok(index)) {
        return false;
      }
      ring_slot_t &s = slots[static_cast<size_t>(index)];
      if (s.state != ring_slot_t::state_e::moving) {
        return false;
      }
      s.state = ring_slot_t::state_e::free;
      ++released;
      return true;
    }

    bool mark_failed(int index) {
      if (!idx_ok(index)) {
        return false;
      }
      ring_slot_t &s = slots[static_cast<size_t>(index)];
      if (s.state == ring_slot_t::state_e::free) {
        return false;
      }
      s.state = ring_slot_t::state_e::failed;
      ++failed;
      return true;
    }

    int in_flight() const {
      int n = 0;
      for (const ring_slot_t &s : slots) {
        if (s.state != ring_slot_t::state_e::free) {
          ++n;
        }
      }
      return n;
    }

    bool busy() const {
      return in_flight() != 0;
    }

    void clear_counters() {
      acquired = released = failed = backpressure = 0;
    }
  };

  /// 10 秒統計用：p50／p95（nearest-rank，與 log 的 p50／p95 用法一致）
  struct samples_t {
    std::vector<double> values;

    void add(double ms) {
      if (ms >= 0.0 && std::isfinite(ms)) {
        values.push_back(ms);
      }
    }

    void clear() {
      values.clear();
    }

    size_t size() const {
      return values.size();
    }

    double percentile(double p) const {
      if (values.empty()) {
        return -1.0;
      }
      std::vector<double> sorted = values;
      std::sort(sorted.begin(), sorted.end());
      const double clamped = std::min(100.0, std::max(0.0, p));
      size_t rank = static_cast<size_t>(std::ceil(clamped / 100.0 * static_cast<double>(sorted.size())));
      if (rank == 0) {
        rank = 1;
      }
      if (rank > sorted.size()) {
        rank = sorted.size();
      }
      return sorted[rank - 1];
    }

    double p50() const {
      return percentile(50.0);
    }

    double p95() const {
      return percentile(95.0);
    }
  };

}  // namespace vr::encode_offload
