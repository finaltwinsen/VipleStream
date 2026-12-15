/**
 * @file src/platform/linux/audio.cpp
 * @brief Definitions for audio control on Linux.
 */
// standard includes
#include <bitset>
#include <sstream>
#include <thread>

// lib includes
#include <boost/regex.hpp>
#include <pulse/error.h>
#include <pulse/pulseaudio.h>
#include <pulse/simple.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/thread_safe.h"

namespace platf {
  using namespace std::literals;

  constexpr pa_channel_position_t position_mapping[] {
    PA_CHANNEL_POSITION_FRONT_LEFT,
    PA_CHANNEL_POSITION_FRONT_RIGHT,
    PA_CHANNEL_POSITION_FRONT_CENTER,
    PA_CHANNEL_POSITION_LFE,
    PA_CHANNEL_POSITION_REAR_LEFT,
    PA_CHANNEL_POSITION_REAR_RIGHT,
    PA_CHANNEL_POSITION_SIDE_LEFT,
    PA_CHANNEL_POSITION_SIDE_RIGHT,
  };

  std::string to_string(const char *name, const std::uint8_t *mapping, int channels) {
    std::stringstream ss;

    ss << "rate=48000 sink_name="sv << name << " format=float channels="sv << channels << " channel_map="sv;
    std::for_each_n(mapping, channels - 1, [&ss](std::uint8_t pos) {
      ss << pa_channel_position_to_string(position_mapping[pos]) << ',';
    });

    ss << pa_channel_position_to_string(position_mapping[mapping[channels - 1]]);

    ss << " sink_properties=device.description="sv << name;
    auto result = ss.str();

    BOOST_LOG(debug) << "null-sink args: "sv << result;
    return result;
  }

  struct mic_attr_t: public mic_t {
    util::safe_ptr<pa_simple, pa_simple_free> mic;

    capture_e sample(std::vector<float> &sample_buf) override {
      auto sample_size = sample_buf.size();

      auto buf = sample_buf.data();
      int status;
      if (pa_simple_read(mic.get(), buf, sample_size * sizeof(float), &status)) {
        BOOST_LOG(error) << "pa_simple_read() failed: "sv << pa_strerror(status);

        return capture_e::error;
      }

      return capture_e::ok;
    }
  };

