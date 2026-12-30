/**
 * @file src/display_device.cpp
 * @brief Definitions for display device handling.
 */
// header include
#include "display_device.h"

// lib includes
#include <boost/algorithm/string.hpp>
#include <display_device/audio_context_interface.h>
#include <display_device/file_settings_persistence.h>
#include <display_device/json.h>
#include <display_device/retry_scheduler.h>
#include <display_device/settings_manager_interface.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

// local includes
#include "audio.h"
#include "display_mode_pick.h"
#include "fruc_display_rate.h"
#include "platform/common.h"
#include "rtsp.h"

// platform-specific includes
#ifdef _WIN32
  #include <display_device/windows/settings_manager.h>
  #include <display_device/windows/win_api_layer.h>
  #include <display_device/windows/win_display_device.h>
  #include <windows.h>  // §H.4-SNAP：EnumDisplaySettingsW
#endif
#if defined(_WIN32) || defined(__linux__)
  #include "fruc_display_learn.h"
#endif

namespace display_device {
  namespace {
    constexpr std::chrono::milliseconds DEFAULT_RETRY_INTERVAL {5000};

    /**
     * @brief A global for the settings manager interface and other settings whose lifetime is managed by `display_device::init(...)`.
     */
    struct {
      std::mutex mutex {};
      std::chrono::milliseconds config_revert_delay {0};
      std::unique_ptr<RetryScheduler<SettingsManagerInterface>> sm_instance {nullptr};
    } DD_DATA;

    /**
     * @brief Helper class for capturing audio context when the API demands it.
     *
     * The capture is needed to be done in case some of the displays are going
     * to be deactivated before the stream starts. In this case the audio context
     * will be captured for this display and can be restored once it is turned back.
     */
    class sunshine_audio_context_t: public AudioContextInterface {
    public:
      [[nodiscard]] bool capture() override {
        return context_scheduler.execute([](auto &audio_context, auto &stop_token) {
          // §RES-FALLBACK：上一次失敗的套用留下的 release 重試要先停掉，否則會把這次抓的 context 標成 released 再丟掉
          stop_token.requestStop();
          if (audio_context && audio_context->released) {
            // 還沒真的放掉（sink 還沒回來）：沿用同一份，不讓共用音訊 ctx 重啟、保留開場前抓到的 host sink
            audio_context->released = false;
            audio_context->retry_counter = 15;
            return true;
          }

          // Explicitly releasing the context first in case it was not release yet so that it can be potentially cleaned up.
          audio_context = boost::none;
          audio_context = audio_context_t {};

          // Always say that we have captured it successfully as otherwise the settings change procedure will be aborted.
          return true;
        });
      }

      [[nodiscard]] bool isCaptured() const override {
        return context_scheduler.execute([](const auto &audio_context) {
          if (audio_context) {
            // In case we still have context we need to check whether it was released or not.
            // If it was released we can pretend that we no longer have it as it will be immediately cleaned up in `capture` method before we acquire new context.
            return !audio_context->released;
          }

          return false;
        });
      }

      void release() override {
        context_scheduler.schedule([](auto &audio_context, auto &stop_token) {
          if (audio_context) {
            audio_context->released = true;

            const auto *audio_ctx_ptr = audio_context->audio_ctx_ref.get();
            if (audio_ctx_ptr && !audio::is_audio_ctx_sink_available(*audio_ctx_ptr) && audio_context->retry_counter > 0) {
              // It is possible that the audio sink is not immediately available after the display is turned on.
              // Therefore, we will hold on to the audio context a little longer, until it is either available
              // or we time out.
              --audio_context->retry_counter;
              return;
            }
          }

          audio_context = boost::none;
          stop_token.requestStop();
        },
                                   SchedulerOptions {.m_sleep_durations = {2s}});
      }

    private:
      struct audio_context_t {
        /**
         * @brief A reference to the audio context that will automatically extend the audio session.
         * @note It is auto-initialized here for convenience.
         */
        decltype(audio::get_audio_ctx_ref()) audio_ctx_ref {audio::get_audio_ctx_ref()};

        /**
         * @brief Will be set to true if the capture was released, but we still have to keep the context around, because the device is not available.
         */
        bool released {false};

        /**
         * @brief How many times to check if the audio sink is available before giving up.
         */
        int retry_counter {15};
      };

      RetryScheduler<boost::optional<audio_context_t>> context_scheduler {std::make_unique<boost::optional<audio_context_t>>(boost::none)};
    };

    /**
     * @brief Convert string to unsigned int.
     * @note For random reason there is std::stoi, but not std::stou...
     * @param value String to be converted
     * @return Parsed unsigned integer.
     */
    unsigned int stou(const std::string &value) {
      unsigned long result {std::stoul(value)};
      if (result > std::numeric_limits<unsigned int>::max()) {
        throw std::out_of_range("stou");
      }
      return (int) result;
    }

    /**
     * @brief Parse resolution value from the string.
     * @param input String to be parsed.
     * @param output Reference to output variable to fill in.
     * @returns True on successful parsing (empty string allowed), false otherwise.
     *
     * @examples
     * std::optional<Resolution> resolution;
     * if (parse_resolution_string("1920x1080", resolution)) {
     *   if (resolution) {
     *     BOOST_LOG(info) << "Value was specified";
     *   }
     *   else {
     *     BOOST_LOG(info) << "Value was empty";
     *   }
     * }
     * @examples_end
     */
    bool parse_resolution_string(const std::string &input, std::optional<Resolution> &output) {
      const std::string trimmed_input {boost::algorithm::trim_copy(input)};
      const std::regex resolution_regex {R"(^(\d+)x(\d+)$)"};

      if (std::smatch match; std::regex_match(trimmed_input, match, resolution_regex)) {
        try {
          output = Resolution {
            stou(match[1].str()),
            stou(match[2].str())
          };
          return true;
        } catch (const std::out_of_range &) {
          BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << " (number out of range).";
        } catch (const std::exception &err) {
          BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << ":\n"
                           << err.what();
        }
      } else {
        if (trimmed_input.empty()) {
          output = std::nullopt;
          return true;
        }

        BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << R"(. It must match a "1920x1080" pattern!)";
      }

      return false;
    }

