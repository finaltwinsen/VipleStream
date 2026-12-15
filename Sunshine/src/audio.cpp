/**
 * @file src/audio.cpp
 * @brief Definitions for audio capture and encoding.
 */
// standard includes
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

// lib includes
#include <opus/opus_multistream.h>

// local includes
#include "audio.h"
#include "audio_heartbeat.h"
#include "audio_remote_rate.h"
#include "audio_retry.h"
#include "config.h"
#include "globals.h"
#include "logging.h"
#include "platform/common.h"
#include "thread_safe.h"
#include "utility.h"

namespace audio {
  using namespace std::literals;
  using opus_t = util::safe_ptr<OpusMSEncoder, opus_multistream_encoder_destroy>;
  using sample_queue_t = std::shared_ptr<safe::queue_t<std::vector<float>>>;

  static int start_audio_control(audio_ctx_t &ctx);
  static void stop_audio_control(audio_ctx_t &);
  static void apply_surround_params(opus_stream_config_t &stream, const stream_params_t &params);

  int map_stream(int channels, bool quality);

  constexpr auto SAMPLE_RATE = 48000;

  // NOTE: If you adjust the bitrates listed here, make sure to update the
  // corresponding bitrate adjustment logic in rtsp_stream::cmd_announce()
  opus_stream_config_t stream_configs[MAX_STREAM_CONFIG] {
    {
      SAMPLE_RATE,
      2,
      1,
      1,
      platf::speaker::map_stereo,
      96000,
    },
    {
      SAMPLE_RATE,
      2,
      1,
      1,
      platf::speaker::map_stereo,
      512000,
    },
    {
      SAMPLE_RATE,
      6,
      4,
      2,
      platf::speaker::map_surround51,
      256000,
    },
    {
      SAMPLE_RATE,
      6,
      6,
      0,
      platf::speaker::map_surround51,
      1536000,
    },
    {
      SAMPLE_RATE,
      8,
      5,
      3,
      platf::speaker::map_surround71,
      450000,
    },
    {
      SAMPLE_RATE,
      8,
      8,
      0,
      platf::speaker::map_surround71,
      2048000,
    },
  };

  // §REVIEW-1215 R001：open_capture 與 is_audio_ctx_sink_available 共用同一個選 sink 規則：
  // config::audio.sink 優先，空字串時才退回 ctx.sink.host
  static const std::string *preferred_sink(const audio_ctx_t &ctx) {
    return config::audio.sink.empty() ? &ctx.sink.host : &config::audio.sink;
  }