  std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, std::string source_name) {
    auto mic = std::make_unique<mic_attr_t>();

    pa_sample_spec ss {PA_SAMPLE_FLOAT32, sample_rate, (std::uint8_t) channels};
    pa_channel_map pa_map;

    pa_map.channels = channels;
    std::for_each_n(pa_map.map, pa_map.channels, [mapping](auto &channel) mutable {
      channel = position_mapping[*mapping++];
    });

    pa_buffer_attr pa_attr = {
      .maxlength = uint32_t(-1),
      .tlength = uint32_t(-1),
      .prebuf = uint32_t(-1),
      .minreq = uint32_t(-1),
      .fragsize = uint32_t(frame_size * channels * sizeof(float))
    };

    int status;

    mic->mic.reset(
      // §REVIEW-1103：找不到 monitor 時 source_name 是空字串，PulseAudio 會拒絕；空的就傳 NULL 用預設來源
      pa_simple_new(nullptr, "sunshine", pa_stream_direction_t::PA_STREAM_RECORD, source_name.empty() ? nullptr : source_name.c_str(), "sunshine-record", &ss, &pa_map, &pa_attr, &status)
    );

    if (!mic->mic) {
      auto err_str = pa_strerror(status);
      BOOST_LOG(error) << "pa_simple_new() failed: "sv << err_str;
      return nullptr;
    }

    return mic;
  }

  namespace pa {
    template<bool B, class T>
    struct add_const_helper;

    template<class T>
    struct add_const_helper<true, T> {
      using type = const std::remove_pointer_t<T> *;
    };

    template<class T>
    struct add_const_helper<false, T> {
      using type = const T *;
    };

    template<class T>
    using add_const_t = typename add_const_helper<std::is_pointer_v<T>, T>::type;

    template<class T>
    void pa_free(T *p) {
      pa_xfree(p);
    }

    using ctx_t = util::safe_ptr<pa_context, pa_context_unref>;
    // §REVIEW-1215 R006：pa_context 只能由 mainloop 執行緒操作；改用 pa_threaded_mainloop 的鎖來同步
    using loop_t = util::safe_ptr<pa_threaded_mainloop, pa_threaded_mainloop_free>;
    using op_t = util::safe_ptr<pa_operation, pa_operation_unref>;
    using string_t = util::safe_ptr<char, pa_free<char>>;

    constexpr auto kSinkStereo = "sink-sunshine-stereo";
    constexpr auto kSinkSurround51 = "sink-sunshine-surround51";
    constexpr auto kSinkSurround71 = "sink-sunshine-surround71";
    constexpr const char *kNullSinkNames[3] = {kSinkStereo, kSinkSurround51, kSinkSurround71};

    template<class T>
    using cb_simple_t = std::function<void(ctx_t::pointer, add_const_t<T> i)>;

    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, void *userdata) {
      auto &f = *(cb_simple_t<T> *) userdata;

      // Cannot similarly filter on eol here. Unless reported otherwise assume
      // we have no need for special filtering like cb?
      f(ctx, i);
    }

    template<class T>
    using cb_t = std::function<void(ctx_t::pointer, add_const_t<T> i, int eol)>;

    template<class T>
    void cb(ctx_t::pointer ctx, add_const_t<T> i, int eol, void *userdata) {
      auto &f = *(cb_t<T> *) userdata;

      // For some reason, pulseaudio calls this callback after disconnecting
      if (i && eol) {
        return;
      }

      f(ctx, i, eol);
    }

    void cb_i(ctx_t::pointer ctx, std::uint32_t i, void *userdata) {
      auto alarm = (safe::alarm_raw_t<int> *) userdata;

      alarm->ring(i);
    }

    void ctx_state_cb(ctx_t::pointer ctx, void *userdata) {
      auto &f = *(std::function<void(ctx_t::pointer)> *) userdata;

      f(ctx);
    }

    void success_cb(ctx_t::pointer ctx, int status, void *userdata) {
      assert(userdata != nullptr);

      auto alarm = (safe::alarm_raw_t<int> *) userdata;
      alarm->ring(status ? 0 : 1);
    }

    class server_t: public audio_control_t {
      enum ctx_event_e : int {
        ready,
        terminated,
        failed
      };

    public:
      loop_t loop;
      ctx_t ctx;
      std::string requested_sink;

      struct {
        std::uint32_t stereo = PA_INVALID_INDEX;
        std::uint32_t surround51 = PA_INVALID_INDEX;
        std::uint32_t surround71 = PA_INVALID_INDEX;
      } index;

      // §REVIEW-1215 R006：只記自己成功 load 的模組索引，解構只卸載這些；既有／外部建立的 sink 不碰
      std::uint32_t owned[3] = {PA_INVALID_INDEX, PA_INVALID_INDEX, PA_INVALID_INDEX};

      std::unique_ptr<safe::event_t<ctx_event_e>> events;
      std::unique_ptr<std::function<void(ctx_t::pointer)>> events_cb;

      bool loop_running = false;

      int init() {
        events = std::make_unique<safe::event_t<ctx_event_e>>();
        loop.reset(pa_threaded_mainloop_new());
        if (!loop) {
          BOOST_LOG(error) << "Couldn't create pulseaudio mainloop"sv;
          return -1;
        }
        ctx.reset(pa_context_new(pa_threaded_mainloop_get_api(loop.get()), "sunshine"));
        if (!ctx) {
          BOOST_LOG(error) << "Couldn't create pulseaudio context"sv;
          return -1;
        }

        events_cb = std::make_unique<std::function<void(ctx_t::pointer)>>([this](ctx_t::pointer ctx) {
          switch (pa_context_get_state(ctx)) {
            case PA_CONTEXT_READY:
              events->raise(ready);
              break;
            case PA_CONTEXT_TERMINATED:
              BOOST_LOG(debug) << "Pulseadio context terminated"sv;
              events->raise(terminated);
              break;
            case PA_CONTEXT_FAILED:
              BOOST_LOG(debug) << "Pulseadio context failed"sv;
              events->raise(failed);
              break;
            case PA_CONTEXT_CONNECTING:
              BOOST_LOG(debug) << "Connecting to pulseaudio"sv;
            case PA_CONTEXT_UNCONNECTED:
            case PA_CONTEXT_AUTHORIZING:
            case PA_CONTEXT_SETTING_NAME:
              break;
          }
        });

        if (pa_threaded_mainloop_start(loop.get()) < 0) {
          BOOST_LOG(error) << "Couldn't start pulseaudio mainloop"sv;
          return -1;
        }
        loop_running = true;

        // §REVIEW-1215 R006：連線與狀態 callback 也都在 mainloop 鎖內設定
        pa_threaded_mainloop_lock(loop.get());
        pa_context_set_state_callback(ctx.get(), ctx_state_cb, events_cb.get());
        auto status = pa_context_connect(ctx.get(), nullptr, PA_CONTEXT_NOFLAGS, nullptr);
        pa_threaded_mainloop_unlock(loop.get());
        if (status) {
          BOOST_LOG(error) << "Couldn't connect to pulseaudio: "sv << pa_strerror(status);
          return -1;
        }

        auto event = events->pop();
        if (event != ready) {
          BOOST_LOG(error) << "Pulseaudio context initialization failed (event: "sv << (event ? (int) *event : -1) << ')';
          if (ctx) {
            pa_threaded_mainloop_lock(loop.get());
            pa_context_disconnect(ctx.get());
            pa_threaded_mainloop_unlock(loop.get());
          }
          if (loop_running) {
            pa_threaded_mainloop_stop(loop.get());
            loop_running = false;
          }
          return -1;
        }

        return 0;
      }

      std::string context_error() {
        // §REVIEW-1215 R006：從呼叫端執行緒查 context errno 也要在 mainloop 鎖內
        pa_threaded_mainloop_lock(loop.get());
        const int err = pa_context_errno(ctx.get());
        pa_threaded_mainloop_unlock(loop.get());
        const char *text = pa_strerror(err);
        return text ? text : "?";
      }

      int load_null(const char *name, const std::uint8_t *channel_mapping, int channels) {
        auto alarm = safe::make_alarm<int>();
        const std::string args = to_string(name, channel_mapping, channels);

        // §REVIEW-1215 R006：pa_context_* 全部在 pa_threaded_mainloop 的鎖內呼叫
        op_t op;
        int err = 0;
        pa_threaded_mainloop_lock(loop.get());
        op.reset(pa_context_load_module(
          ctx.get(),
          "module-null-sink",
          args.c_str(),
          cb_i,
          alarm.get()
        ));
        if (!op) {
          err = pa_context_errno(ctx.get());
        }
        pa_threaded_mainloop_unlock(loop.get());

        if (!op) {
          BOOST_LOG(error) << "Couldn't create load module operation: "sv << pa_strerror(err);
          return -1;
        }

        alarm->wait();
        return *alarm->status();
      }

      int unload_null(std::uint32_t i) {
        if (i == PA_INVALID_INDEX) {
          return 0;
        }

        auto alarm = safe::make_alarm<int>();

        op_t op;
        int err = 0;
        pa_threaded_mainloop_lock(loop.get());
        op.reset(pa_context_unload_module(ctx.get(), i, success_cb, alarm.get()));
        if (!op) {
          err = pa_context_errno(ctx.get());
        }
        pa_threaded_mainloop_unlock(loop.get());

        if (!op) {
          BOOST_LOG(error) << "Couldn't create unload module operation: "sv << pa_strerror(err);
          return -1;
        }

        alarm->wait();

        if (*alarm->status()) {
          BOOST_LOG(error) << "Couldn't unload null-sink with index ["sv << i << "]: "sv << context_error();
          return -1;
        }

        return 0;
      }

      void unload_owned_null(const char *sink_name, std::uint32_t &owned_index) {
        if (owned_index == PA_INVALID_INDEX) {
          return;
        }
        const std::uint32_t idx = owned_index;
        owned_index = PA_INVALID_INDEX;

        // §REVIEW-1215 R006：卸載前確認同名 sink 仍掛在這個模組索引；被外部移除後索引被重用就不卸載別的模組
        auto alarm = safe::make_alarm<int>();
        bool matches = false;
        cb_t<pa_sink_info *> f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            if (eol < 0) {
              alarm->ring(-1);
              return;
            }
            alarm->ring(0);
            return;
          }
          if (sink_info->owner_module == idx) {
            matches = true;
          }
        };

        op_t op;
        int err = 0;
        pa_threaded_mainloop_lock(loop.get());
        if (pa_context_get_state(ctx.get()) == PA_CONTEXT_READY) {
          op.reset(pa_context_get_sink_info_by_name(ctx.get(), sink_name, cb<pa_sink_info *>, &f));
          if (!op) {
            err = pa_context_errno(ctx.get());
          }
        } else {
          err = pa_context_errno(ctx.get());
        }
        pa_threaded_mainloop_unlock(loop.get());

        if (!op) {
          BOOST_LOG(warning) << "Couldn't verify null-sink module ["sv << idx << "]: "sv << pa_strerror(err);
          return;
        }

        alarm->wait();
        if (*alarm->status() || !matches) {
          return;
        }
        unload_null(idx);
      }

      std::optional<sink_t> sink_info() override {
        auto alarm = safe::make_alarm<int>();

        // §REVIEW-1215 R006：每次 discovery 先重設，sink 被外部移除時不會留下舊的 owner_module
        index.stereo = PA_INVALID_INDEX;
        index.surround51 = PA_INVALID_INDEX;
        index.surround71 = PA_INVALID_INDEX;

        sink_t sink;

        // Count of all virtual sinks that are created by us
        int nullcount = 0;

        cb_t<pa_sink_info *> f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            // §REVIEW-1103：sink_info 為 NULL 時 eol 只會 >0（結束）或 <0（錯誤），原本 !eol 讓錯誤分支成了死碼
            if (eol < 0) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info: "sv << pa_strerror(pa_context_errno(ctx));

              alarm->ring(-1);
              return;
            }

            alarm->ring(0);
            return;
          }

          // Ensure Sunshine won't create a sink that already exists.
          if (!std::strcmp(sink_info->name, kSinkStereo)) {
            index.stereo = sink_info->owner_module;

            ++nullcount;
          } else if (!std::strcmp(sink_info->name, kSinkSurround51)) {
            index.surround51 = sink_info->owner_module;

            ++nullcount;
          } else if (!std::strcmp(sink_info->name, kSinkSurround71)) {
            index.surround71 = sink_info->owner_module;

            ++nullcount;
          }
        };

        op_t op;
        int err = 0;
        pa_threaded_mainloop_lock(loop.get());
        op.reset(pa_context_get_sink_info_list(ctx.get(), cb<pa_sink_info *>, &f));
        if (!op) {
          err = pa_context_errno(ctx.get());
        }
        pa_threaded_mainloop_unlock(loop.get());

        if (!op) {
          BOOST_LOG(error) << "Couldn't create card info operation: "sv << pa_strerror(err);

          return std::nullopt;
        }

        alarm->wait();

        if (*alarm->status()) {
          return std::nullopt;
        }

        auto sink_name = get_default_sink_name();
        sink.host = sink_name;

        if (index.stereo == PA_INVALID_INDEX) {
          if (owned[0] != PA_INVALID_INDEX) {
            unload_owned_null(kSinkStereo, owned[0]);
          }
          index.stereo = load_null(kSinkStereo, speaker::map_stereo, sizeof(speaker::map_stereo));
          if (index.stereo == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for stereo: "sv << context_error();
          } else {
            owned[0] = index.stereo;
            ++nullcount;
          }
        }

        if (index.surround51 == PA_INVALID_INDEX) {
          if (owned[1] != PA_INVALID_INDEX) {
            unload_owned_null(kSinkSurround51, owned[1]);
          }
          index.surround51 = load_null(kSinkSurround51, speaker::map_surround51, sizeof(speaker::map_surround51));
          if (index.surround51 == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for surround-51: "sv << context_error();
          } else {
            owned[1] = index.surround51;
            ++nullcount;
          }
        }

        if (index.surround71 == PA_INVALID_INDEX) {
          if (owned[2] != PA_INVALID_INDEX) {
            unload_owned_null(kSinkSurround71, owned[2]);
          }
          index.surround71 = load_null(kSinkSurround71, speaker::map_surround71, sizeof(speaker::map_surround71));
          if (index.surround71 == PA_INVALID_INDEX) {
            BOOST_LOG(warning) << "Couldn't create virtual sink for surround-71: "sv << context_error();
          } else {
            owned[2] = index.surround71;
            ++nullcount;
          }
        }

        if (sink_name.empty()) {
          BOOST_LOG(warning) << "Couldn't find an active default sink. Continuing with virtual audio only."sv;
        }

        if (nullcount == 3) {
          sink.null = std::make_optional(sink_t::null_t {kSinkStereo, kSinkSurround51, kSinkSurround71});
        }

        return std::make_optional(std::move(sink));
      }

      std::string get_default_sink_name() {
        std::string sink_name;
        auto alarm = safe::make_alarm<int>();

        cb_simple_t<pa_server_info *> server_f = [&](ctx_t::pointer ctx, const pa_server_info *server_info) {
          if (!server_info) {
            BOOST_LOG(error) << "Couldn't get pulseaudio server info: "sv << pa_strerror(pa_context_errno(ctx));
            alarm->ring(-1);
            return;  // §REVIEW-1207：原本沒有 return，下一行就解參考空指標
          }

          if (server_info->default_sink_name) {
            sink_name = server_info->default_sink_name;
          }
          alarm->ring(0);
        };

        op_t server_op;
        int err = 0;
        pa_threaded_mainloop_lock(loop.get());
        server_op.reset(pa_context_get_server_info(ctx.get(), cb<pa_server_info *>, &server_f));
        if (!server_op) {
          err = pa_context_errno(ctx.get());
        }
        pa_threaded_mainloop_unlock(loop.get());
        if (!server_op) {
          BOOST_LOG(error) << "Couldn't create server info operation: "sv << pa_strerror(err);
          return sink_name;
        }

        alarm->wait();
        // No need to check status. If it failed just return default name.
        return sink_name;
      }

      std::string get_monitor_name(const std::string &sink_name) {
        std::string monitor_name;
        auto alarm = safe::make_alarm<int>();

        if (sink_name.empty()) {
          return monitor_name;
        }

        cb_t<pa_sink_info *> sink_f = [&](ctx_t::pointer ctx, const pa_sink_info *sink_info, int eol) {
          if (!sink_info) {
            // §REVIEW-1103：同上，錯誤是 eol < 0
            if (eol < 0) {
              BOOST_LOG(error) << "Couldn't get pulseaudio sink info for ["sv << sink_name
                               << "]: "sv << pa_strerror(pa_context_errno(ctx));
              alarm->ring(-1);
              return;
            }

            alarm->ring(0);
            return;
          }

          if (sink_info->monitor_source_name) {
            monitor_name = sink_info->monitor_source_name;
          }
        };

        op_t sink_op;
        int err = 0;
        pa_threaded_mainloop_lock(loop.get());
        sink_op.reset(pa_context_get_sink_info_by_name(ctx.get(), sink_name.c_str(), cb<pa_sink_info *>, &sink_f));
        if (!sink_op) {
          err = pa_context_errno(ctx.get());
        }
        pa_threaded_mainloop_unlock(loop.get());
        if (!sink_op) {
          BOOST_LOG(error) << "Couldn't create sink info operation: "sv << pa_strerror(err);
          return monitor_name;
        }

        alarm->wait();
        // No need to check status. If it failed just return default name.
        BOOST_LOG(info) << "Found default monitor by name: "sv << monitor_name;
        return monitor_name;
      }

      std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio, [[maybe_unused]] bool host_audio_enabled) override {
        // Sink choice priority:
        // 1. Config sink
        // 2. Last sink swapped to (Usually virtual in this case)
        // 3. Default Sink
        // An attempt was made to always use default to match the switching mechanic,
        // but this happens right after the swap so the default returned by PA was not
        // the new one just set!
        auto sink_name = config::audio.sink;
        if (sink_name.empty()) {
          sink_name = requested_sink;
        }
        if (sink_name.empty()) {
          sink_name = get_default_sink_name();
        }

        return ::platf::microphone(mapping, channels, sample_rate, frame_size, get_monitor_name(sink_name));
      }

      bool is_sink_available(const std::string &sink) override {
        BOOST_LOG(warning) << "audio_control_t::is_sink_available() unimplemented: "sv << sink;
        return true;
      }

      int set_sink(const std::string &sink) override {
        auto alarm = safe::make_alarm<int>();

        BOOST_LOG(info) << "Setting default sink to: ["sv << sink << "]"sv;
        op_t op;
        int err = 0;
        pa_threaded_mainloop_lock(loop.get());
        op.reset(pa_context_set_default_sink(
          ctx.get(),
          sink.c_str(),
          success_cb,
          alarm.get()
        ));
        if (!op) {
          err = pa_context_errno(ctx.get());
        }
        pa_threaded_mainloop_unlock(loop.get());

        if (!op) {
          BOOST_LOG(error) << "Couldn't create set default-sink operation: "sv << pa_strerror(err);
          return -1;
        }

        alarm->wait();
        if (*alarm->status()) {
          BOOST_LOG(error) << "Couldn't set default-sink ["sv << sink << "]: "sv << context_error();

          return -1;
        }

        requested_sink = sink;

        return 0;
      }

      ~server_t() override {
        // §REVIEW-1215 R006：只卸載自己建立且仍存在於同名 sink 的模組
        for (int i = 0; i < 3; ++i) {
          unload_owned_null(kNullSinkNames[i], owned[i]);
        }

        if (loop && loop_running) {
          if (ctx) {
            pa_threaded_mainloop_lock(loop.get());
            pa_context_disconnect(ctx.get());
            pa_threaded_mainloop_unlock(loop.get());
          }
          pa_threaded_mainloop_stop(loop.get());
          loop_running = false;
        }
      }
    };
  }  // namespace pa

  std::unique_ptr<audio_control_t> audio_control() {
    auto audio = std::make_unique<pa::server_t>();

    if (audio->init()) {
      return nullptr;
    }

    return audio;
  }
}  // namespace platf