    /**
     * @brief Parse refresh rate value from the string.
     * @param input String to be parsed.
     * @param output Reference to output variable to fill in.
     * @param allow_decimal_point Specify whether the decimal point is allowed or not.
     * @returns True on successful parsing (empty string allowed), false otherwise.
     *
     * @examples
     * std::optional<FloatingPoint> refresh_rate;
     * if (parse_refresh_rate_string("59.95", refresh_rate)) {
     *   if (refresh_rate) {
     *     BOOST_LOG(info) << "Value was specified";
     *   }
     *   else {
     *     BOOST_LOG(info) << "Value was empty";
     *   }
     * }
     * @examples_end
     */
    bool parse_refresh_rate_string(const std::string &input, std::optional<FloatingPoint> &output, const bool allow_decimal_point = true) {
      static const auto is_zero {[](const auto &character) {
        return character == '0';
      }};
      const std::string trimmed_input {boost::algorithm::trim_copy(input)};
      const std::regex refresh_rate_regex {allow_decimal_point ? R"(^(\d+)(?:\.(\d+))?$)" : R"(^(\d+)$)"};

      if (std::smatch match; std::regex_match(trimmed_input, match, refresh_rate_regex)) {
        try {
          // Here we are trimming zeros from the string to possibly reduce out of bounds case
          std::string trimmed_match_1 {boost::algorithm::trim_left_copy_if(match[1].str(), is_zero)};
          if (trimmed_match_1.empty()) {
            trimmed_match_1 = "0"s;  // Just in case ALL the string is full of zeros, we want to leave one
          }

          std::string trimmed_match_2;
          if (allow_decimal_point && match[2].matched) {
            trimmed_match_2 = boost::algorithm::trim_right_copy_if(match[2].str(), is_zero);
          }

          if (!trimmed_match_2.empty()) {
            // We have a decimal point and will have to split it into numerator and denominator.
            // For example:
            //   59.995:
            //     numerator = 59995
            //     denominator = 1000

            // §REVIEW-1215 R002：小數超過 9 位時 10^n 超出 unsigned int，原本的轉型是未定義行為；丟 out_of_range 走既有錯誤路徑。
            if (trimmed_match_2.size() > 9) {
              throw std::out_of_range("denominator");
            }

            // We are essentially removing the decimal point here: 59.995 -> 59995
            const std::string numerator_str {trimmed_match_1 + trimmed_match_2};
            const auto numerator {stou(numerator_str)};

            // Here we are counting decimal places and calculating denominator: 10^decimal_places
            const auto denominator {static_cast<unsigned int>(std::pow(10, trimmed_match_2.size()))};

            output = Rational {numerator, denominator};
          } else {
            // We do not have a decimal point, just a valid number.
            // For example:
            //   60:
            //     numerator = 60
            //     denominator = 1
            output = Rational {stou(trimmed_match_1), 1};
          }
          return true;
        } catch (const std::out_of_range &) {
          BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << " (number out of range).";
        } catch (const std::exception &err) {
          BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << ":\n"
                           << err.what();
        }
      } else {
        if (trimmed_input.empty()) {
          output = std::nullopt;
          return true;
        }

        BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << ". Must have a pattern of " << (allow_decimal_point ? R"("123" or "123.456")" : R"("123")") << "!";
      }

      return false;
    }

    /**
     * @brief Parse device preparation option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @returns Parsed device preparation value we need to use.
     *          Empty optional if no preparation nor configuration shall take place.
     *
     * @examples
     * const config::video_t &video_config { config::video };
     * const auto device_prep_option = parse_device_prep_option(video_config);
     * @examples_end
     */
    std::optional<SingleDisplayConfiguration::DevicePreparation> parse_device_prep_option(const config::video_t &video_config) {
      using enum config::video_t::dd_t::config_option_e;
      using enum SingleDisplayConfiguration::DevicePreparation;

      switch (video_config.dd.configuration_option) {
        case verify_only:
          return VerifyOnly;
        case ensure_active:
          return EnsureActive;
        case ensure_primary:
          return EnsurePrimary;
        case ensure_only_display:
          return EnsureOnlyDisplay;
        case disabled:
          break;
      }

      return std::nullopt;
    }

    /**
     * @brief Parse resolution option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a display config object that will be modified on success.
     * @returns True on successful parsing, false otherwise.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = parse_resolution_option(video_config, *launch_session, config);
     * @examples_end
     */
    bool parse_resolution_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      using resolution_option_e = config::video_t::dd_t::resolution_option_e;
      using config_option_e = config::video_t::dd_t::config_option_e;

      // When ensure_only_display is set, the admin explicitly wants full display control.
      // Apply resolution changes even if the client didn't enable "Optimize game settings".
      bool force_apply = (video_config.dd.configuration_option == config_option_e::ensure_only_display);

      switch (video_config.dd.resolution_option) {
        case resolution_option_e::automatic:
          {
            if (!session.enable_sops && !force_apply) {
              BOOST_LOG(warning) << R"(Sunshine is configured to change resolution automatically, but the "Optimize game settings" is not set in the client! Resolution will not be changed.)";
            } else if (session.width >= 0 && session.height >= 0) {
              config.m_resolution = Resolution {
                static_cast<unsigned int>(session.width),
                static_cast<unsigned int>(session.height)
              };
            } else {
              BOOST_LOG(error) << "Resolution provided by client session config is invalid: " << session.width << "x" << session.height;
              return false;
            }
            break;
          }
        case resolution_option_e::manual:
          {
            if (!session.enable_sops && !force_apply) {
              BOOST_LOG(warning) << R"(Sunshine is configured to change resolution manually, but the "Optimize game settings" is not set in the client! Resolution will not be changed.)";
            } else {
              if (!parse_resolution_string(video_config.dd.manual_resolution, config.m_resolution)) {
                BOOST_LOG(error) << "Failed to parse manual resolution string!";
                return false;
              }

              if (!config.m_resolution) {
                BOOST_LOG(error) << "Manual resolution must be specified!";
                return false;
              }
            }
            break;
          }
        case resolution_option_e::disabled:
          break;
      }

      return true;
    }

    /**
     * @brief Parse refresh rate option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a config object that will be modified on success.
     * @returns True on successful parsing, false otherwise.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = parse_refresh_rate_option(video_config, *launch_session, config);
     * @examples_end
     */
    bool parse_refresh_rate_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      using refresh_rate_option_e = config::video_t::dd_t::refresh_rate_option_e;

      switch (video_config.dd.refresh_rate_option) {
        case refresh_rate_option_e::automatic:
          {
            if (session.fps >= 0) {
              config.m_refresh_rate = Rational {static_cast<unsigned int>(session.fps), 1};
            } else {
              BOOST_LOG(error) << "FPS value provided by client session config is invalid: " << session.fps;
              return false;
            }
            break;
          }
        case refresh_rate_option_e::manual:
          {
            if (!parse_refresh_rate_string(video_config.dd.manual_refresh_rate, config.m_refresh_rate)) {
              BOOST_LOG(error) << "Failed to parse manual refresh rate string!";
              return false;
            }

            if (!config.m_refresh_rate) {
              BOOST_LOG(error) << "Manual refresh rate must be specified!";
              return false;
            }
            break;
          }
        case refresh_rate_option_e::disabled:
          break;
      }

