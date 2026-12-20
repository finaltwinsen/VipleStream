/**
 * @file src/vr/vr_host_phase.h
 * @brief VipleStream 2.0 §VR-LATCH-ONTIME（2026-12-20）：一張影像的相位能不能代表 host 的虛擬 vsync。
 *
 * LATCH 的 slack 是「影像多早到頭盔」。控制器拿它推虛擬 vsync 的相位，前提是影像從格線上開始。走我們自己 runtime 的場次
 * （viple_xr_pace.h 的 pace_wait）遊戲趕不上一格時會馬上放行，那一張從遊戲做完上一張的時刻開始，和格線無關：
 *   偶爾掉一拍  那一筆樣本是任意的相位。
 *   每格都趕不上  下一次呼叫永遠又過了格線，每一張都晚，遊戲自由跑。週期怎麼修都移不動影像到達的相位，而頭盔端的 GPU 忙碌期
 *     會讓量到的 slack 偏向同一側，積分就一路頂到上限、開場的一次對準也一直往同一個方向步進（2026-12-20 實機：
 *     72 Hz 的格線、遊戲約 40 fps，積分固定在 +150 ppm，55 秒步進 8 次、方向全部相同，相位沒有動過）。
 *
 * 資料流：runtime 在 xrWaitFrame 算出這一幀離格線多遠（late code）→ 隨算圖姿態的戳記交給 server（StampEntry::late_code）→
 * 擷取端用 image_gate_t 判定 → 隨影像的 vr_frame_meta_t 到送出端 → frame_phases_t 依幀號記下 → LATCH 帶的 hostFrame 查回來。
 * 任何一段沒有資料（SteamVR 的場次、舊 runtime）都是 unknown，控制器照原本的做法。
 *
 * 純邏輯：只用標準函式庫、時間由呼叫端傳入、不配置、沒有鎖（frame_phases_t 由 session_state_t 的 latch_mtx_ 保護）。
 * LATCH 的 hostFrame 來自 client（不可信）：任何值都只會查不到。
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace vr::host_phase {

  enum class phase_e : uint8_t {
    unknown = 0,  ///< 沒有資料
    on_grid,  ///< 從格線上開始，到達的相位可以用
    off_grid,  ///< 沒趕上格線（或接在沒趕上的那一張後面、或是重送的舊畫面）：相位是任意的
  };

  /// 離格線這麼近仍算準時。遲到 0.1 ms 的影像相位也只差 0.1 ms，丟掉反而少一筆樣本
  constexpr uint32_t k_tolerance_us = 500;

  /// runtime 的 late code（viple_xr_pace.h 的 pace_late_code）：0＝不知道，其餘＝離最近的格線幾 us ＋1
  constexpr phase_e from_code(uint32_t code) {
    return code == 0 ? phase_e::unknown : code - 1 <= k_tolerance_us ? phase_e::on_grid : phase_e::off_grid;
  }

  /// 擷取端，每張影像一次。剛趕回格線的第一張也算 off_grid：GPU 還在消化上一張，完成的時刻被往後推
  class image_gate_t {
  public:
    phase_e on_image(uint32_t code) {
      const phase_e raw = from_code(code);
      const bool after_late = prev_ == phase_e::off_grid;
      prev_ = raw;
      return raw == phase_e::on_grid && after_late ? phase_e::off_grid : raw;
    }

  private:
    phase_e prev_ = phase_e::unknown;
  };

  /// 送出的幀號 → 那一張的判定；LATCH 進來時查
  class frame_phases_t {
  public:
    static constexpr std::size_t k_frames = 256;  ///< 144 Hz 約 1.8 秒
    /// client 沒帶幀號（舊版）時只能猜是這段時間裡送出的某一張。LATCH 最多每 100 ms 一則，帶的是最後一張新影像，再加上編碼、
    /// 傳輸、解碼與緩衝。至少一半 off_grid 才不採用；不到一半就回 unknown，控制器照原本的做法——有一張就丟的話，掉拍一成多的
    /// 遊戲每一則都會被丟掉，永遠鎖不住
    static constexpr int64_t k_window_ns = 150'000'000;
    static constexpr int64_t k_known_ns = 1'000'000'000;  ///< 這麼久沒有判定過的影像＝回到 unknown

    /// repeated＝沒有新畫面時重編的上一張：送出的時刻和格線無關
    void note(uint32_t frame, phase_e phase, bool repeated, int64_t now_ns) {
      if (repeated && phase != phase_e::unknown) {
        phase = phase_e::off_grid;
      }
      ring_[frame % k_frames] = {frame, phase, now_ns};
      if (phase != phase_e::unknown) {
        have_known_ = true;
        known_ns_ = now_ns;
      }
    }

    /// host_frame＝0：client 沒帶
    phase_e classify(uint32_t host_frame, int64_t now_ns) const {
      if (!have_known_ || now_ns - known_ns_ > k_known_ns) {
        return phase_e::unknown;
      }
      if (host_frame != 0) {
        const auto &e = ring_[host_frame % k_frames];
        if (e.frame == host_frame) {
          return e.phase;
        }
      }
      std::size_t on = 0;
      std::size_t off = 0;
      for (const auto &e : ring_) {
        if (e.phase != phase_e::unknown && now_ns - e.at_ns <= k_window_ns) {
          ++(e.phase == phase_e::off_grid ? off : on);
        }
      }
      return off != 0 && off >= on ? phase_e::off_grid : phase_e::unknown;
    }

  private:
    struct entry_t {
      uint32_t frame = 0;
      phase_e phase = phase_e::unknown;
      int64_t at_ns = 0;
    };

    std::array<entry_t, k_frames> ring_ {};
    bool have_known_ = false;
    int64_t known_ns_ = 0;
  };

}  // namespace vr::host_phase
