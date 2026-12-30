/**
 * @file src/platform/linux/wlgrab.cpp
 * @brief Definitions for wlgrab capture.
 */
// standard includes
#include <atomic>
#include <optional>
#include <thread>

// local includes
#include "src/platform/linux/capture_delay.h"
#include "src/platform/linux/wlr_damage_pace.h"
#include "cuda.h"
#include "misc.h"
#include "probe_identity.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/video.h"
#include "vaapi.h"
#include "vulkan_encode.h"
#include "wayland.h"

using namespace std::literals;

namespace wl {
  static int env_width;
  static int env_height;

  struct img_t: public platf::img_t {
    ~img_t() override {
      delete[] data;
      data = nullptr;
    }
  };

  class wlr_t: public platf::display_t {
  public:
    // §FPS-CHANGE-LINUX：編碼執行緒呼叫，擷取下一次排程就照新的間隔
    void set_client_frame_rate(int fps) override {
      view_phase_reset();  // §VIEW-PHASE 第二輪：換幀率，控制器乾淨重來
      delay.set_fps(fps);
    }

    // §VIEW-PHASE 第二輪：更新率是 wl_mode 事件送來的現成值（init 時留存），0＝沒收到＝不調
    std::uint32_t host_refresh_x100() override {
      return host_refresh_mhz_ / 10;
    }

    // §WLR-DAMAGE：有在用 copy_with_damage 把關就回 true。
    // 讓編碼端的最低幀率與統計判定知道「沒畫面是內容沒動」，不是擷取卡住（portal 同款）。
    bool is_event_driven() override {
      return damage_active_.load(std::memory_order_relaxed);
    }

    /// 綁定的 wlr-screencopy 版本 >= 2 才有 copy_with_damage
    bool damage_capable() const {
      return screencopy_version_ >= 2;
    }

    /// §WLR-DAMAGE：damage 有在把關時畫面靜止就不送新張，與 portal 同樣告訴
    /// 協力補幀的自動停用：節拍由內容決定，不要看出幀間隔來停用。
    std::unique_ptr<platf::avcodec_encode_device_t> apply_content_paced(std::unique_ptr<platf::avcodec_encode_device_t> device) {
      if (device && damage_capable()) {
        device->flat_mv_content_paced = true;
      }
      return device;
    }