      return true;
    }

    /**
     * @brief Parse HDR option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @returns Parsed HDR state value we need to switch to.
     *          Empty optional if no action is required.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     * const auto hdr_option = parse_hdr_option(video_config, *launch_session);
     * @examples_end
     */
    std::optional<HdrState> parse_hdr_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
      using hdr_option_e = config::video_t::dd_t::hdr_option_e;

      switch (video_config.dd.hdr_option) {
        case hdr_option_e::automatic:
          return session.enable_hdr ? HdrState::Enabled : HdrState::Disabled;
        case hdr_option_e::disabled:
          break;
      }

      return std::nullopt;
    }

    /**
     * @brief Indicates which remapping fields and config structure shall be used.
     */
    enum class remapping_type_e {
      mixed,  ///! Both reseolution and refresh rate may be remapped
      resolution_only,  ///! Only resolution will be remapped
      refresh_rate_only  ///! Only refresh rate will be remapped
    };

    /**
     * @brief Determine the ramapping type from the user config.
     * @param video_config User's video related configuration.
     * @returns Enum value if remapping can be performed, null optional if remapping shall be skipped.
     */
    std::optional<remapping_type_e> determine_remapping_type(const config::video_t &video_config) {
      using dd_t = config::video_t::dd_t;
      const bool auto_resolution {video_config.dd.resolution_option == dd_t::resolution_option_e::automatic};
      const bool auto_refresh_rate {video_config.dd.refresh_rate_option == dd_t::refresh_rate_option_e::automatic};

      if (auto_resolution && auto_refresh_rate) {
        return remapping_type_e::mixed;
      }

      if (auto_resolution) {
        return remapping_type_e::resolution_only;
      }

      if (auto_refresh_rate) {
        return remapping_type_e::refresh_rate_only;
      }

      return std::nullopt;
    }

    /**
     * @brief Contains remapping data parsed from the string values.
     */
    struct parsed_remapping_entry_t {
      std::optional<Resolution> requested_resolution;
      std::optional<FloatingPoint> requested_fps;
      std::optional<Resolution> final_resolution;
      std::optional<FloatingPoint> final_refresh_rate;
    };

    /**
     * @brief Check if resolution is to be mapped based on remmaping type.
     * @param type Remapping type to check.
     * @returns True if resolution is to be mapped, false otherwise.
     */
    bool is_resolution_mapped(const remapping_type_e type) {
      return type == remapping_type_e::resolution_only || type == remapping_type_e::mixed;
    }

    /**
     * @brief Check if FPS is to be mapped based on remmaping type.
     * @param type Remapping type to check.
     * @returns True if FPS is to be mapped, false otherwise.
     */
    bool is_fps_mapped(const remapping_type_e type) {
      return type == remapping_type_e::refresh_rate_only || type == remapping_type_e::mixed;
    }

    /**
     * @brief Parse the remapping entry from the config into an internal structure.
     * @param entry Entry to parse.
     * @param type Specify which entry fields should be parsed.
     * @returns Parsed structure or null optional if a necessary field could not be parsed.
     */
    std::optional<parsed_remapping_entry_t> parse_remapping_entry(const config::video_t::dd_t::mode_remapping_entry_t &entry, const remapping_type_e type) {
      parsed_remapping_entry_t result {};

      if (is_resolution_mapped(type) && (!parse_resolution_string(entry.requested_resolution, result.requested_resolution) ||
                                         !parse_resolution_string(entry.final_resolution, result.final_resolution))) {
        return std::nullopt;
      }

      if (is_fps_mapped(type) && (!parse_refresh_rate_string(entry.requested_fps, result.requested_fps, false) ||
                                  !parse_refresh_rate_string(entry.final_refresh_rate, result.final_refresh_rate))) {
        return std::nullopt;
      }

      return result;
    }

    /**
     * @brief Remap the the requested display mode based on the config.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a config object that will be modified on success.
     * @returns True if the remapping was performed or skipped, false if remapping has failed due to invalid config.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = remap_display_mode_if_needed(video_config, *launch_session, config);
     * @examples_end
     */
    bool remap_display_mode_if_needed(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      const auto remapping_type {determine_remapping_type(video_config)};
      if (!remapping_type) {
        return true;
      }

      const auto &remapping_list {[&]() {
        using enum remapping_type_e;

        switch (*remapping_type) {
          case resolution_only:
            return video_config.dd.mode_remapping.resolution_only;
          case refresh_rate_only:
            return video_config.dd.mode_remapping.refresh_rate_only;
          case mixed:
          default:
            return video_config.dd.mode_remapping.mixed;
        }
      }()};

      if (remapping_list.empty()) {
        BOOST_LOG(debug) << "No values are available for display mode remapping.";
        return true;
      }
      BOOST_LOG(debug) << "Trying to remap display modes...";

      const auto entry_to_string {[type = *remapping_type](const config::video_t::dd_t::mode_remapping_entry_t &entry) {
        const bool mapping_resolution {is_resolution_mapped(type)};
        const bool mapping_fps {is_fps_mapped(type)};

        // clang-format off
        return (mapping_resolution ? "  - requested resolution: "s + entry.requested_resolution + "\n" : "") +
               (mapping_fps ?        "  - requested FPS: "s + entry.requested_fps + "\n" : "") +
               (mapping_resolution ? "  - final resolution: "s + entry.final_resolution + "\n" : "") +
               (mapping_fps ?        "  - final refresh rate: "s + entry.final_refresh_rate : "");
        // clang-format on
      }};

      for (const auto &entry : remapping_list) {
        const auto parsed_entry {parse_remapping_entry(entry, *remapping_type)};
        if (!parsed_entry) {
          BOOST_LOG(error) << "Failed to parse remapping entry from:\n"
                           << entry_to_string(entry);
          return false;
        }

        if (!parsed_entry->final_resolution && !parsed_entry->final_refresh_rate) {
          BOOST_LOG(error) << "At least one final value must be set for remapping display modes! Entry:\n"
                           << entry_to_string(entry);
          return false;
        }

        if (!session.enable_sops && (parsed_entry->requested_resolution || parsed_entry->final_resolution)) {
          BOOST_LOG(warning) << R"(Skipping remapping entry, because the "Optimize game settings" is not set in the client! Entry:\n)"
                             << entry_to_string(entry);
          continue;
        }

        // Note: at this point config should already have parsed resolution set.
        if (parsed_entry->requested_resolution && parsed_entry->requested_resolution != config.m_resolution) {
          BOOST_LOG(verbose) << "Skipping remapping because requested resolutions do not match! Entry:\n"
                             << entry_to_string(entry);
          continue;
        }

        // Note: at this point config should already have parsed refresh rate set.
        if (parsed_entry->requested_fps && parsed_entry->requested_fps != config.m_refresh_rate) {
          BOOST_LOG(verbose) << "Skipping remapping because requested FPS do not match! Entry:\n"
                             << entry_to_string(entry);
          continue;
        }

        BOOST_LOG(info) << "Remapping requested display mode. Entry:\n"
                        << entry_to_string(entry);
        if (parsed_entry->final_resolution) {
          config.m_resolution = parsed_entry->final_resolution;
        }
        if (parsed_entry->final_refresh_rate) {
          config.m_refresh_rate = parsed_entry->final_refresh_rate;
        }
        break;
      }

      return true;
    }

    /**
     * @brief Construct a settings manager interface to manage display device settings.
     * @param persistence_filepath File location for saving persistent state.
     * @param video_config User's video related configuration.
     * @return An interface or nullptr if the OS does not support the interface.
     */
    std::unique_ptr<SettingsManagerInterface> make_settings_manager([[maybe_unused]] const std::filesystem::path &persistence_filepath, [[maybe_unused]] const config::video_t &video_config) {
#ifdef _WIN32
      return std::make_unique<SettingsManager>(
        std::make_shared<WinDisplayDevice>(std::make_shared<WinApiLayer>()),
        std::make_shared<sunshine_audio_context_t>(),
        std::make_unique<PersistentState>(
          std::make_shared<FileSettingsPersistence>(persistence_filepath)
        ),
        WinWorkarounds {
          .m_hdr_blank_delay = video_config.dd.wa.hdr_toggle_delay != std::chrono::milliseconds::zero() ? std::make_optional(video_config.dd.wa.hdr_toggle_delay) : std::nullopt
        }
      );
#else
      return nullptr;
#endif
    }

    /**
     * @brief Defines the "revert config" algorithms.
     */
    enum class revert_option_e {
      try_once,  ///< Try reverting once and then abort.
      try_indefinitely,  ///< Keep trying to revert indefinitely.
      try_indefinitely_with_delay  ///< Keep trying to revert indefinitely, but delay the first try by some amount of time.
    };

    /**
     * @brief Reverts the configuration based on the provided option.
     * @note This is function does not lock mutex.
     */
    void revert_configuration_unlocked(const revert_option_e option) {
      if (!DD_DATA.sm_instance) {
        // Platform is not supported, nothing to do.
        return;
      }

      // Note: by default the executor function is immediately executed in the calling thread. With delay, we want to avoid that.
      SchedulerOptions scheduler_option {.m_sleep_durations = {DEFAULT_RETRY_INTERVAL}};
      if (option == revert_option_e::try_indefinitely_with_delay && DD_DATA.config_revert_delay > std::chrono::milliseconds::zero()) {
        scheduler_option.m_sleep_durations = {DD_DATA.config_revert_delay, DEFAULT_RETRY_INTERVAL};
        scheduler_option.m_execution = SchedulerOptions::Execution::ScheduledOnly;
      }

      DD_DATA.sm_instance->schedule([try_once = (option == revert_option_e::try_once), tried_out_devices = std::set<std::string> {}](auto &settings_iface, auto &stop_token) mutable {
        if (try_once) {
          std::ignore = settings_iface.revertSettings();
          stop_token.requestStop();
          return;
        }

        auto available_devices {[&settings_iface]() {
          const auto devices {settings_iface.enumAvailableDevices()};
          std::set<std::string> parsed_devices;

          std::transform(
            std::begin(devices),
            std::end(devices),
            std::inserter(parsed_devices, std::end(parsed_devices)),
            [](const auto &device) {
              return device.m_device_id + " - " + device.m_friendly_name;
            }
          );

          return parsed_devices;
        }()};
        if (available_devices == tried_out_devices) {
          BOOST_LOG(debug) << "Skipping reverting configuration, because no newly added/removed devices were detected since last check. Currently available devices:\n"
                           << toJson(available_devices);
          return;
        }

        using enum SettingsManagerInterface::RevertResult;
        if (const auto result {settings_iface.revertSettings()}; result == Ok) {
          stop_token.requestStop();
          return;
        } else if (result == ApiTemporarilyUnavailable) {
          // Do nothing and retry next time
          return;
        }

        // If we have failed to revert settings then we will try to do it next time only if a device was added/removed
        BOOST_LOG(warning) << "Failed to revert display device configuration (will retry once devices are added or removed). Enabling all of the available devices:\n"
                           << toJson(available_devices);
        tried_out_devices.swap(available_devices);
      },
                                    scheduler_option);
    }
  }  // namespace

  std::unique_ptr<platf::deinit_t> init(const std::filesystem::path &persistence_filepath, const config::video_t &video_config) {
    std::lock_guard lock {DD_DATA.mutex};
    // We can support re-init without any issues, however we should make sure to clean up first!
    revert_configuration_unlocked(revert_option_e::try_once);
    DD_DATA.config_revert_delay = video_config.dd.config_revert_delay;
    DD_DATA.sm_instance = nullptr;

    // If we fail to create settings manager, this means platform is not supported, and
    // we will need to provided error-free pass-trough in other methods
    if (auto settings_manager {make_settings_manager(persistence_filepath, video_config)}) {
      DD_DATA.sm_instance = std::make_unique<RetryScheduler<SettingsManagerInterface>>(std::move(settings_manager));

      const auto available_devices {DD_DATA.sm_instance->execute([](auto &settings_iface) {
        return settings_iface.enumAvailableDevices();
      })};
      BOOST_LOG(info) << "Currently available display devices:\n"
                      << toJson(available_devices);

      // In case we have failed to revert configuration before shutting down, we should
      // do it now.
      revert_configuration_unlocked(revert_option_e::try_indefinitely);
    }

    class deinit_t: public platf::deinit_t {
    public:
      ~deinit_t() override {
        std::lock_guard lock {DD_DATA.mutex};
        try {
          // This may throw if used incorrectly. At the moment this will not happen, however
          // in case some unforeseen changes are made that could raise an exception,
          // we definitely don't want this to happen in destructor. Especially in the
          // deinit_t where the outcome does not really matter.
          revert_configuration_unlocked(revert_option_e::try_once);
        } catch (std::exception &err) {
          BOOST_LOG(fatal) << err.what();
        }

        DD_DATA.sm_instance = nullptr;
      }
    };

    return std::make_unique<deinit_t>();
  }

  std::string map_output_name(const std::string &output_name) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Fallback to giving back the output name if the platform is not supported.
      return output_name;
    }

    return DD_DATA.sm_instance->execute([&output_name](auto &settings_iface) {
      return settings_iface.getDisplayName(output_name);
    });
  }