  void encodeThread(sample_queue_t samples, config_t config, void *channel_data) {
    auto packets = mail::man->queue<packet_t>(mail::audio_packets);
    const int stream_index = map_stream(config.channels, config.flags[config_t::HIGH_QUALITY]);
    auto stream = stream_configs[stream_index];
    if (config.flags[config_t::CUSTOM_SURROUND_PARAMS]) {
      apply_surround_params(stream, config.customStreamParams);
    }
    // 外地場次的高品質立體聲用 256 kbps（區網不變）。stream 是這條執行緒自己的複本，全域表不動
    if (const int bitrate = audio_remote_rate::bitrate(stream_index == HIGH_STEREO, stream.bitrate, config.flags[config_t::REMOTE_LINK]);
        bitrate != stream.bitrate) {
      BOOST_LOG(info) << "[VIPLE-AUD-RATE] remote link: Opus "sv << stream.bitrate / 1000 << " -> "sv << bitrate / 1000 << " kbps"sv;
      stream.bitrate = bitrate;
    }

    // Encoding takes place on this thread
    platf::set_thread_name("audio::encode");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    opus_t opus {opus_multistream_encoder_create(
      stream.sampleRate,
      stream.channelCount,
      stream.streams,
      stream.coupledStreams,
      stream.mapping,
      OPUS_APPLICATION_RESTRICTED_LOWDELAY,
      nullptr
    )};

    // §REVIEW-1103：client 給的 surroundParams（例如 coupled > streams）會讓 opus 回 NULL，
    // 接著 ctl(NULL) 就讓 server 崩潰；建立失敗就結束這條音訊串流。
    if (!opus) {
      BOOST_LOG(error) << "Couldn't create Opus encoder: "sv << stream.channelCount << " channels, "sv
                       << stream.streams << " streams, "sv << stream.coupledStreams << " coupled"sv;
      packets->stop();

      return;
    }

    opus_multistream_encoder_ctl(opus.get(), OPUS_SET_BITRATE(stream.bitrate));
    opus_multistream_encoder_ctl(opus.get(), OPUS_SET_VBR(0));

    BOOST_LOG(info) << "Opus initialized: "sv << stream.sampleRate / 1000 << " kHz, "sv
                    << stream.channelCount << " channels, "sv
                    << stream.bitrate / 1000 << " kbps (total), LOWDELAY"sv;

    auto frame_size = config.packetDuration * stream.sampleRate / 1000;
    while (auto sample = samples->pop()) {
      buffer_t packet {1400};

      int bytes = opus_multistream_encode_float(opus.get(), sample->data(), frame_size, std::begin(packet), (opus_int32) packet.size());
      if (bytes < 0) {
        BOOST_LOG(error) << "Couldn't encode audio: "sv << opus_strerror(bytes);
        packets->stop();

        return;
      }

      packet.fake_resize(bytes);
      packets->raise(channel_data, std::move(packet));

      // §Q.r1 diag: 確認 encodeThread 有在 push packet
      {
        // §REVIEW-1215 R001：多場 session 的音訊編碼執行緒會同時進來，旗標改用 atomic 避免資料競爭
        static std::atomic_bool encode_once {false};
        if (!encode_once.exchange(true, std::memory_order_relaxed)) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q.r1 encodeThread: first audio packet pushed"
                          << " bytes=" << bytes;
        }
      }
    }
  }

  // §AUD-MON：擷取健康檢查的參數。
  //   上游的擷取在主機沒出聲時本來就不送封包（沒有 CONTINUOUS_AUDIO 時 WASAPI 直接逾時），client 光看
  //   「多久沒收到音訊」分不出「沒聲音」和「擷取壞了」。這裡改在 server 端比對：播放裝置的音量計顯示
  //   有在出聲、擷取卻連續幾秒都拿不到有聲音的樣本，才算異常。
  constexpr auto kMonMeterInterval = 250ms;  ///< 讀音量計的間隔
  constexpr auto kMonWindow = 1s;  ///< 一個判定窗
  constexpr float kMonPlayingPeak = 0.01f;  ///< 音量計峰值 ≥ −40 dBFS 算「有在出聲」
  constexpr float kMonAudibleSample = 1e-4f;  ///< 擷取樣本絕對值超過這個算「拿到聲音」（比上面低 40 dB）
  constexpr int kMonStallWindows = 5;  ///< 連續幾個判定窗異常才重建擷取
  constexpr int kMonReportAfterTries = 3;  ///< 連續重建幾次都沒好才通知 client
  constexpr int kMonRetryEvery = 6;  ///< 通知之後，每隔幾次異常（約 30 秒）再重建一次

  // LD-016：共用音訊控制就地重建時用的鎖。is_audio_ctx_sink_available（display_device 的執行緒）會同時讀
  // ctx.control／ctx.sink，所以兩邊都在這把鎖裡。control 只會從空變成有值，擷取執行緒都先經過
  // ensure_audio_control 才讀它。
  static std::mutex &audio_ctx_mutex() {
    static std::mutex m;
    return m;
  }

  // ctx.control 是空的（start_audio_control 時拿不到端點）就重建一次。回 true＝現在有可用的控制。
  static bool ensure_audio_control(audio_ctx_t &ctx) {
    std::lock_guard lock {audio_ctx_mutex()};
    if (ctx.control) {
      return true;
    }
    auto control = platf::audio_control();
    if (!control) {
      return false;
    }
    auto sink = control->sink_info();
    if (!sink) {
      return false;
    }
    ctx.sink = std::move(*sink);
    ctx.control = std::move(control);
    BOOST_LOG(info) << "[VIPLE-AUD-INIT] audio control re-created"sv;
    return true;
  }

  static bool has_audible_sample(const std::vector<float> &buf) {
    for (auto v : buf) {
      if (v > kMonAudibleSample || v < -kMonAudibleSample) {
        return true;
      }
    }
    return false;
  }

  long long capture_clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  void capture(safe::mail_t mail, config_t config, void *channel_data, std::shared_ptr<capture_stats_t> stats) {
    auto shutdown_event = mail->event<bool>(mail::shutdown);
    auto status_queue = mail->queue<int>(mail::audio_status);
    // §LOGFIX-1215 LD-007：擷取狀態給音訊心跳（0x5512）用。呼叫端沒給（單元測試）就什麼都不記。
    auto set_state = [&stats](audio_hb::capture_state_e st) {
      if (stats) {
        stats->state.store(st, std::memory_order_relaxed);
      }
    };
    auto tick = [&stats]() {
      if (stats) {
        stats->last_tick_ms.store(capture_clock_ms(), std::memory_order_relaxed);
      }
    };
    if (!config::audio.stream) {
      set_state(audio_hb::capture_disabled);
      shutdown_event->view();
      return;
    }
    // 之後不論從哪裡返回，都算擷取結束（這一場不會再有聲音）
    auto exited_guard = util::fail_guard([&]() {
      set_state(audio_hb::capture_exited);
    });
    set_state(audio_hb::capture_reinit);
    auto stream = stream_configs[map_stream(config.channels, config.flags[config_t::HIGH_QUALITY])];
    if (config.flags[config_t::CUSTOM_SURROUND_PARAMS]) {
      apply_surround_params(stream, config.customStreamParams);
    }

    auto ref = get_audio_ctx_ref();
    if (!ref) {
      return;
    }

    auto frame_size = config.packetDuration * stream.sampleRate / 1000;
    bool host_audio = config.flags[config_t::HOST_AUDIO];
    bool continuous_audio = config.flags[config_t::CONTINUOUS_AUDIO];
    if (stats) {
#if defined(__linux__)
      // Linux 的監看來源在沒有任何播放時也持續給靜音樣本（12-15 在 pipewire-pulse 實測），所以沒有封包＝故障
      stats->continuous.store(true, std::memory_order_relaxed);
#else
      stats->continuous.store(continuous_audio, std::memory_order_relaxed);
#endif
    }

    // 做一次完整的初始化（控制介面 → 選 sink → 必要時切換預設 sink → 開擷取）。失敗時 why 填原因、回空指標。
    auto open_capture = [&](const char *&why) -> std::unique_ptr<platf::mic_t> {
      // LD-016：開場時拿不到預設端點的話，共用的音訊控制在 start_audio_control 就被清掉了。這裡就地重建。
      if (!ensure_audio_control(*ref.get())) {
        why = "no-audio-control";
        return nullptr;
      }
      auto &control = ref->control;

      // Order of priority:
      // 1. Virtual sink
      // 2. Audio sink
      // 3. Host
      // §REVIEW-1215 R001：與 is_audio_ctx_sink_available 共用 preferred_sink（audio_sink 優先，空字串才退回 host）
      const std::string *sink = preferred_sink(*ref.operator->());

      // Prefer the virtual sink if host playback is disabled or there's no other sink
      if (ref->sink.null && (!config.flags[config_t::HOST_AUDIO] || sink->empty())) {
        auto &null = *ref->sink.null;
        switch (stream.channelCount) {
          case 2:
            sink = &null.stereo;
            break;
          case 6:
            sink = &null.surround51;
            break;
          case 8:
            sink = &null.surround71;
            break;
        }
      }

      // Only the first to start a session may change the default sink
      if (!ref->sink_flag->exchange(true, std::memory_order_acquire)) {
        // If the selected sink is different than the current one, change sinks.
        ref->restore_sink = ref->sink.host != *sink;
        if (ref->restore_sink) {
          if (control->set_sink(*sink)) {
            // 這次沒換成，下次重試要再換一次
            ref->sink_flag->store(false, std::memory_order_release);
            why = "set-sink";
            return nullptr;
          }
        }
      }

      auto mic = control->microphone(stream.mapping, stream.channelCount, stream.sampleRate, frame_size, continuous_audio, host_audio);
      if (!mic) {
        why = "microphone";
      }
      return mic;
    };

    // LD-016（2026-11-30）：以前失敗一次就整場等到結束（實例 BR9Q4Z：開機 38 秒內開場，預設端點還沒出現，
    // 整場 21 分鐘無聲）。改成場次存續期間以 1、2、5、10、10…秒重試；log 只在原因改變時印。
    // 失敗時 capture 不可以提早返回：audioThread 返回就會把整場串流停掉，所以一定等到 shutdown。
    audio_retry::state_t retry;
    const auto retry_started = std::chrono::steady_clock::now();
    std::unique_ptr<platf::mic_t> mic;
    while (true) {
      const char *why = "unknown";
      mic = open_capture(why);
      if (mic) {
        break;
      }
      const bool first = retry.failures == 0;
      const bool changed = retry.note_failure(why);
      const auto delay = retry.next_delay();
      if (first) {
        BOOST_LOG(error) << "[VIPLE-AUD-INIT] Unable to initialize audio capture (reason="sv << why
                         << "); the stream has no audio until it succeeds, retrying in "sv << delay.count() << " ms"sv;
        status_queue->raise((int) status_e::init_failed);
      } else if (changed) {
        BOOST_LOG(warning) << "[VIPLE-AUD-INIT] audio capture still failing (reason="sv << why << ", try "sv
                           << retry.failures << "), retrying every "sv << delay.count() << " ms"sv;
      }
      const auto wait_started = std::chrono::steady_clock::now();
      if (shutdown_event->view(delay)) {
        BOOST_LOG(info) << "[VIPLE-AUD-INIT] stream ended while audio capture was unavailable (tries "sv << retry.failures << ')';
        return;
      }
      if (std::chrono::steady_clock::now() - wait_started < delay / 2) {
        // view 沒等就回來＝事件已經停掉（場次在拆了），不要變成忙迴圈
        return;
      }
    }

    auto &control = ref->control;

    if (retry.recovered()) {
      const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - retry_started);
      BOOST_LOG(info) << "[VIPLE-AUD-INIT] audio capture initialized after "sv << retry.failures << " failed tries ("sv
                      << took.count() << " ms)"sv;
      status_queue->raise((int) status_e::recovered);
    }

    // Capture takes place on this thread
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    auto samples = std::make_shared<sample_queue_t::element_type>(30);
    std::thread thread {encodeThread, samples, config, channel_data};

    auto fg = util::fail_guard([&]() {
      samples->stop();
      thread.join();

      shutdown_event->view();
    });

    int samples_per_frame = frame_size * stream.channelCount;

    auto reinit_mic = [&]() {
      set_state(audio_hb::capture_reinit);
      mic.reset();
      // §REVIEW-1215 R001：已確認 mail::shutdown 事件只會以 raise(true) 結束、不會呼叫 stop()；view(5s) 逾時回空值，所以失敗時每 5 秒重試，不會忙迴圈
      do {
        mic = control->microphone(stream.mapping, stream.channelCount, stream.sampleRate, frame_size, continuous_audio, host_audio);
        if (!mic) {
          BOOST_LOG(warning) << "Couldn't re-initialize audio input"sv;
        }
      } while (!mic && !shutdown_event->view(5s));
      if (mic) {
        tick();
        set_state(audio_hb::capture_running);
      }
    };

    // §LOGFIX-1215 LD-007：擷取中途出錯（Windows 的 Wait／GetBuffer 失敗、Linux 的 pa_simple_read 失敗，
    // 例如音訊服務重啟）以前直接 return：擷取執行緒整場結束、不重建、也不通知 client，之後整場沒聲音。
    // 改成等一段時間後重建。等待沿用開場初始化的節奏（1、2、5、10、10…秒），所以裝置一直壞著也不會忙迴圈；
    // 等待用 shutdown_event，場次結束時馬上退出。拿到樣本或正常逾時（主機沒聲音）才算恢復、計數歸零。
    constexpr int kErrReportAfterTries = 3;  ///< 連續出錯幾次才通知 client
    audio_retry::state_t err_retry;
    bool err_reported = false;  // 已經因為連續出錯通知過 client stalled

    tick();
    set_state(audio_hb::capture_running);

    // §AUD-MON 狀態
    const bool mon_supported = mic->render_peak().has_value();
    if (mon_supported) {
      BOOST_LOG(info) << "[VIPLE-AUD-MON] capture health check active"sv;
      // 重試後才成功時上面已經送了 recovered：client 只看最新的一筆，這裡再送 monitoring 會把「已恢復」蓋掉
      if (!retry.recovered()) {
        status_queue->raise((int) status_e::monitoring);
      }
    } else {
      BOOST_LOG(info) << "[VIPLE-AUD-MON] no render peak meter on this platform, capture health check disabled"sv;
    }
    auto mon_next_meter = std::chrono::steady_clock::now();
    auto mon_window_start = mon_next_meter;
    bool mon_win_playing = false;  // 這個判定窗內音量計有沒有看到聲音
    bool mon_win_captured = false;  // 這個判定窗內擷取有沒有拿到聲音
    float mon_win_peak = 0.0f;
    int mon_stalled_windows = 0;
    int mon_tries = 0;  // 連續因異常重建擷取的次數（擷取拿到聲音就歸零）
    bool mon_reported = false;  // 已經通知 client stalled

    // §PERF-R3（2026-11-26）：緩衝放到迴圈外。主機沒出聲（沒有 CONTINUOUS_AUDIO）時 sample() 每個裝置週期逾時一次，
    // 原本每次都配置並清零一塊、逾時就丟掉；現在逾時的那一塊留給下一輪。送出去（move 進佇列）之後下一輪 resize 會重新配置，
    // 與原本相同。內容不受影響：各平台的 sample() 回 ok 時整塊覆寫，逾時的內容本來就不用。
    std::vector<float> sample_buffer;
    while (!shutdown_event->peek()) {
      sample_buffer.resize(samples_per_frame);

      auto status = mic->sample(sample_buffer);
      tick();

      // §AUD-MON：每次迭代都要跑（逾時也是），所以放在 switch 之前。
      // 主機沒出聲時 sample() 每個裝置週期（Windows 共用模式約 10 ms）逾時一次，迴圈不會卡住；
      // 判定只看時間（250 ms 讀音量計、1 s 判定窗），不數逾時次數，所以逾時週期長短不影響結果。
      // （§REVIEW-1103 之前 Windows 的逾時誤算成約 100 ms，判定一樣正確。）
      if (mon_supported && mic) {
        auto now = std::chrono::steady_clock::now();
        if (status == platf::capture_e::ok && !mon_win_captured && has_audible_sample(sample_buffer)) {
          mon_win_captured = true;
        }
        if (now >= mon_next_meter) {
          mon_next_meter = now + kMonMeterInterval;
          if (auto peak = mic->render_peak(); peak && *peak >= kMonPlayingPeak) {
            mon_win_playing = true;
            mon_win_peak = std::max(mon_win_peak, *peak);
          }
        }
        if (now - mon_window_start >= kMonWindow) {
          bool do_reinit = false;
          if (mon_win_captured) {
            if (mon_reported) {
              BOOST_LOG(info) << "[VIPLE-AUD-MON] capture recovered"sv;
              status_queue->raise((int) status_e::recovered);
              mon_reported = false;
            }
            mon_stalled_windows = 0;
            mon_tries = 0;
          } else if (mon_win_playing) {
            if (++mon_stalled_windows >= kMonStallWindows) {
              mon_stalled_windows = 0;
              ++mon_tries;
              BOOST_LOG(warning) << "[VIPLE-AUD-MON] host is playing audio (peak "sv << mon_win_peak
                                 << ") but capture got nothing for "sv << kMonStallWindows << " s (try "sv << mon_tries << ')';
              if (mon_tries >= kMonReportAfterTries && !mon_reported) {
                BOOST_LOG(error) << "[VIPLE-AUD-MON] capture still silent after "sv << mon_tries << " re-initializations, notifying client"sv;
                status_queue->raise((int) status_e::stalled);
                mon_reported = true;
              }
              do_reinit = mon_tries <= kMonReportAfterTries || (mon_tries % kMonRetryEvery) == 0;
            }
          } else {
            // 主機沒出聲：什麼都不判斷（重建次數保留，靜音不算恢復）
            mon_stalled_windows = 0;
          }
          mon_window_start = now;
          mon_win_playing = false;
          mon_win_captured = false;
          mon_win_peak = 0.0f;

          if (do_reinit) {
            BOOST_LOG(info) << "[VIPLE-AUD-MON] re-initializing audio capture"sv;
            reinit_mic();
            if (!mic) {
              return;  // shutdown 期間沒重建成功
            }
            mon_window_start = std::chrono::steady_clock::now();
            continue;
          }
        }
      }

      // 只有真的拿到樣本才算恢復。Windows 靜音時每個裝置週期回一次 timeout，拿它當恢復的話，
      // 「重建後能等、一有聲音就出錯」的裝置永遠到不了連續 3 次、client 收不到 stalled。
      if (status == platf::capture_e::ok && err_retry.failures > 0) {
        BOOST_LOG(info) << "[VIPLE-AUD-MON] capture working again after "sv << err_retry.failures << " error(s)"sv;
        if (err_reported) {
          status_queue->raise((int) status_e::recovered);
          err_reported = false;
        }
        err_retry = {};
      }

      switch (status) {
        case platf::capture_e::ok:
          break;
        case platf::capture_e::timeout:
          continue;
        case platf::capture_e::reinit:
          BOOST_LOG(info) << "Reinitializing audio capture"sv;
          reinit_mic();
          if (!mic) {
            return;
          }
          continue;
        default:
          {
            err_retry.note_failure("capture-error");
            const auto delay = err_retry.next_delay();
            BOOST_LOG(warning) << "[VIPLE-AUD-MON] capture error, re-initializing in "sv << delay.count() << " ms (try "sv
                               << err_retry.failures << ')';
            if (err_retry.failures >= kErrReportAfterTries && !err_reported) {
              BOOST_LOG(error) << "[VIPLE-AUD-MON] capture keeps failing after "sv << err_retry.failures
                               << " tries, notifying client"sv;
              status_queue->raise((int) status_e::stalled);
              err_reported = true;
            }
            set_state(audio_hb::capture_reinit);
            const auto wait_started = std::chrono::steady_clock::now();
            if (shutdown_event->view(delay)) {
              BOOST_LOG(info) << "[VIPLE-AUD-MON] stream ended while waiting to re-initialize audio capture"sv;
              return;
            }
            if (std::chrono::steady_clock::now() - wait_started < delay / 2) {
              // view 沒等就回來＝事件已經停掉（場次在拆了），不要變成忙迴圈
              return;
            }
            reinit_mic();
            if (!mic) {
              return;  // shutdown 期間沒重建成功
            }
            continue;
          }
      }

      samples->raise(std::move(sample_buffer));
    }
  }

  audio_ctx_ref_t get_audio_ctx_ref() {
    static auto control_shared {safe::make_shared<audio_ctx_t>(start_audio_control, stop_audio_control)};
    return control_shared.ref();
  }

  bool is_audio_ctx_sink_available(const audio_ctx_t &ctx) {
    std::lock_guard lock {audio_ctx_mutex()};
    if (!ctx.control) {
      return false;
    }

    // §REVIEW-1215 R001：檢查實際會用的 sink（open_capture 的規則：audio_sink 優先，空字串才退回 host）
    const std::string *sink = preferred_sink(ctx);
    if (sink->empty()) {
      return false;
    }

    return ctx.control->is_sink_available(*sink);
  }

  int map_stream(int channels, bool quality) {
    int shift = quality ? 1 : 0;
    switch (channels) {
      case 2:
        return STEREO + shift;
      case 6:
        return SURROUND51 + shift;
      case 8:
        return SURROUND71 + shift;
    }
    return STEREO;
  }

  int start_audio_control(audio_ctx_t &ctx) {
    auto fg = util::fail_guard([]() {
      BOOST_LOG(warning) << "There will be no audio"sv;
    });

    ctx.sink_flag = std::make_unique<std::atomic_bool>(false);

    // The default sink has not been replaced yet.
    ctx.restore_sink = false;

    if (!(ctx.control = platf::audio_control())) {
      return 0;
    }

    auto sink = ctx.control->sink_info();
    if (!sink) {
      // Let the calling code know it failed
      ctx.control.reset();
      return 0;
    }

    ctx.sink = std::move(*sink);

    fg.disable();
    return 0;
  }

  void stop_audio_control(audio_ctx_t &ctx) {
    // restore audio-sink if applicable
    if (!ctx.restore_sink) {
      return;
    }

    // Change back to the host sink, unless there was none
    // §REVIEW-1215 R001：這裡是還原開場前的 host sink，語意與 open_capture／is_audio_ctx_sink_available 的選 sink 規則不同，維持原樣
    const std::string &sink = ctx.sink.host.empty() ? config::audio.sink : ctx.sink.host;
    if (!sink.empty()) {
      // Best effort, it's allowed to fail
      ctx.control->set_sink(sink);
    }
  }

  void apply_surround_params(opus_stream_config_t &stream, const stream_params_t &params) {
    stream.channelCount = params.channelCount;
    stream.streams = params.streams;
    stream.coupledStreams = params.coupledStreams;
    stream.mapping = params.mapping;
  }
}  // namespace audio