    int init(platf::mem_type_e hwdevice_type, const std::string &display_name, const ::video::config_t &config) {
      // calculate frame interval we should capture at
      if (config.framerateX100 > 0) {
        AVRational fps_strict = ::video::framerateX100_to_rational(config.framerateX100);
        delay = std::chrono::nanoseconds(
          (static_cast<int64_t>(fps_strict.den) * 1'000'000'000LL) / fps_strict.num
        );
        BOOST_LOG(info) << "[wlgrab] Requested frame rate [" << fps_strict.num << "/" << fps_strict.den << ", approx. " << av_q2d(fps_strict) << " fps]";
      } else {
        delay = std::chrono::nanoseconds {1s} / config.framerate;
        BOOST_LOG(info) << "[wlgrab] Requested frame rate [" << config.framerate << "fps]";
      }

      mem_type = hwdevice_type;

      if (display.init()) {
        return -1;
      }

      interface.listen(display.registry());

      display.roundtrip();

      // §WLR-DAMAGE：綁定的版本決定能不能用 copy_with_damage（version 2 起），先留存
      screencopy_version_ = interface.screencopy_manager ? zwlr_screencopy_manager_v1_get_version(interface.screencopy_manager) : 0;

      if (!interface[wl::interface_t::XDG_OUTPUT]) {
        BOOST_LOG(error) << "[wlgrab] Missing Wayland wire for xdg_output"sv;
        return -1;
      }

      if (!interface[wl::interface_t::WLR_EXPORT_DMABUF]) {
        BOOST_LOG(error) << "[wlgrab] Missing Wayland wire for wlr-export-dmabuf"sv;
        return -1;
      }

      if (interface.monitors.empty()) {
        BOOST_LOG(error) << "[wlgrab] No monitors found on Wayland display"sv;
        return -1;
      }

      auto monitor = interface.monitors[0].get();

      if (!display_name.empty()) {
        auto streamedMonitor = util::from_view(display_name);

        if (streamedMonitor >= 0 && streamedMonitor < interface.monitors.size()) {
          monitor = interface.monitors[streamedMonitor].get();
        }
      }

      // §REVIEW-1103：下面要用所有螢幕的 viewport 算桌面邏輯尺寸，只 listen 被選的那台時其他螢幕都是 0
      for (auto &monitor_entry : interface.monitors) {
        monitor_entry->listen(interface.output_manager);
      }

      display.roundtrip();

      output = monitor->output;

      offset_x = monitor->viewport.offset_x;
      offset_y = monitor->viewport.offset_y;
      width = monitor->viewport.width;
      height = monitor->viewport.height;

      // §REVIEW-1215 R010：沒收到目前模式（或尺寸為 0）的輸出不可拿來配置影像緩衝區，直接視為初始化失敗。
      if (width <= 0 || height <= 0) {
        BOOST_LOG(error) << "[wlgrab] Selected monitor ["sv << monitor->description << "] has invalid resolution "sv << width << 'x' << height;
        return -1;
      }

      host_refresh_mhz_ = monitor->refresh_mhz > 0 ? static_cast<std::uint32_t>(monitor->refresh_mhz) : 0;  // §VIEW-PHASE 第二輪

      this->env_width = ::wl::env_width;
      this->env_height = ::wl::env_height;

      this->logical_width = monitor->viewport.logical_width;
      this->logical_height = monitor->viewport.logical_height;

      int desktop_logical_width = 0;
      int desktop_logical_height = 0;
      for (auto &monitor_entry : interface.monitors) {
        auto output_monitor = monitor_entry.get();
        desktop_logical_width = std::max(desktop_logical_width, output_monitor->viewport.offset_x + output_monitor->viewport.logical_width);
        desktop_logical_height = std::max(desktop_logical_height, output_monitor->viewport.offset_y + output_monitor->viewport.logical_height);
      }

      this->env_logical_width = desktop_logical_width;
      this->env_logical_height = desktop_logical_height;

      BOOST_LOG(info) << "[wlgrab] Selected monitor ["sv << monitor->description << "] for streaming"sv;
      BOOST_LOG(debug) << "[wlgrab] Offset: "sv << offset_x << 'x' << offset_y;
      BOOST_LOG(debug) << "[wlgrab] Resolution: "sv << width << 'x' << height;
      BOOST_LOG(debug) << "[wlgrab] Logical Resolution: "sv << logical_width << 'x' << logical_height;
      BOOST_LOG(debug) << "[wlgrab] Desktop Resolution: "sv << env_width << 'x' << env_height;
      BOOST_LOG(debug) << "[wlgrab] Logical Desktop Resolution: "sv << env_logical_width << 'x' << env_logical_height;

      return 0;
    }

    int dummy_img(platf::img_t *img) override {
      return 0;
    }

    /**
     * @brief §WLR-DAMAGE：ram／vram 共用的擷取迴圈（轉換由 snapshot_fn 傳入）。
     *
     * 第一張（與重新開始、游標開關改變後）用普通 copy，之後用 copy_with_damage
     * 等合成器送畫面；等不到的請求跨輪保留不重發，逾時只 push(false) 回報，
     * 最久 500 ms（要畫游標時 100 ms）就取消改用普通 copy 抓一張保險並照樣交付。
     * 下一個請求要等到上一張所在的格線＋interval 才發，結帳時刻是「開始抓」那一刻，
     * 所以抓圖慢或晚醒都不會累積誤差。連線斷掉由 dispatch 的 error 分開回報，不空轉。
     */
    template<typename SnapshotFn>
    platf::capture_e run_capture_loop(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor, SnapshotFn &&snapshot_fn) {
      using namespace wlr_damage_pace;
      using steady = std::chrono::steady_clock;

      view_phase_reset();  // §VIEW-PHASE 第二輪：擷取（重新）開始，控制器乾淨重來
      sleep_overshoot_logger.reset();

      pace_t pace;
      pace.reset(damage_capable(), steady::now());
      damage_active_.store(pace.active(), std::memory_order_relaxed);
      dmabuf.cancel_pending();

      // 結束一行：所有離開路徑都走這裡，並把還等著的請求收掉（離開不可留 pending 到下一場）
      auto finish_guard = util::fail_guard([&] {
        dmabuf.cancel_pending();
        damage_active_.store(false, std::memory_order_relaxed);
        BOOST_LOG(info) << "[VIPLE-WLR-DAMAGE] capture stopped version="sv << screencopy_version_;
      });

      if (pace.active()) {
        BOOST_LOG(info) << "[VIPLE-WLR-DAMAGE] damage-gated capture started version="sv << screencopy_version_;
      } else {
        BOOST_LOG(info) << "[VIPLE-WLR-DAMAGE] grabbing every frame (screencopy version "sv << screencopy_version_ << ')';
      }

      const auto maybe_log_stats = [&](steady::time_point now) {
        stats_t st;
        if (pace.take_stats_if_due(now, st)) {
          BOOST_LOG(info) << "[VIPLE-WLR-DAMAGE] stats grabbed="sv << st.grabbed << " idle="sv << st.idle << " insurance="sv << st.insurance;
        }
      };

      // 沒有新畫面的一輪：照 portal 的 timeout 慣例拿一張緩衝、push(false) 回報讓上層能結束；
      // 回 nullopt = 繼續，有值 = 要離開的 capture_e。
      const auto push_idle = [&]() -> std::optional<platf::capture_e> {
        pace.note_idle();
        std::shared_ptr<platf::img_t> img_out;
        if (!pull_free_image_cb(img_out)) {
          return platf::capture_e::interrupted;
        }
        if (!push_captured_image_cb(std::move(img_out), false)) {
          return platf::capture_e::ok;
        }
        return std::nullopt;
      };

      bool awaiting_delivery = false;
      bool frame_is_insurance = false;
      bool next_issue_is_insurance = false;
      steady::time_point pending_since {};
      steady::time_point cycle_issue_at {};
      bool cycle_issue_at_set = false;
      std::int64_t vp_offset_us = 0;
      bool vp_applied = false;

      while (true) {
        auto now = steady::now();
        maybe_log_stats(now);

        if (awaiting_delivery && dmabuf.status == dmabuf_t::READY) {
          const auto *current_frame = dmabuf.current_frame;
          if (!current_frame || current_frame->sd.width != width || current_frame->sd.height != height) {
            return platf::capture_e::reinit;
          }
          const auto at = pending_since;
          const auto arrived_at = now;
          const bool was_insurance = frame_is_insurance;
          awaiting_delivery = false;
          frame_is_insurance = false;
          next_issue_is_insurance = false;
          vp_applied = false;
          cycle_issue_at_set = false;

          std::shared_ptr<platf::img_t> img_out;
          const auto status = snapshot_fn(pull_free_image_cb, img_out);
          switch (status) {
            case platf::capture_e::ok:
              break;
            case platf::capture_e::reinit:
            case platf::capture_e::error:
            case platf::capture_e::interrupted:
              return status;
            default:
              BOOST_LOG(error) << "[wlgrab] Unrecognized capture status ["sv << std::to_underlying(status) << ']';
              return status;
          }
          if (!img_out) {
            BOOST_LOG(error) << "[wlgrab] WLR snapshot reported ok without an image"sv;
            return platf::capture_e::error;
          }
          if (was_insurance) {
            pace.note_insurance_delivered(at, delay.get(), arrived_at);
          } else {
            pace.note_delivered(at, delay.get(), arrived_at);
          }
          if (!push_captured_image_cb(std::move(img_out), true)) {
            return platf::capture_e::ok;
          }
          continue;
        }
        if (dmabuf.status == dmabuf_t::REINIT) {
          return platf::capture_e::reinit;
        }

        const bool cursor_now = *cursor;
        if (pace.note_cursor(cursor_now)) {
          if (dmabuf.has_pending()) {
            // 等待中的請求是用舊的游標設定發的：取消，下一張以普通 copy 重發（pace 已記下）
            dmabuf.cancel_pending();
            awaiting_delivery = false;
          }
          // GBM 重發中（還沒有 pending）換游標也一樣：這一張改用普通 copy 重新結帳，不算保險
          frame_is_insurance = false;
          next_issue_is_insurance = false;
          cycle_issue_at_set = false;
        }

        if (!dmabuf.has_pending()) {
          if (!vp_applied) {
            // §VIEW-PHASE：每交付一張只調一次節拍原點，偏移纏回一個更新週期內
            // （方法同 portal）：觀看端沒協商到時 step 恆為 0，行為與以前相同。
            vp_offset_us += view_phase_step();
            const auto period_ns = host_refresh_mhz_ > 0 ? static_cast<std::int64_t>(1'000'000'000'000LL / host_refresh_mhz_) : delay.get().count();
            if (period_ns > 0) {
              vp_offset_us %= period_ns;
              if (vp_offset_us < 0) {
                vp_offset_us += period_ns;
              }
            }
            vp_applied = true;
            cycle_issue_at_set = false;
          }
          if (!cycle_issue_at_set) {
            cycle_issue_at = pace.cap_due(now, delay.get()) + std::chrono::microseconds(vp_offset_us);
            cycle_issue_at_set = true;
          }
          // §WLR-GBM：被拒的候選重發這一張不等格線（還沒交付過任何東西）；
          // 全部候選失敗則等到重試時刻（至少 1 秒後）才從頭來，期間用下面的 dispatch 等待兼心跳。
          if (dmabuf.status == dmabuf_t::GBM_NEXT) {
            cycle_issue_at = now;
          } else if (dmabuf.status == dmabuf_t::GBM_RETRY) {
            cycle_issue_at = std::max(cycle_issue_at, dmabuf.gbm_retry_at());
          }
          if (now < cycle_issue_at) {
            // 還沒到格線：用 dispatch 等這一段（單次最多 100 ms）順便派送其他事件；
            // 等滿一整段（100 ms）還沒到格線時才回報一輪 idle，接近格線的短等不插假畫面。
            auto remaining = cycle_issue_at - now;
            auto wait_for = remaining;
            constexpr auto max_slice = std::chrono::duration_cast<steady::duration>(k_wait_slice);
            if (wait_for > max_slice) {
              wait_for = max_slice;
            }
            auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(wait_for);
            if (wait_ms < wait_for) {
              wait_ms += 1ms;
            }
            if (wait_ms.count() <= 0) {
              wait_ms = 1ms;
            }
            const bool ends_at_issue = wait_for == remaining;
            if (ends_at_issue) {
              sleep_overshoot_logger.first_point(cycle_issue_at);
            }
            const auto slice_from = now;
            const auto res = display.dispatch(wait_ms);
            if (res == ::wl::display_t::dispatch_e::error) {
              return platf::capture_e::reinit;
            }
            now = steady::now();
            if (ends_at_issue && now >= cycle_issue_at) {
              sleep_overshoot_logger.second_point_now_and_log();
            }
            if (now < cycle_issue_at && now - slice_from >= wait_for) {
              if (auto exit_status = push_idle()) {
                return *exit_status;
              }
            }
            continue;
          }

          const bool with_damage = pace.next_request_kind() == request_e::copy_with_damage;
          const auto at = steady::now();
          if (dmabuf.status == dmabuf_t::GBM_RETRY) {
            dmabuf.reset_gbm_picker();  // 已等滿至少 1 秒：重新列舉並從頭試候選
          }
          dmabuf.listen(interface.screencopy_manager, interface.dmabuf_interface, output, cursor_now, with_damage);
          if (dmabuf.status == dmabuf_t::REINIT) {
            return platf::capture_e::reinit;
          }
          pending_since = at;
          awaiting_delivery = true;
          frame_is_insurance = next_issue_is_insurance;
          next_issue_is_insurance = false;
          continue;
        }

        // 等待中的請求跨呼叫保留：逾時只回報一輪，不重發同一個請求。
        now = steady::now();
        if (!frame_is_insurance && dmabuf.pending_with_damage() && pace.insurance_due(now, cursor_now)) {
          // 太久沒有任何畫面：取消這張等待，改用一次普通 copy 抓一張交付（不比對畫素）
          dmabuf.cancel_pending();
          awaiting_delivery = false;
          pace.mark_plain_copy_next();
          next_issue_is_insurance = true;
          cycle_issue_at_set = false;
          continue;
        }
        {
          const auto res = display.dispatch(k_wait_slice);
          if (res == ::wl::display_t::dispatch_e::error) {
            return platf::capture_e::reinit;
          }
          now = steady::now();
          if (awaiting_delivery && dmabuf.status == dmabuf_t::READY) {
            continue;  // 回到頂端交付，這一張優先於游標開關與保險判斷
          }
          if (res == ::wl::display_t::dispatch_e::timeout) {
            if (!frame_is_insurance && dmabuf.pending_with_damage() && pace.insurance_due(now, cursor_now)) {
              continue;  // 直接由下一輪取消改抓保險，不先多回報一輪 idle
            }
            if (auto exit_status = push_idle()) {
              return *exit_status;
            }
          }
        }
      }
    }

    platf::mem_type_e mem_type;

    platf::capture_delay_t delay;
    std::uint32_t host_refresh_mhz_ = 0;  // §VIEW-PHASE 第二輪：選定螢幕的 wl_mode 更新率
    std::uint32_t screencopy_version_ = 0;  // §WLR-DAMAGE：綁定的 wlr-screencopy 版本（init 留存，0＝還沒綁）
    std::atomic<bool> damage_active_ {false};  // §WLR-DAMAGE：擷取迴圈進行中且有在用 damage 把關（編碼執行緒讀）

    wl::display_t display;
    interface_t interface;
    dmabuf_t dmabuf;

    wl_output *output;
  };