#ifdef _WIN32
  namespace {
    double refresh_rate_hz(const std::optional<FloatingPoint> &rate) {
      if (!rate) {
        return 0.0;
      }
      if (const auto *rational {std::get_if<Rational>(&*rate)}; rational) {
        return rational->m_denominator ? static_cast<double>(rational->m_numerator) / rational->m_denominator : 0.0;
      }
      return std::get<double>(*rate);
    }

    // 呼叫端必須先把裝置清單存在區域變數再傳入，不可傳暫時物件。
    const EnumeratedDevice *find_target_device(const EnumeratedDeviceList &devices, const std::string &device_id) {
      for (const auto &d : devices) {
        const bool match = device_id.empty() ? (d.m_info && d.m_info->m_primary) : d.m_device_id == device_id;
        if (match) {
          return &d;
        }
      }
      return nullptr;
    }

    std::vector<display_mode_pick::entry_t> list_modes(const std::string &display_name) {
      std::vector<display_mode_pick::entry_t> modes;
      if (display_name.empty()) {
        return modes;
      }
      const std::wstring wname(display_name.begin(), display_name.end());  // \\.\DISPLAYn 是 ASCII
      DEVMODEW dm {};
      dm.dmSize = sizeof(dm);
      for (DWORD i = 0; EnumDisplaySettingsW(wname.c_str(), i, &dm); ++i) {
        if (dm.dmPelsWidth != 0 && dm.dmPelsHeight != 0 && dm.dmDisplayFrequency > 1 &&
            !(dm.dmDisplayFlags & DM_INTERLACED)) {
          modes.push_back({static_cast<unsigned int>(dm.dmPelsWidth), static_cast<unsigned int>(dm.dmPelsHeight), static_cast<unsigned int>(dm.dmDisplayFrequency)});
        }
        dm = {};
        dm.dmSize = sizeof(dm);
      }
      return modes;
    }

    // §H.4-SNAP（2026-10-01）：client 要求的更新率不在目標顯示器該解析度的模式表裡（例：XR runtime
    // 實際 72／20 Hz、VDD 只有 60/90/120/144/165/244）時，Windows 設定模式會整個失敗（1610），
    // 連解析度都不切。改成把「顯示器」更新率對到模式表裡 ≥ 要求值的最小者（沒有就取最高）；
    // 編碼 fps 仍照 client 要求（擷取端自己節拍），只有顯示器模式被調整。
    // 2026-12-05：要求的「解析度」不在模式表裡時也一樣整個失敗（例：1280x720@30），之後照桌面原本的模式串流。
    // 這時改設表裡最接近的解析度（更新率再照上面的規則挑），編碼的解析度仍照 client 要求。挑法在 display_mode_pick.h。
    SingleDisplayConfiguration snap_display_mode(const SingleDisplayConfiguration &config, const EnumeratedDeviceList &devices) {
      if (!config.m_refresh_rate && !config.m_resolution) {
        return config;
      }
      const auto *target = find_target_device(devices, config.m_device_id);
      if (!target || target->m_display_name.empty()) {
        return config;
      }

      SingleDisplayConfiguration adjusted {config};
      const double requested_hz = refresh_rate_hz(adjusted.m_refresh_rate);
      unsigned int want_w = adjusted.m_resolution ? adjusted.m_resolution->m_width : 0;
      unsigned int want_h = adjusted.m_resolution ? adjusted.m_resolution->m_height : 0;
      if (!adjusted.m_resolution && target->m_info) {
        want_w = target->m_info->m_resolution.m_width;
        want_h = target->m_info->m_resolution.m_height;
      }
      const auto modes = list_modes(target->m_display_name);
      const auto picked = display_mode_pick::pick(modes, want_w, want_h, requested_hz);
      // 沒有要求解析度（照顯示器目前的解析度）時只處理更新率，跟原本一樣。
      const bool snap_resolution = picked.found && picked.resolution_changed && adjusted.m_resolution;
      const bool snap_refresh = picked.found && adjusted.m_refresh_rate && picked.refresh_changed &&
                                (!picked.resolution_changed || snap_resolution);
      if (snap_resolution) {
        adjusted.m_resolution = Resolution {picked.width, picked.height};
        if (snap_refresh) {
          adjusted.m_refresh_rate = Rational {picked.hz, 1};
        }
        BOOST_LOG(info) << "[VIPLE-RES] dd mode snap: " << want_w << "x" << want_h << " @ " << requested_hz
                        << "Hz not in " << target->m_display_name << " mode list (" << modes.size() << " modes); setting display to "
                        << picked.width << "x" << picked.height << " @ "
                        << (snap_refresh ? static_cast<double>(picked.hz) : requested_hz)
                        << "Hz (0Hz = refresh rate not requested; encode size and fps unchanged)";
        return adjusted;
      }
      if (snap_refresh) {
        adjusted.m_refresh_rate = Rational {picked.hz, 1};
        BOOST_LOG(info) << "[VIPLE-RES] dd refresh snap: " << want_w << "x" << want_h << " @ " << requested_hz
                        << "Hz not in " << target->m_display_name << " mode list; setting display to " << picked.hz
                        << "Hz (encode fps unchanged)";
        return adjusted;
      }
      return config;
    }
  }  // namespace
