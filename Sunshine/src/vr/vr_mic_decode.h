/**
 * @file src/vr/vr_mic_decode.h
 * @brief §VR-MIC-DECODE（2026-12-19）：頭盔麥克風 Opus 封包的序號判斷、掉包補償與解碼。
 *
 * 從 vr_mic_win.cpp 的 sink_impl_t::push 原樣抽出（行為不變），讓掉包處理可以離線單元測試
 * （tests/unit/test_vr_mic_decode.cpp：合成訊號編成 Opus，隨機掉 5%／10%、連掉 3 則，量有沒有嗡嗡聲）。
 *
 * 掉包時的補法（依 uint16 序號差 gap = seq - expected）：
 * - gap > 0x8000：舊封包或重複封包，丟掉，不輸出。
 * - gap == 0：正常解碼一格（20 ms＝960 個取樣點）。
 * - gap == 1：剛好少一則：先用這一則的 in-band FEC（LBRR）解出遺失的那格，再正常解碼這一則。
 *   這一則沒帶 LBRR 時 libopus 會自己退回 PLC。
 * - 2 ≤ gap ≤ 10：用 PLC（data＝NULL）補 min(gap, 5) 格，再正常解碼這一則。
 * - gap > 10：差太多，重置解碼器狀態後直接解這一則，不補。
 * - 解碼失敗（回傳 ≤ 0）：補 960 個 0（靜音），不重複上一格。
 *
 * 只依賴 libopus 與標準函式庫，Windows（MSVC／MinGW）與 Linux（GCC）都編得過；不呼叫 log，統計由呼叫端依回傳值累加。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <opus/opus.h>

namespace vr::mic {

  /// 每則 C2S MIC 的長度：48 kHz、20 ms
  inline constexpr int kFrameSamples = 960;
  /// 2..10 則的缺口最多補幾格 PLC
  inline constexpr uint16_t kMaxPlcFrames = 5;
  /// 缺口大於這個值就重置解碼器、不補
  inline constexpr uint16_t kMaxConcealGap = 10;

  enum class gap_action_e {
    drop,  ///< 舊封包或重複封包
    decode,  ///< 序號吻合
    fec_then_decode,  ///< 少一則：FEC 補一格再解
    plc_then_decode,  ///< 少 2..10 則：PLC 補 plc_frames 格再解
    reset_then_decode,  ///< 少超過 10 則：重置後直接解
  };

  struct gap_plan_t {
    gap_action_e action;
    uint16_t plc_frames;  ///< 只有 plc_then_decode 會大於 0
  };

  /// 純函式：序號差 → 補法
  constexpr gap_plan_t plan_for_gap(uint16_t gap) noexcept {
    if (gap > 0x8000) {
      return {gap_action_e::drop, 0};
    }
    if (gap == 0) {
      return {gap_action_e::decode, 0};
    }
    if (gap == 1) {
      return {gap_action_e::fec_then_decode, 0};
    }
    if (gap <= kMaxConcealGap) {
      return {gap_action_e::plc_then_decode, std::min<uint16_t>(gap, kMaxPlcFrames)};
    }
    return {gap_action_e::reset_then_decode, 0};
  }

  /**
   * @brief 一個 PCVR session 一份：持有 Opus 解碼器（48 kHz 單聲道）與下一則預期的序號。
   * 非執行緒安全，由同一條執行緒（控制執行緒）呼叫。
   */
  class loss_decoder_t {
  public:
    loss_decoder_t() = default;
    loss_decoder_t(const loss_decoder_t &) = delete;
    loss_decoder_t &operator=(const loss_decoder_t &) = delete;

    ~loss_decoder_t() {
      reset_decoder();
    }

    /// 建立解碼器；失敗回傳 Opus 錯誤碼（OPUS_OK 以外）
    int init() {
      reset_decoder();
      int err = OPUS_OK;
      decoder_ = opus_decoder_create(48000, 1, &err);
      if (!decoder_ && err == OPUS_OK) {
        err = OPUS_ALLOC_FAIL;
      }
      return err;
    }

    bool ready() const noexcept {
      return decoder_ != nullptr;
    }

    void reset_decoder() noexcept {
      if (decoder_) {
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
      }
    }

    /**
     * @brief 處理一則封包，解出的 PCM（float、單聲道 48 kHz）接在 out 後面。
     * opus 為 NULL、len 為 0 或解碼器沒建立時什麼都不做，回傳 drop（呼叫端原本就直接 return，不算統計）。
     */
    gap_plan_t push(uint16_t seq, const uint8_t *opus, size_t len, std::vector<float> &out) {
      if (!opus || len == 0 || !decoder_) {
        return {gap_action_e::drop, 0};
      }
      if (!seq_initialized_) {
        seq_initialized_ = true;
        expected_seq_ = seq;
      }
      const uint16_t gap = static_cast<uint16_t>(seq - expected_seq_);
      const gap_plan_t plan = plan_for_gap(gap);
      switch (plan.action) {
        case gap_action_e::drop:
          return plan;
        case gap_action_e::decode:
          decode_step(opus, len, 0, out);
          break;
        case gap_action_e::fec_then_decode:
          decode_step(opus, len, 1, out);
          decode_step(opus, len, 0, out);
          break;
        case gap_action_e::plc_then_decode:
          for (uint16_t i = 0; i < plan.plc_frames; ++i) {
            decode_step(nullptr, 0, 0, out);
          }
          decode_step(opus, len, 0, out);
          break;
        case gap_action_e::reset_then_decode:
          opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
          decode_step(opus, len, 0, out);
          break;
      }
      expected_seq_ = static_cast<uint16_t>(seq + 1);
      return plan;
    }

  private:
    void decode_step(const uint8_t *data, size_t dlen, int fec, std::vector<float> &out) {
      float pcm[kFrameSamples];
      const int ret = opus_decode_float(decoder_, data, static_cast<opus_int32>(dlen), pcm, kFrameSamples, fec);
      if (ret > 0) {
        out.insert(out.end(), pcm, pcm + ret);
      } else {
        out.insert(out.end(), kFrameSamples, 0.0f);
      }
    }

    OpusDecoder *decoder_ {nullptr};
    bool seq_initialized_ {false};
    uint16_t expected_seq_ {0};
  };

}  // namespace vr::mic