  class wlr_ram_t: public wlr_t {
  public:
    platf::capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
      return run_capture_loop(push_captured_image_cb, pull_free_image_cb, cursor,
                              [this](const pull_free_image_cb_t &pull, std::shared_ptr<platf::img_t> &img_out) {
                                return snapshot(pull, img_out);
                              });
    }

    // dmabuf 已 READY（共用迴圈保證尺寸也對過）才呼叫：只把這一張從 GPU 讀回記憶體交付
    platf::capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out) {
      auto current_frame = dmabuf.current_frame;

      auto rgb_opt = egl::import_source(egl_display.get(), current_frame->sd);

      if (!rgb_opt) {
        return platf::capture_e::reinit;
      }

      if (!pull_free_image_cb(img_out)) {
        return platf::capture_e::interrupted;
      }

      gl::ctx.BindTexture(GL_TEXTURE_2D, (*rgb_opt)->tex[0]);

      // Don't remove these lines, see https://github.com/LizardByte/Sunshine/issues/453
      int h;
      int w;
      gl::ctx.GetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
      gl::ctx.GetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
      BOOST_LOG(debug) << "[wlgrab] width and height: w "sv << w << " h "sv << h;

      gl::ctx.GetTextureSubImage((*rgb_opt)->tex[0], 0, 0, 0, 0, width, height, 1, GL_BGRA, GL_UNSIGNED_BYTE, img_out->height * img_out->row_pitch, img_out->data);
      gl::ctx.BindTexture(GL_TEXTURE_2D, 0);

      img_out->frame_timestamp = current_frame->frame_timestamp;

      return platf::capture_e::ok;
    }