#endif

#ifdef _WIN32
  namespace {
    /// 查得到目標顯示器的模式表（顯示器已啟用）
    bool has_mode_list(const SingleDisplayConfiguration &config, const EnumeratedDeviceList &devices) {
      const auto *target = find_target_device(devices, config.m_device_id);
      return target && !target->m_display_name.empty() && !list_modes(target->m_display_name).empty();
    }

    void configure_display_doubled(const SingleDisplayConfiguration &doubled, const SingleDisplayConfiguration &single, const std::shared_ptr<fruc_display_learn::target_t> &learned);
  }  // namespace
#endif

  void configure_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
#if defined(_WIN32) || defined(__linux__)
    fruc_display_learn::clear();
#endif
#if defined(__linux__)
    // §FRUC-HOSTHZ：Linux 的虛擬螢幕更新率在 kwin_virtual_display() 決定；開場前先在這裡依遊戲呼叫 begin()，
    // 讓串流執行緒的載入監看看得到同一個目標，虛擬螢幕才不會自己重新猜一次。只學自動更新率、單一遊戲、
    // 不是 VR 的兩倍補幀場次；其他場次剛才已經 clear()。
    const bool automatic = video_config.dd.refresh_rate_option == config::video_t::dd_t::refresh_rate_option_e::automatic;
    // 沒補幀、觀看端鎖住更新率的場次（§VIEW-PHASE）規則同 Windows：單一遊戲看餘裕，桌面先開
    const bool viewer_locked = session.view_phase && session.view_phase_locked;
    if (automatic && !session.vr && (session.single_game || viewer_locked) &&
        fruc_display_rate::may_double(session.fps, session.flat_fruc_srv, session.flat_fruc_triple, viewer_locked)) {
      if (session.single_game) {
        (void) fruc_display_learn::begin(session.appid, session.width, session.height, session.fps, session.resumed);
      } else if (!session.flat_fruc_srv) {
        (void) fruc_display_learn::begin_desktop(session.width, session.height, session.fps, session.resumed);
      }
    }
