/**
 * @file src/audio.h
 * @brief Declarations for audio capture and encoding.
 */
#pragma once

// local includes
#include "platform/common.h"
#include "thread_safe.h"
#include "utility.h"

#include <atomic>
#include <bitset>
#include <memory>

namespace audio {
  enum stream_config_e : int {
    STEREO,  ///< Stereo
    HIGH_STEREO,  ///< High stereo
    SURROUND51,  ///< Surround 5.1
    HIGH_SURROUND51,  ///< High surround 5.1
    SURROUND71,  ///< Surround 7.1
    HIGH_SURROUND71,  ///< High surround 7.1
    MAX_STREAM_CONFIG  ///< Maximum audio stream configuration
  };

  struct opus_stream_config_t {
    std::int32_t sampleRate;
    int channelCount;
    int streams;
    int coupledStreams;
    const std::uint8_t *mapping;
    int bitrate;
  };

  struct stream_params_t {
    int channelCount;
    int streams;
    int coupledStreams;
    std::uint8_t mapping[8];
  };

  extern opus_stream_config_t stream_configs[MAX_STREAM_CONFIG];

  struct config_t {
    enum flags_e : int {
      HIGH_QUALITY,  ///< High quality audio
      HOST_AUDIO,  ///< Host audio
      CUSTOM_SURROUND_PARAMS,  ///< Custom surround parameters
      CONTINUOUS_AUDIO,  ///< Continuous audio
      REMOTE_LINK,  ///< 這一場的 client 在外地（公網或 VPN 位址）：高品質立體聲用較低的碼率，見 audio_remote_rate.h
      MAX_FLAGS  ///< Maximum number of flags
    };

    int packetDuration;
    int channels;
    int mask;

    stream_params_t customStreamParams;

    std::bitset<MAX_FLAGS> flags;
  };

  struct audio_ctx_t {
    // We want to change the sink for the first stream only
    std::unique_ptr<std::atomic_bool> sink_flag;

    std::unique_ptr<platf::audio_control_t> control;

    bool restore_sink;
    platf::sink_t sink;
  };

  using buffer_t = util::buffer_t<std::uint8_t>;
  using packet_t = std::pair<void *, buffer_t>;
  using audio_ctx_ref_t = safe::shared_t<audio_ctx_t>::ptr_t;

  /**
   * @brief §AUD-MON：擷取健康狀態，經 mail::audio_status 交給 control 執行緒、以 0x5510 送給 client。
   *        數值就是線上格式（u8），只能往後加。
   */
  enum class status_e : int {
    monitoring = 0,  ///< 擷取已啟動、健康檢查有效（平台拿得到播放裝置的音量計）
    stalled = 1,  ///< 主機在出聲，但擷取連續幾秒拿不到聲音，自動重建擷取後仍然如此
    recovered = 2,  ///< 回報 stalled 之後，擷取又拿到聲音了
    init_failed = 3,  ///< 擷取初始化失敗，這場串流沒有聲音
  };

  /**
   * @brief §LOGFIX-1215 LD-007：擷取執行緒對外公開的存活狀態，control 執行緒拿來填音訊心跳（0x5512）。
   *        Linux 沒有播放裝置的音量計、§AUD-MON 不會啟用，「擷取還有沒有在轉」只能靠這裡看。
   */
  struct capture_stats_t {
    std::atomic<std::uint8_t> state {0};  ///< audio_hb::capture_state_e
    std::atomic<long long> last_tick_ms {0};  ///< 擷取迴圈上一次轉一圈的時刻（steady_clock，毫秒）
    std::atomic<bool> continuous {false};  ///< 靜音時也持續有樣本（Linux，或 client 要求 continuousAudio）
  };

  /// steady_clock 的毫秒數（capture_stats_t::last_tick_ms 用的時基）
  long long capture_clock_ms();

  void capture(safe::mail_t mail, config_t config, void *channel_data, std::shared_ptr<capture_stats_t> stats = nullptr);

  /**
   * @brief Get the reference to the audio context.
   * @returns A shared pointer reference to audio context.
   * @note Aside from the configuration purposes, it can be used to extend the
   *       audio sink lifetime to capture sink earlier and restore it later.
   *
   * @examples
   * audio_ctx_ref_t audio = get_audio_ctx_ref()
   * @examples_end
   */
  audio_ctx_ref_t get_audio_ctx_ref();

  /**
   * @brief Check if the audio sink held by audio context is available.
   * @returns True if available (and can probably be restored), false otherwise.
   * @note Useful for delaying the release of audio context shared pointer (which
   *       tries to restore original sink).
   *
   * @examples
   * audio_ctx_ref_t audio = get_audio_ctx_ref()
   * if (audio.get()) {
   *     return is_audio_ctx_sink_available(*audio.get());
   * }
   * return false;
   * @examples_end
   */
  bool is_audio_ctx_sink_available(const audio_ctx_t &ctx);
}  // namespace audio