    int init(platf::mem_type_e hwdevice_type, const std::string &display_name, const ::video::config_t &config) {
      if (wlr_t::init(hwdevice_type, display_name, config)) {
        return -1;
      }

      egl_display = egl::make_display(display.get());
      if (!egl_display) {
        return -1;
      }

      auto ctx_opt = egl::make_ctx(egl_display.get());
      if (!ctx_opt) {
        return -1;
      }

      ctx = std::move(*ctx_opt);

      return 0;
    }

    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e pix_fmt) override {
#ifdef SUNSHINE_BUILD_VAAPI
      if (mem_type == platf::mem_type_e::vaapi) {
        return apply_content_paced(va::make_avcodec_encode_device(width, height, false));
      }
#endif

#ifdef SUNSHINE_BUILD_CUDA
      if (mem_type == platf::mem_type_e::cuda) {
        return apply_content_paced(cuda::make_avcodec_encode_device(width, height, false));
      }
#endif

      return apply_content_paced(std::make_unique<platf::avcodec_encode_device_t>());
    }

    std::shared_ptr<platf::img_t> alloc_img() override {
      auto img = std::make_shared<img_t>();
      img->width = width;
      img->height = height;
      img->pixel_pitch = 4;
      img->row_pitch = img->pixel_pitch * width;
      img->data = new std::uint8_t[height * img->row_pitch];

      return img;
    }

    // §PROBE-CACHE-2D：同 wlr_vram_t，但畫面先讀回記憶體再交給編碼裝置
    std::string probe_adapter_identity() override {
      return platf::probe_identity::report(platf::probe_identity::for_backend("wlr"sv, (int) mem_type, "mem"sv));
    }

    egl::display_t egl_display;
    egl::ctx_t ctx;
  };

  class wlr_vram_t: public wlr_t {
  public:
    platf::capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
      return run_capture_loop(push_captured_image_cb, pull_free_image_cb, cursor,
                              [this](const pull_free_image_cb_t &pull, std::shared_ptr<platf::img_t> &img_out) {
                                return snapshot(pull, img_out);
                              });
    }

    // dmabuf 已 READY（共用迴圈保證尺寸也對過）才呼叫：只把這一張的 dmabuf 描述交付（不讀回記憶體）
    platf::capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out) {
      if (!pull_free_image_cb(img_out)) {
        return platf::capture_e::interrupted;
      }
      auto img = (egl::img_descriptor_t *) img_out.get();
      img->reset();

      auto current_frame = dmabuf.current_frame;

      ++sequence;
      img->sequence = sequence;

      img->sd = current_frame->sd;
      img->frame_timestamp = current_frame->frame_timestamp;
      img->y_invert = dmabuf.y_invert;

      // Prevent dmabuf from closing the file descriptors.
      std::fill_n(current_frame->sd.fds, 4, -1);

      return platf::capture_e::ok;
    }

    std::shared_ptr<platf::img_t> alloc_img() override {
      auto img = std::make_shared<egl::img_descriptor_t>();

      img->width = width;
      img->height = height;
      img->sequence = 0;
      img->serial = std::numeric_limits<decltype(img->serial)>::max();
      img->data = nullptr;

      // File descriptors aren't open
      std::fill_n(img->sd.fds, 4, -1);

      return img;
    }

    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e pix_fmt) override {
#ifdef SUNSHINE_BUILD_VAAPI
      if (mem_type == platf::mem_type_e::vaapi) {
        return apply_content_paced(va::make_avcodec_encode_device(width, height, 0, 0, true));
      }
#endif

#ifdef SUNSHINE_BUILD_VULKAN
      if (mem_type == platf::mem_type_e::vulkan) {
        return apply_content_paced(vk::make_avcodec_encode_device_vram(width, height, 0, 0));
      }
#endif

#ifdef SUNSHINE_BUILD_CUDA
      if (mem_type == platf::mem_type_e::cuda) {
        return apply_content_paced(cuda::make_avcodec_gl_encode_device(width, height, 0, 0, wl::capture_node_rdev()));
      }
#endif

      return apply_content_paced(std::make_unique<platf::avcodec_encode_device_t>());
    }

    int dummy_img(platf::img_t *img) override {
      // Empty images are recognized as dummies by the zero sequence number
      return 0;
    }

    // §PROBE-CACHE-2D：wlr-export-dmabuf 說不出畫面在哪張卡，只用整組顯示卡當鍵
    std::string probe_adapter_identity() override {
      return platf::probe_identity::report(platf::probe_identity::for_backend("wlr"sv, (int) mem_type, "dmabuf"sv));
    }

    std::uint64_t sequence {};
  };

}  // namespace wl