#endif
    const auto result {parse_configuration(video_config, session)};
    if (const auto *parsed_config {std::get_if<SingleDisplayConfiguration>(&result)}; parsed_config) {
      // §K.dd.fallback v1.5.201 (Fix Q.4)：套用前驗證目標顯示器存在。
      // output_name GUID 對不到實體顯示器（拔除/錯 GUID）時，ensure_only_display
      // 的 Windows 顯示器拓樸 API 會無限卡死 → scheduler thread 阻塞 → 整個服務
      // deadlock（實測 .226 log 停寫 35 分鐘、無法串流）。改成：偵測到指定顯示器
      // 不存在就跳過 DD 設定 + revert + 用預設顯示器繼續串流，而非 brick 服務。
      EnumeratedDeviceList devices;
      if (!parsed_config->m_device_id.empty()) {
        devices = enumerate_devices();
        bool available {false};
        for (const auto &d : devices) {
          if (d.m_device_id == parsed_config->m_device_id) {
            available = true;
            break;
          }
        }
        if (!available) {
          // §K.dd.select: 只印「設定的 id」的話，近似錯誤（大小寫、少大括號、過期 GUID）
          // 無法從單一 log 行分辨，必須再去翻啟動時的裝置 JSON 交叉比對。
          // 一併列出實際列舉到的 id，讓這行警告自己就能定案。
          std::string enumerated;
          for (const auto &d : devices) {
            if (!enumerated.empty()) {
              enumerated += ", ";
            }
            enumerated += d.m_device_id;
            if (!d.m_friendly_name.empty()) {
              enumerated += " (" + d.m_friendly_name + ")";
            }
          }
          BOOST_LOG(warning) << "[VIPLE-DD] §K.dd.fallback: configured display device '"
                             << parsed_config->m_device_id
                             << "' not available — skipping display-device configuration "
                                "and continuing on the default display (avoids Windows API hang). "
                                "Enumerated devices: "
                             << (enumerated.empty() ? std::string {"(none)"} : enumerated);
          revert_configuration();
          return;
        }
      }
#ifdef _WIN32
      if (parsed_config->m_refresh_rate || parsed_config->m_resolution) {
        if (parsed_config->m_device_id.empty()) {
          devices = enumerate_devices();
        }
        // §FRUC-HOSTHZ：主機協力補幀的場次，螢幕開到補完之後的更新率（倍數的規則在 fruc_display_rate.h，跟 Linux 的虛擬螢幕
        // 同一條）。兩倍的場次只有「上一場看到顯示卡有餘裕」的遊戲才開：開垂直同步的遊戲反應時間減半，吃滿顯示卡的反而變慢。
        // 只動「自動」；手動指定、使用者的對應表改過的值，或顯示器給不出來時不碰。
        const bool automatic = video_config.dd.refresh_rate_option == config::video_t::dd_t::refresh_rate_option_e::automatic &&
                               refresh_rate_hz(parsed_config->m_refresh_rate) == session.fps;
        // 沒補幀、觀看端鎖住更新率的場次（§VIEW-PHASE）也適用；這種場次連桌面都開，因為桌面平常很閒。
        const bool viewer_locked = session.view_phase && session.view_phase_locked && !session.vr;
        const bool doubles = automatic && (session.single_game || viewer_locked) &&
                             fruc_display_rate::may_double(session.fps, session.flat_fruc_srv, session.flat_fruc_triple, viewer_locked);
        const auto learned = !doubles             ? nullptr :
                             session.single_game ? fruc_display_learn::begin(session.appid, session.width, session.height, session.fps, session.resumed) :
                             session.flat_fruc_srv ? nullptr :
                                                   fruc_display_learn::begin_desktop(session.width, session.height, session.fps, session.resumed);
        const bool raise = learned && learned->raise;
        const int mult = !automatic           ? 1 :
                         session.flat_fruc_srv ? fruc_display_rate::multiplier(session.fps, true, session.flat_fruc_triple, raise) :
                                                 (raise ? 2 : 1);
        if (mult > 1) {
          auto raised {*parsed_config};
          raised.m_refresh_rate = Rational {static_cast<unsigned int>(session.fps * mult), 1};
          const auto snapped {snap_display_mode(raised, devices)};
          const double hz = refresh_rate_hz(snapped.m_refresh_rate);
          // 顯示器還沒啟用時查不到模式表，snap 會原樣交回要求的值：兩倍的場次要真的在表裡才開
          const bool listed = mult != 2 || has_mode_list(snapped, devices);
          if (listed && fruc_display_rate::usable(hz, session.fps, mult)) {
            BOOST_LOG(info) << "[VIPLE-RES] display refresh " << hz << "Hz for a " << session.fps << " fps stream";
            if (mult == 2) {
              configure_display_doubled(snapped, snap_display_mode(*parsed_config, devices), learned);
            } else {
              configure_display(snapped);
            }
            return;
          }
          BOOST_LOG(info) << "[VIPLE-RES] the display offers " << (listed ? hz : 0.0) << "Hz, not usable for a " << session.fps
                          << " fps stream at " << mult << "x; keeping the stream rate";
        }
        configure_display(snap_display_mode(*parsed_config, devices));
        return;
      }
#endif
      configure_display(*parsed_config);
      return;
    }

    if (const auto *disabled {std::get_if<configuration_disabled_tag_t>(&result)}; disabled) {
      revert_configuration();
      return;
    }

    // Error already logged for failed_to_parse_tag_t case, and we also don't
    // want to revert active configuration in case we have any
  }