namespace platf {
  std::shared_ptr<display_t> wl_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config) {
    if (hwdevice_type != platf::mem_type_e::system && hwdevice_type != platf::mem_type_e::vaapi && hwdevice_type != platf::mem_type_e::cuda && hwdevice_type != platf::mem_type_e::vulkan) {
      BOOST_LOG(error) << "[wlgrab] Could not initialize display with the given hw device type."sv;
      return nullptr;
    }

    if (hwdevice_type == platf::mem_type_e::vaapi || hwdevice_type == platf::mem_type_e::cuda || hwdevice_type == platf::mem_type_e::vulkan) {
      auto wlr = std::make_shared<wl::wlr_vram_t>();
      if (wlr->init(hwdevice_type, display_name, config)) {
        return nullptr;
      }

      return wlr;
    }

    auto wlr = std::make_shared<wl::wlr_ram_t>();
    if (wlr->init(hwdevice_type, display_name, config)) {
      return nullptr;
    }

    return wlr;
  }

  std::vector<std::string> wl_display_names() {
    std::vector<std::string> display_names;

    wl::display_t display;
    if (display.init()) {
      return {};
    }

    wl::interface_t interface;
    interface.listen(display.registry());

    display.roundtrip();

    if (!interface[wl::interface_t::XDG_OUTPUT]) {
      BOOST_LOG(warning) << "[wlgrab] Missing Wayland wire for xdg_output"sv;
      return {};
    }

    if (!interface[wl::interface_t::WLR_EXPORT_DMABUF]) {
      BOOST_LOG(warning) << "[wlgrab] Missing Wayland wire for wlr-export-dmabuf"sv;
      return {};
    }

    wl::env_width = 0;
    wl::env_height = 0;

    for (auto &monitor : interface.monitors) {
      monitor->listen(interface.output_manager);
    }

    display.roundtrip();

    BOOST_LOG(info) << "[wlgrab] -------- Start of Wayland monitor list --------"sv;

    for (int x = 0; x < interface.monitors.size(); ++x) {
      auto monitor = interface.monitors[x].get();

      wl::env_width = std::max(wl::env_width, monitor->viewport.offset_x + monitor->viewport.width);
      wl::env_height = std::max(wl::env_height, monitor->viewport.offset_y + monitor->viewport.height);

      BOOST_LOG(info) << "[wlgrab] Monitor " << x << " is "sv << monitor->name << ": "sv << monitor->description;

      display_names.emplace_back(std::to_string(x));
    }

    BOOST_LOG(info) << "[wlgrab] --------- End of Wayland monitor list ---------"sv;

    return display_names;
  }

}  // namespace platf