#ifdef _WIN32
  namespace {
    /**
     * §H.4-DIAG：套用顯示模式失敗（libdisplaydevice 回 DisplayModePrepFailed）時印一行，說明要求的模式
     * 在不在該裝置的模式表裡。libdisplaydevice 自己只印 Windows 的錯誤碼（實例是 ERROR_GEN_FAILURE，也可能是 1610），看不出是
     * 「模式不在表裡」（上面 §H.4-SNAP 沒有涵蓋到：套用前裝置還沒啟用、列舉不到模式）
     * 還是「在表裡但系統不肯設」。只讀取狀態，不改任何設定。
     * 第一次是在呼叫 configure_display 的執行緒上跑（這時 DD_DATA.mutex 與排程器的鎖都持有），重試才在
     * 排程器的執行緒：只能用傳進來的 settings_iface，不可呼叫 display_device::enumerate_devices()（會鎖死）。
     * 印出來的是實際交給 libdisplaydevice 的模式；前面有 dd mode snap／dd refresh snap 時是對齊後的值。
     * 失敗後由 apply_mode_fallback（§RES-FALLBACK）換模式或只套拓撲。
     */
    void log_mode_apply_failure(const SettingsManagerInterface &settings_iface, const SingleDisplayConfiguration &config) {
      const double requested_hz = refresh_rate_hz(config.m_refresh_rate);
      const auto devices {settings_iface.enumAvailableDevices()};
      const auto *target = find_target_device(devices, config.m_device_id);

      unsigned int want_w = config.m_resolution ? config.m_resolution->m_width : 0;
      unsigned int want_h = config.m_resolution ? config.m_resolution->m_height : 0;
      if (target && !config.m_resolution && target->m_info) {
        // 沒有要求解析度時，libdisplaydevice 沿用目前的解析度、只換更新率。
        want_w = target->m_info->m_resolution.m_width;
        want_h = target->m_info->m_resolution.m_height;
      }

      std::string detail;
      if (!target) {
        detail = "device not enumerated";
      } else if (target->m_display_name.empty()) {
        // 失敗後 libdisplaydevice 會把拓撲還原；裝置原本沒啟用的話這時已經又停用，查不到模式表。
        detail = "device is not active now, mode list unavailable";
      } else {
        const auto modes = list_modes(target->m_display_name);
        detail = target->m_display_name + ": " + display_mode_pick::describe(modes, want_w, want_h, requested_hz);
      }

      BOOST_LOG(warning) << "[VIPLE-RES] dd mode apply failed: tried " << want_w << "x" << want_h << " @ " << requested_hz
                         << "Hz (0 = not requested) on " << (config.m_device_id.empty() ? std::string {"primary display"} : config.m_device_id)
                         << "; " << detail;
    }

    struct device_modes_t {
      unsigned int current_w = 0;
      unsigned int current_h = 0;
      std::vector<display_mode_pick::entry_t> modes;
    };

    // 只能用傳進來的 settings_iface，不可呼叫 display_device::enumerate_devices()（會鎖死）。
    device_modes_t query_device_modes(const SettingsManagerInterface &settings_iface, const SingleDisplayConfiguration &config) {
      device_modes_t out;
      const auto devices {settings_iface.enumAvailableDevices()};
      const auto *target = find_target_device(devices, config.m_device_id);
      if (!target) {
        return out;
      }
      if (target->m_info) {
        out.current_w = target->m_info->m_resolution.m_width;
        out.current_h = target->m_info->m_resolution.m_height;
      }
      out.modes = list_modes(target->m_display_name);
      return out;
    }

    /**
     * §RES-FALLBACK（LD-012）：套用顯示模式回 DisplayModePrepFailed 後，在同一次排程呼叫內
     * 依 next_fallback() 換模式重試，或只套拓撲把顯示器打開。
     * 查核 libdisplaydevice：topology_prep_guard 只還原到該次呼叫開始前的拓撲、setDisplayModes 失敗也會還原，
     * 且不覆寫 persistence；因此 topology_only 成功後再試模式失敗，顯示器仍維持開啟，不需重套 topology_only。
     */
    SettingsManagerInterface::ApplyResult apply_mode_fallback(SettingsManagerInterface &settings_iface, const SingleDisplayConfiguration &config) {
      using ApplyResult = SettingsManagerInterface::ApplyResult;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      const double requested_hz = refresh_rate_hz(config.m_refresh_rate);
      const unsigned int initial_hz = requested_hz > 0.0 ? static_cast<unsigned int>(std::lround(requested_hz)) : 0u;

      const auto initial_query = query_device_modes(settings_iface, config);
      unsigned int want_w = config.m_resolution ? config.m_resolution->m_width : initial_query.current_w;
      unsigned int want_h = config.m_resolution ? config.m_resolution->m_height : initial_query.current_h;

      const auto filter_for_config = [&](std::vector<display_mode_pick::entry_t> raw) {
        if (!config.m_resolution) {
          std::erase_if(raw, [want_w, want_h](const display_mode_pick::entry_t &m) {
            return m.width != want_w || m.height != want_h;
          });
        }
        return raw;
      };

      auto modes = filter_for_config(initial_query.modes);
      std::vector<display_mode_pick::entry_t> tried {{want_w, want_h, initial_hz}};
      bool topology_done = false;
      int attempt = 0;

      for (;;) {
        const bool timed_out = std::chrono::steady_clock::now() >= deadline;
        const auto decision = display_mode_pick::next_fallback(modes, want_w, want_h, requested_hz, tried, topology_done, timed_out);
        if (decision.action == display_mode_pick::fallback_e::give_up) {
          break;
        }
        if (timed_out && decision.action == display_mode_pick::fallback_e::topology_only &&
            display_mode_pick::next_fallback(modes, want_w, want_h, requested_hz, tried, topology_done, false).action == display_mode_pick::fallback_e::try_mode) {
          // 超過 10 秒不再試新模式，但拓撲還沒套過時仍照套一次（與 docs/log_tags.md 一致）
          BOOST_LOG(info) << "[VIPLE-RES] dd mode fallback: 10 s limit reached after " << attempt
                          << " fallback attempt(s); applying the topology only";
        }

        if (decision.action == display_mode_pick::fallback_e::try_mode) {
          SingleDisplayConfiguration candidate {config};
          if (candidate.m_resolution) {
            candidate.m_resolution = Resolution {decision.width, decision.height};
          }
          if (candidate.m_refresh_rate) {
            candidate.m_refresh_rate = Rational {decision.hz, 1};
          }
          ++attempt;
          const auto rc = settings_iface.applySettings(candidate);
          if (rc == ApplyResult::Ok) {
            BOOST_LOG(info) << "[VIPLE-RES] dd mode fallback: applied " << decision.width << "x" << decision.height
                            << " @ " << decision.hz << "Hz instead of " << want_w << "x" << want_h << " @ " << requested_hz
                            << "Hz (attempt " << attempt << ")";
            return ApplyResult::Ok;
          }
          if (rc != ApplyResult::DisplayModePrepFailed) {
            return rc;
          }
          tried.push_back({decision.width, decision.height, decision.hz});
          continue;
        }

        // 只套拓撲（與裝置準備、HDR），拿掉解析度與更新率。
        SingleDisplayConfiguration topo_only {config};
        topo_only.m_resolution.reset();
        topo_only.m_refresh_rate.reset();
        const auto rc = settings_iface.applySettings(topo_only);
        if (rc != ApplyResult::Ok) {
          return rc;
        }
        topology_done = true;

        if (modes.empty()) {
          const auto reopened = query_device_modes(settings_iface, config);
          if (!config.m_resolution && reopened.current_w != 0 && reopened.current_h != 0) {
            want_w = reopened.current_w;
            want_h = reopened.current_h;
            if (!tried.empty() && tried[0].width == 0 && tried[0].height == 0) {
              tried[0].width = want_w;
              tried[0].height = want_h;
            }
          }
          modes = filter_for_config(reopened.modes);
          if (!modes.empty()) {
            continue;
          }
        }
        break;
      }

      if (topology_done) {
        BOOST_LOG(info) << "[VIPLE-RES] dd mode fallback: keeping the display's own mode; the stream is scaled (requested "
                        << want_w << "x" << want_h << " @ " << requested_hz << "Hz)";
        return ApplyResult::Ok;
      }
      return ApplyResult::DisplayModePrepFailed;
    }
  }  // namespace
#endif

#ifdef _WIN32
  namespace {
    /**
     * §PROBE-SLEEP：系統暫時不讓改顯示設定（libdisplaydevice 的 "API is available: false"）。條件是
     * SetDisplayConfig(SDC_VALIDATE | SDC_USE_DATABASE_CURRENT) 失敗：只驗證、不套用目前的設定，正常情況不會失敗。
     * libdisplaydevice 只在 debug 記錯誤碼，這裡用同一個只驗證的呼叫補印一次。實例：系統正在進入睡眠（2026-12-20）。
     */
    void log_api_unavailable() {
      const LONG rc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_VALIDATE | SDC_USE_DATABASE_CURRENT);
      BOOST_LOG(warning) << "[VIPLE-DD] Windows is refusing display configuration changes right now (validate rc=" << rc
                         << "); the display settings will be retried every " << DEFAULT_RETRY_INTERVAL.count()
                         << " ms. Usual causes: the system is going to sleep or waking up, or the desktop is not accessible";
    }
  }  // namespace
#endif

  namespace {
    /// 套用一次；模式設不上去時照備選規則
    template<class Settings>
    SettingsManagerInterface::ApplyResult apply_once(Settings &settings_iface, const SingleDisplayConfiguration &config, bool &unavailable_logged) {
      auto result {settings_iface.applySettings(config)};
#ifdef _WIN32
      if (result == SettingsManagerInterface::ApplyResult::DisplayModePrepFailed) {
        log_mode_apply_failure(settings_iface, config);
        if (config.m_resolution || config.m_refresh_rate) {
          result = apply_mode_fallback(settings_iface, config);
        }
      }
      if (result == SettingsManagerInterface::ApplyResult::ApiTemporarilyUnavailable && !std::exchange(unavailable_logged, true)) {
        log_api_unavailable();  // 重試期間只記第一次
      }
#endif
      return result;
    }

#ifdef _WIN32
    /**
     * §FRUC-HOSTHZ：先試兩倍；設不上去就改套原本的一倍設定，不走「挑接近的模式」（那會停在 100 或 144 Hz，60 張分不平均）。
     * 真的套用成功才標記，學習時才不會把一倍的使用率當成兩倍的。
     */
    void configure_display_doubled(const SingleDisplayConfiguration &doubled, const SingleDisplayConfiguration &single, const std::shared_ptr<fruc_display_learn::target_t> &learned) {
      std::lock_guard lock {DD_DATA.mutex};
      if (!DD_DATA.sm_instance) {
        return;
      }
      DD_DATA.sm_instance->schedule([doubled, single, learned, unavailable_logged = std::make_shared<bool>(false)](auto &settings_iface, auto &stop_token) {
        using ApplyResult = SettingsManagerInterface::ApplyResult;
        auto result = learned->raise ? settings_iface.applySettings(doubled) : ApplyResult::DisplayModePrepFailed;
        if (result == ApplyResult::Ok) {
          learned->raised = true;
        } else if (result == ApplyResult::DisplayModePrepFailed) {
          if (learned->raise) {
            log_mode_apply_failure(settings_iface, doubled);
            BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] the display did not accept twice the stream rate; using the stream rate";
            learned->raise = false;
            fruc_display_learn::unavailable(learned);
          }
          result = apply_once(settings_iface, single, *unavailable_logged);
        } else if (result == ApplyResult::ApiTemporarilyUnavailable && !std::exchange(*unavailable_logged, true)) {
          log_api_unavailable();
        }
        if (result != ApplyResult::ApiTemporarilyUnavailable) {
          stop_token.requestStop();
        }
      },
                                    {.m_sleep_durations = {DEFAULT_RETRY_INTERVAL}});
    }
#endif
  }  // namespace

  void configure_display(const SingleDisplayConfiguration &config) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported, nothing to do.
      return;
    }

    DD_DATA.sm_instance->schedule([config, unavailable_logged = std::make_shared<bool>(false)](auto &settings_iface, auto &stop_token) {
      // We only want to keep retrying in case of a transient errors.
      // In other cases, when we either fail or succeed we just want to stop...
      if (apply_once(settings_iface, config, *unavailable_logged) != SettingsManagerInterface::ApplyResult::ApiTemporarilyUnavailable) {
        stop_token.requestStop();
      }
    },
                                  {.m_sleep_durations = {DEFAULT_RETRY_INTERVAL}});
  }

  void revert_configuration() {
    std::lock_guard lock {DD_DATA.mutex};
    revert_configuration_unlocked(revert_option_e::try_indefinitely_with_delay);
  }

  bool reset_persistence() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported, assume success.
      return true;
    }

    return DD_DATA.sm_instance->execute([](auto &settings_iface, auto &stop_token) {
      // Whatever the outcome is we want to stop interfering with the user,
      // so any schedulers need to be stopped.
      stop_token.requestStop();
      return settings_iface.resetPersistence();
    });
  }

  EnumeratedDeviceList enumerate_devices() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported.
      return {};
    }

    return DD_DATA.sm_instance->execute([](auto &settings_iface) {
      return settings_iface.enumAvailableDevices();
    });
  }

  std::variant<failed_to_parse_tag_t, configuration_disabled_tag_t, SingleDisplayConfiguration> parse_configuration(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
    const auto device_prep {parse_device_prep_option(video_config)};
    if (!device_prep) {
      return configuration_disabled_tag_t {};
    }

    SingleDisplayConfiguration config;
    config.m_device_id = video_config.output_name;
    config.m_device_prep = *device_prep;
    config.m_hdr_state = parse_hdr_option(video_config, session);

    if (!parse_resolution_option(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    if (!parse_refresh_rate_option(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    if (!remap_display_mode_if_needed(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    return config;
  }
}  // namespace display_device
