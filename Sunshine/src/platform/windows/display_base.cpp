/**
 * @file src/platform/windows/display_base.cpp
 * @brief Definitions for the Windows display base code.
 */
// standard includes
#include <atomic>
#include <cmath>
#include <format>
#include <thread>

// platform includes
#include <initguid.h>

// lib includes
#include <boost/algorithm/string/join.hpp>
#include <boost/process/v1.hpp>
#include <MinHook.h>

// local includes
#include "utf_utils.h"

// We have to include boost/process/v1.hpp before display.h due to WinSock.h,
// but that prevents the definition of NTSTATUS so we must define it ourself.
typedef long NTSTATUS;

// Definition from the WDK's d3dkmthk.h
typedef enum _D3DKMT_GPU_PREFERENCE_QUERY_STATE: DWORD {
  D3DKMT_GPU_PREFERENCE_STATE_UNINITIALIZED,  ///< The GPU preference isn't initialized.
  D3DKMT_GPU_PREFERENCE_STATE_HIGH_PERFORMANCE,  ///< The highest performing GPU is preferred.
  D3DKMT_GPU_PREFERENCE_STATE_MINIMUM_POWER,  ///< The minimum-powered GPU is preferred.
  D3DKMT_GPU_PREFERENCE_STATE_UNSPECIFIED,  ///< A GPU preference isn't specified.
  D3DKMT_GPU_PREFERENCE_STATE_NOT_FOUND,  ///< A GPU preference isn't found.
  D3DKMT_GPU_PREFERENCE_STATE_USER_SPECIFIED_GPU  ///< A specific GPU is preferred.
} D3DKMT_GPU_PREFERENCE_QUERY_STATE;

#include "capture_device_pool.h"
#include "display.h"
#include "dup_retry.h"
#include "gpu_priority.h"
#include "misc.h"
#include "src/config.h"
#include "src/display_device.h"
#include "src/flat_fruc_gpu_policy.h"
#include "src/globals.h"  // §CLIENT-CURSOR
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/linux/display_linux_vr.h"  // §VR-WIN-RUNTIME：跟 Linux 共用的 runtime 擷取＋CUDA 編碼 display
#include "capture_phase.h"  // §CAP-PHASE：往前拉的時間要還
#include "src/session_rules.h"  // §FPS-CHANGE：capture_rate_needs_update
#include "src/video.h"

namespace platf {
  using namespace std::literals;
}

namespace platf::dxgi {
  namespace bp = boost::process::v1;

  /**
   * DDAPI-specific initialization goes here.
   */
  int duplication_t::init(display_base_t *display, const ::video::config_t &config) {
    HRESULT status;

    // Capture format will be determined from the first call to AcquireNextFrame()
    display->capture_format = DXGI_FORMAT_UNKNOWN;

    // FIXME: Duplicate output on RX580 in combination with DOOM (2016) --> BSOD
    {
      // IDXGIOutput5 is optional, but can provide improved performance and wide color support
      dxgi::output5_t output5 {};
      status = display->output->QueryInterface(IID_IDXGIOutput5, (void **) &output5);
      if (SUCCEEDED(status)) {
        // Ask the display implementation which formats it supports
        auto supported_formats = display->get_supported_capture_formats();
        if (supported_formats.empty()) {
          BOOST_LOG(warning) << "No compatible capture formats for this encoder"sv;
          return -1;
        }

        // We retry a few times, in case we still get an error on reinitialization.
        // 重試間隔看 dup_retry.h：前幾次 50 ms（模式切換一好就接上），最壞情況的總等待與原本的 2 x 200 ms 相同。
        for (int x = 0; x < dup_retry::k_attempts; ++x) {
          // Ensure we can duplicate the current display
          syncThreadDesktop();

          status = output5->DuplicateOutput1((IUnknown *) display->device.get(), 0, supported_formats.size(), supported_formats.data(), &dup);
          if (SUCCEEDED(status)) {
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(dup_retry::delay_ms(x)));
        }

        // We don't retry with DuplicateOutput() because we can hit this codepath when we're racing
        // with mode changes and we don't want to accidentally fall back to suboptimal capture if
        // we get unlucky and succeed below.
        if (FAILED(status)) {
          BOOST_LOG(warning) << "DuplicateOutput1 Failed [0x"sv << util::hex(status).to_string_view() << ']';
          return -1;
        }
      } else {
        BOOST_LOG(warning) << "IDXGIOutput5 is not supported by your OS. Capture performance may be reduced."sv;

        dxgi::output1_t output1 {};
        status = display->output->QueryInterface(IID_IDXGIOutput1, (void **) &output1);
        if (FAILED(status)) {
          BOOST_LOG(error) << "Failed to query IDXGIOutput1 from the output"sv;
          return -1;
        }

        for (int x = 0; x < dup_retry::k_attempts; ++x) {
          // Ensure we can duplicate the current display
          syncThreadDesktop();

          status = output1->DuplicateOutput((IUnknown *) display->device.get(), &dup);
          if (SUCCEEDED(status)) {
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(dup_retry::delay_ms(x)));
        }

        if (FAILED(status)) {
          BOOST_LOG(error) << "DuplicateOutput Failed [0x"sv << util::hex(status).to_string_view() << ']';
          return -1;
        }
      }
    }

    DXGI_OUTDUPL_DESC dup_desc;
    dup->GetDesc(&dup_desc);

    BOOST_LOG(info) << "Desktop resolution ["sv << dup_desc.ModeDesc.Width << 'x' << dup_desc.ModeDesc.Height << ']';
    BOOST_LOG(info) << "Desktop format ["sv << display->dxgi_format_to_string(dup_desc.ModeDesc.Format) << ']';

    display->display_refresh_rate = dup_desc.ModeDesc.RefreshRate;
    double display_refresh_rate_decimal = (double) display->display_refresh_rate.Numerator / display->display_refresh_rate.Denominator;
    BOOST_LOG(info) << "Display refresh rate [" << display_refresh_rate_decimal << "Hz]";
    if (display->client_frame_rate_strict.Numerator > 0) {
      int num = display->client_frame_rate_strict.Numerator;
      int den = display->client_frame_rate_strict.Denominator;
      BOOST_LOG(info) << "Requested frame rate [" << num << "/" << den << " exactly " << av_q2d(AVRational {num, den}) << " fps]";
    } else {
      BOOST_LOG(info) << "Requested frame rate [" << display->client_frame_rate << "fps]";
    }
    display->display_refresh_rate_rounded = lround(display_refresh_rate_decimal);
    return 0;
  }

  capture_e duplication_t::next_frame(DXGI_OUTDUPL_FRAME_INFO &frame_info, std::chrono::milliseconds timeout, resource_t::pointer *res_p) {
    auto capture_status = release_frame();
    if (capture_status != capture_e::ok) {
      return capture_status;
    }

    auto status = dup->AcquireNextFrame(timeout.count(), &frame_info, res_p);

    switch (status) {
      case S_OK:
        // ProtectedContentMaskedOut seems to semi-randomly be TRUE or FALSE even when protected content
        // is on screen the whole time, so we can't just print when it changes. Instead we'll keep track
        // of the last time we printed the warning and print another if we haven't printed one recently.
        if (frame_info.ProtectedContentMaskedOut && std::chrono::steady_clock::now() > last_protected_content_warning_time + 10s) {
          BOOST_LOG(warning) << "Windows is currently blocking DRM-protected content from capture. You may see black regions where this content would be."sv;
          last_protected_content_warning_time = std::chrono::steady_clock::now();
        }

        has_frame = true;
        return capture_e::ok;
      case DXGI_ERROR_WAIT_TIMEOUT:
        return capture_e::timeout;
      case WAIT_ABANDONED:
      case DXGI_ERROR_ACCESS_LOST:
      case DXGI_ERROR_ACCESS_DENIED:
        return capture_e::reinit;
      default:
        BOOST_LOG(error) << "Couldn't acquire next frame [0x"sv << util::hex(status).to_string_view();
        return capture_e::error;
    }
  }

  capture_e duplication_t::reset(dup_t::pointer dup_p) {
    auto capture_status = release_frame();

    dup.reset(dup_p);

    return capture_status;
  }

  capture_e duplication_t::release_frame() {
    if (!has_frame) {
      return capture_e::ok;
    }

    auto status = dup->ReleaseFrame();
    has_frame = false;
    switch (status) {
      case S_OK:
        return capture_e::ok;

      case DXGI_ERROR_INVALID_CALL:
        BOOST_LOG(warning) << "Duplication frame already released";
        return capture_e::ok;

      case DXGI_ERROR_ACCESS_LOST:
        return capture_e::reinit;

      default:
        BOOST_LOG(error) << "Error while releasing duplication frame [0x"sv << util::hex(status).to_string_view();
        return capture_e::error;
    }
  }

  duplication_t::~duplication_t() {
    release_frame();
  }

  void display_base_t::set_client_frame_rate(int fps) {
    // §REVIEW-1118B：只寫 atomic，不碰節拍群組。
    // §FPS-CHANGE（2026-12-14）：原本 strict（framerateX100）有值就直接返回，Android 一律送 X100（30 fps 送 3000），
    // 開補幀失敗改要 60 時擷取永遠停在 30/1，編碼端一半是重複幀（[VIPLE-CAP] copied=300 dup=300）。
    // 編碼執行緒只在 0x5504 明確要求一個跟 X100 對不上的整數幀率時才呼叫這裡（見 video.cpp 的 §FPS-CHANGE），
    // 要不要蓋掉 strict 由擷取執行緒自己判斷（strict 只有擷取執行緒會寫，這裡不再讀它，避免跨執行緒讀寫）。
    if (fps <= 0) {
      return;
    }
    client_frame_rate_live.store(fps, std::memory_order_relaxed);
  }

  std::uint32_t display_base_t::host_refresh_x100() {
    // §VIEW-PHASE 第二輪：duplication init 已從 DXGI_OUTDUPL_DESC 取得目前那個顯示器的
    // 更新率並存成 rational；拿不到（0）就回 0＝不調。
    if (display_refresh_rate.Denominator == 0 || display_refresh_rate.Numerator == 0) {
      return 0;
    }
    return static_cast<std::uint32_t>(((static_cast<std::uint64_t>(display_refresh_rate.Numerator) * 100) + display_refresh_rate.Denominator / 2) / display_refresh_rate.Denominator);
  }

  capture_e display_base_t::capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) {
    view_phase_reset();  // §VIEW-PHASE 第二輪：擷取（重新）開始，控制器乾淨重來
    auto adjust_client_frame_rate = [&]() -> DXGI_RATIONAL {
      // Use exactly the requested rate if the client sent an X100 value
      if (client_frame_rate_strict.Numerator > 0) {
        return client_frame_rate_strict;
      }
      // 防呆：幀率非正值時預設為 60fps，防範除以零
      if (client_frame_rate <= 0) {
        return {60, 1};
      }
      // Adjust capture frame interval when display refresh rate is not integral but very close to requested fps.
      if (display_refresh_rate.Denominator > 1 && display_refresh_rate_rounded > 0) {
        DXGI_RATIONAL candidate = display_refresh_rate;
        if (client_frame_rate % display_refresh_rate_rounded == 0) {
          candidate.Numerator *= client_frame_rate / display_refresh_rate_rounded;
        } else if (display_refresh_rate_rounded % client_frame_rate == 0) {
          candidate.Denominator *= display_refresh_rate_rounded / client_frame_rate;
        }
        double candidate_rate = (double) candidate.Numerator / candidate.Denominator;
        // Can only decrease requested fps, otherwise client may start accumulating frames and suffer increased latency.
        if (client_frame_rate > candidate_rate && candidate_rate / client_frame_rate > 0.99) {
          BOOST_LOG(info) << "Adjusted capture rate to " << candidate_rate << "fps to better match display";
          return candidate;
        }
      }

      return {(uint32_t) client_frame_rate, 1};
    };

    DXGI_RATIONAL client_frame_rate_adjusted = adjust_client_frame_rate();
    std::optional<std::chrono::steady_clock::time_point> frame_pacing_group_start;
    // §VIEW-PHASE 第二輪：最近一次有效的節拍格原點（frame_pacing_group_start 被清掉後仍留著），
    // 追蹤中重新定錨時用它把錨點對齊回舊格子。
    std::optional<std::chrono::steady_clock::time_point> pacing_grid_shadow;
    uint32_t frame_pacing_group_frames = 0;
    // §REVIEW-1118B：0 與 atomic 初值相同。沒有 IDX_FPS_CHANGE 時迴圈裡只多一次整數比較。
    int pacing_fps_applied = 0;

    // §CAP-PHASE：最近 k_phase_window 張的最小畫面年齡；目標 1 ms（留給畫面出現時間的抖動），超過目標 0.5 ms 才拉
    constexpr int k_phase_window = 32;
    constexpr auto k_phase_target = 1ms;
    constexpr auto k_phase_deadband = 500us;
    int phase_samples = 0;
    std::chrono::nanoseconds phase_min_age = std::chrono::nanoseconds::max();
    uint32_t phase_pulls = 0;
    uint32_t phase_regroups = 0;
    std::chrono::nanoseconds phase_pull_total {0};
    uint32_t phase_skips = 0;
    capture_phase::debt_t phase_debt;
    std::chrono::steady_clock::time_point phase_log_last = std::chrono::steady_clock::now();

    // Keep the display awake during capture. If the display goes to sleep during
    // capture, best case is that capture stops until it powers back on. However,
    // worst case it will trigger us to reinit DD, waking the display back up in
    // a neverending cycle of waking and sleeping the display of an idle machine.
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
    auto clear_display_required = util::fail_guard([]() {
      SetThreadExecutionState(ES_CONTINUOUS);
    });

    sleep_overshoot_logger.reset();

    while (true) {
      // This will return false if the HDR state changes or for any number of other
      // display or GPU changes. We should reinit to examine the updated state of
      // the display subsystem. It is recommended to call this once per frame.
      if (!factory->IsCurrent()) {
        return platf::capture_e::reinit;
      }

      // §REVIEW-1118B：編碼執行緒把新的整數幀率寫進 client_frame_rate_live。沒變就只比較這一次，
      // 不重算、不作廢節拍群組，桌面擷取的時序與現在相同。變了才重算（含對顯示器更新率的微調）
      // 並作廢這一組的起點，否則舊錨點配新間隔會把節拍拉歪。
      // §FPS-CHANGE（2026-12-14）：目前生效的節拍（strict 有值用 strict）跟新的整數幀率不同就換，strict 一併清掉；
      // 編碼執行緒只有在 X100 跟新幀率對不上時才會寫 live（59.94 配 60 這種保留 X100 的情況不會走到這裡）。
      // 原本 strict 有值就不動，Android（一律送 X100）改幀率後擷取永遠停在舊的節拍。
      {
        const int live_fps = client_frame_rate_live.load(std::memory_order_relaxed);
        if (live_fps != pacing_fps_applied) {
          if (session_rules::capture_rate_needs_update(client_frame_rate_strict.Numerator, client_frame_rate_strict.Denominator, client_frame_rate, live_fps)) {
            const auto old_num = client_frame_rate_adjusted.Numerator;
            const auto old_den = client_frame_rate_adjusted.Denominator;
            client_frame_rate = live_fps;
            client_frame_rate_strict = {0, 0};
            phase_debt.reset();
            client_frame_rate_adjusted = adjust_client_frame_rate();
            frame_pacing_group_start = std::nullopt;
            frame_pacing_group_frames = 0;
            view_phase_reset();  // §VIEW-PHASE 第二輪：換幀率，控制器乾淨重來（不對齊舊格子）
            pacing_grid_shadow = std::nullopt;
            BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] capture pacing " << old_num << '/' << old_den << " -> "
                            << client_frame_rate_adjusted.Numerator << '/' << client_frame_rate_adjusted.Denominator
                            << " (requested " << live_fps << " fps)";
          }
          pacing_fps_applied = live_fps;
        }
      }

      platf::capture_e status = capture_e::ok;
      std::shared_ptr<img_t> img_out;

      // Try to continue frame pacing group, snapshot() is called with zero timeout after waiting for client frame interval
      if (frame_pacing_group_start) {
        const uint32_t seconds = (uint64_t) frame_pacing_group_frames * client_frame_rate_adjusted.Denominator / client_frame_rate_adjusted.Numerator;
        const uint32_t remainder = (uint64_t) frame_pacing_group_frames * client_frame_rate_adjusted.Denominator % client_frame_rate_adjusted.Numerator;
        // §VIEW-PHASE 第二輪：這一張先把錨點（節拍原點）移 delta（控制器只輸出增量，
        // ≤100 µs），再從錨點算這次的 sleep 目標；累計移量就留在錨點上、不設限、也不繞回。
        // 觀看端沒協商到、或主機更新率不到串流的 1.8 倍時 delta 恆 0，節拍與以前逐項相同。
        *frame_pacing_group_start += std::chrono::microseconds(view_phase_step());
        pacing_grid_shadow = *frame_pacing_group_start;
        const auto sleep_target = *frame_pacing_group_start +
                                  std::chrono::nanoseconds(1s) * seconds +
                                  std::chrono::nanoseconds(1s) * remainder / client_frame_rate_adjusted.Numerator;
        const auto sleep_period = sleep_target - std::chrono::steady_clock::now();

        if (sleep_period <= 0ns) {
          // We missed next frame time, invalidating current frame pacing group
          frame_pacing_group_start = std::nullopt;
          frame_pacing_group_frames = 0;
          status = capture_e::timeout;
        } else {
          timer->sleep_for(sleep_period);
          sleep_overshoot_logger.first_point(sleep_target);
          sleep_overshoot_logger.second_point_now_and_log();

          snapshot_steady_now.reset();
          status = snapshot(pull_free_image_cb, img_out, 0ms, *cursor && !client_cursor_suppressed.load(std::memory_order_relaxed));  // §CLIENT-CURSOR：觀看端自己顯示游標時影像不畫（display_cursor 本身不動）

          if (status == capture_e::ok && img_out) {
            frame_pacing_group_frames += 1;

            // §CAP-PHASE（2026-11-11）：節拍用的是 steady_clock，畫面出現的時間跟的是顯示器的時脈，兩者會慢慢漂開。
            // 漂開之後每次都要等到節拍才取一張早就出現的畫面，「畫面年齡」從 0 一路長到一整格再歸零。
            // 實測（1080p120、host 顯示器 120 Hz）：同一組設定 host 端時間在 2.7～7.1 ms 之間漂；client 等垂直同步的
            // 時間跟著此消彼長，年齡一旦超過 client 那邊的餘裕，畫面就晚一整個更新週期才顯示（總和從約 6 ms 跳到約 14 ms）。
            // 做法：看最近一段的最小年齡（最小值＝節拍相對於畫面出現時間的固定落差，不含偶發的晚到），超過目標就把
            // 節拍往前拉回去。拉過頭也沒關係：節拍到了畫面還沒來，下面會改成等畫面（年齡約 0）並重新定錨。
            // §VIEW-PHASE 優先：view_phase 正在 track 時不拉錨點——拉錨點會把觀看端相位需要的
            // 延遲抵消掉，兩個控制器搶同一個相位會互鬥。停用只在 track 期間，idle 時
            // capture_phase_lock 照舊（這時 delta 恆 0、錨點由它接手不會跳；主機更新率不到
            // 1.8 倍時永遠 idle，拉錨點照常在）。
            if (config::stream.capture_phase_lock && !view_phase_tracking() && img_out->frame_timestamp && snapshot_steady_now) {
              const auto age = *snapshot_steady_now - *img_out->frame_timestamp;
              if (age >= 0ns && age < phase_min_age) {
                phase_min_age = age;
              }
              if (++phase_samples >= k_phase_window) {
                if (phase_min_age > k_phase_target + k_phase_deadband && phase_min_age < 100ms) {
                  const auto shift = phase_min_age - k_phase_target;
                  *frame_pacing_group_start -= shift;
                  const uint32_t skip = phase_debt.on_pull(shift, client_frame_rate_strict.Numerator, client_frame_rate_strict.Denominator);
                  frame_pacing_group_frames += skip;
                  phase_skips += skip;
                  ++phase_pulls;
                  phase_pull_total += shift;
                }
                phase_samples = 0;
                phase_min_age = std::chrono::nanoseconds::max();
              }
              const auto now = *snapshot_steady_now;
              if (now - phase_log_last >= 30s) {
                if (phase_pulls > 0 || phase_regroups > 0) {
                  BOOST_LOG(info) << "[VIPLE-CAP-PHASE] 30s: pulls=" << phase_pulls << " pulled=" << std::chrono::duration<double, std::milli>(phase_pull_total).count()
                                  << "ms skips=" << phase_skips << " regroups=" << phase_regroups << " lastAge=" << std::chrono::duration<double, std::milli>(age).count() << "ms";
                }
                phase_log_last = now;
                phase_pulls = 0;
                phase_regroups = 0;
                phase_skips = 0;
                phase_pull_total = 0ns;
              }
            }
          } else {
            ++phase_regroups;
            phase_samples = 0;
            phase_min_age = std::chrono::nanoseconds::max();
            frame_pacing_group_start = std::nullopt;
            frame_pacing_group_frames = 0;
          }
        }
      }

      // Start new frame pacing group if necessary, snapshot() is called with non-zero timeout
      if (status == capture_e::timeout || (status == capture_e::ok && !frame_pacing_group_start)) {
        snapshot_steady_now.reset();
        status = snapshot(pull_free_image_cb, img_out, 200ms, *cursor && !client_cursor_suppressed.load(std::memory_order_relaxed));  // §CLIENT-CURSOR：觀看端自己顯示游標時影像不畫（display_cursor 本身不動）

        if (status == capture_e::ok && img_out) {
          // M1b S1-01（K9）：節拍群組錨點刻意維持舊行為，不跟著 frame_timestamp 的修正移動。
          // 舊版 qpc_time_difference 小了 10⁴ 倍，frame_timestamp 實際上 ≈ snapshot 內換算當下的
          // steady_clock（誤差只有數 µs）；修正後 frame_timestamp 變成真正的 present 時間，若照舊拿它當錨點，
          // 錨點會往前移（最多約一個 refresh），桌面節拍的相位就變了（不變式 5）。所以錨點改用
          // frame_timestamp_from_qpc() 在同一個位置取樣的 steady_clock 當下 —— 與舊值相差僅數 µs，
          // 也不含 snapshot 其後的 Map／複製時間（RAM 後端可達數 ms）。沒有 timestamp 的影像照舊警告並用 now。
          auto anchor = img_out->frame_timestamp ? snapshot_steady_now.value_or(std::chrono::steady_clock::now()) : std::optional<std::chrono::steady_clock::time_point> {};

          if (!anchor) {
            BOOST_LOG(warning) << "snapshot() provided image without timestamp";
            anchor = std::chrono::steady_clock::now();
          }

          // §VIEW-PHASE 第二輪：追蹤期間重新定錨要對齊舊格子——取舊格子上離現在最近的那個點
          // 當錨點，相位才不會因為漏張／逾時／沒有新畫面重新起算（靜態桌面 30 秒可達數十次）而亂掉。
          // 沒在追蹤時照舊用上面取到的時刻。
          if (pacing_grid_shadow && view_phase_tracking() && client_frame_rate_adjusted.Numerator > 0 && client_frame_rate_adjusted.Denominator > 0) {
            const auto aligned_us = view_phase::nearest_grid_point_us(
              std::chrono::duration_cast<std::chrono::microseconds>(pacing_grid_shadow->time_since_epoch()).count(),
              client_frame_rate_adjusted.Numerator,
              client_frame_rate_adjusted.Denominator,
              std::chrono::duration_cast<std::chrono::microseconds>(anchor->time_since_epoch()).count());
            anchor = std::chrono::steady_clock::time_point(std::chrono::microseconds(aligned_us));
          }
          frame_pacing_group_start = *anchor;
          pacing_grid_shadow = *anchor;

          frame_pacing_group_frames = 1;
        } else if (status == platf::capture_e::timeout) {
          // The D3D11 device is protected by an unfair lock that is held the entire time that
          // IDXGIOutputDuplication::AcquireNextFrame() is running. This is normally harmless,
          // however sometimes the encoding thread needs to interact with our ID3D11Device to
          // create dummy images or initialize the shared state that is used to pass textures
          // between the capture and encoding ID3D11Devices.
          //
          // When we're in a state where we're not actively receiving frames regularly, we will
          // spend almost 100% of our time in AcquireNextFrame() holding that critical lock.
          // Worse still, since it's unfair, we can monopolize it while the encoding thread
          // is starved. The encoding thread may acquire it for a few moments across a few
          // ID3D11Device calls before losing it again to us for another long time waiting in
          // AcquireNextFrame(). The starvation caused by this lock contention causes encoder
          // reinitialization to take several seconds instead of a fraction of a second.
          //
          // To avoid starving the encoding thread, sleep without the lock held for a little
          // while each time we reach our max frame timeout. This will only happen when nothing
          // is updating the display, so no visible stutter should be introduced by the sleep.
          std::this_thread::sleep_for(10ms);
        }
      }

      switch (status) {
        case platf::capture_e::reinit:
        case platf::capture_e::error:
        case platf::capture_e::interrupted:
          return status;
        case platf::capture_e::timeout:
          if (!push_captured_image_cb(std::move(img_out), false)) {
            return capture_e::ok;
          }
          break;
        case platf::capture_e::ok:
          if (!push_captured_image_cb(std::move(img_out), true)) {
            return capture_e::ok;
          }
          break;
        default:
          BOOST_LOG(error) << "Unrecognized capture status ["sv << (int) status << ']';
          return status;
      }

      status = release_snapshot();
      if (status != platf::capture_e::ok) {
        return status;
      }
    }

    return capture_e::ok;
  }

  std::chrono::steady_clock::time_point display_base_t::frame_timestamp_from_qpc(int64_t frame_qpc) {
    // M1b S1-01：兩個時鐘相鄰取樣（位置與舊版的換算式相同）；這個 steady_clock 當下同時是 K9 的節拍錨點。
    const auto qpc_now = qpc_counter();
    const auto steady_now = std::chrono::steady_clock::now();
    snapshot_steady_now = steady_now;

    // 防呆：QPC 在未來（不可能是真的 present 時間；VR 的 present_qpc 還來自不可信的 driver）、非正值、
    // 或早於 now − 1 s → 改用 now 並計數。先比大小再相減，極端輸入也不會溢位。
    // 改用 now 等於舊版的結果（舊版換算出來的值本來就 ≈ now），所以桌面在這些情況的行為不變。
    constexpr auto max_age = std::chrono::seconds(1);
    bool future = false;
    bool stale = false;
    std::chrono::nanoseconds age {};
    if (frame_qpc > qpc_now) {
      future = true;
    } else if (frame_qpc <= 0) {
      stale = true;
    } else {
      age = qpc_time_difference(qpc_now, frame_qpc);
      stale = age > max_age;
    }

    if (!future && !stale) {
      return steady_now - age;
    }

    // 兩類各自節流：第一次立刻記，之後每 10 s 最多一行（計數是累計值）。
    // 未來的時間一定是異常（時鐘或 driver 出錯）→ warning；過舊只會在擷取執行緒停頓、或 duplication 剛建立時
    // 拿到很久以前的 present 才發生，改用 now 就等於舊版行為 → debug，不在預設 log level 製造雜訊。
    auto &last_log = future ? qpc_guard_last_log_future : qpc_guard_last_log_stale;
    const bool log_now = last_log == std::chrono::steady_clock::time_point {} || steady_now - last_log >= 10s;
    if (future) {
      ++qpc_guard_future;
    } else {
      ++qpc_guard_stale;
    }
    if (log_now) {
      last_log = steady_now;
      if (future) {
        BOOST_LOG(warning) << "[VIPLE-VR-CAP] qpc-guard: frame timestamp in the future, replaced with now (future="sv << qpc_guard_future << " stale="sv << qpc_guard_stale << ')';
      } else {
        BOOST_LOG(debug) << "[VIPLE-VR-CAP] qpc-guard: frame timestamp older than 1s, replaced with now (future="sv << qpc_guard_future << " stale="sv << qpc_guard_stale << ')';
      }
    }
    return steady_now;
  }

  namespace {
    // §REVIEW-1224 P11-1：開擷取期間共用的裝置（規則見 capture_device_pool.h）
    struct shared_device_ops_t {
      using device = device_t;

      static device_t share(device_t &d) {
        d->AddRef();
        return device_t {d.get()};
      }

      static bool usable(device_t &d) {
        return SUCCEEDED(d->GetDeviceRemovedReason());
      }
    };

    using shared_devices_t = device_pool::pool_t<shared_device_ops_t>;

    /// 這條執行緒目前的範圍（capture_device_scope_t 建的）；沒有就是 nullptr。只存指標，執行緒結束時沒有東西要解構（§TLS-EXIT）
    thread_local shared_devices_t *t_shared_devices = nullptr;

    std::optional<std::uint64_t> adapter_luid_of(IDXGIAdapter *adapter) {
      DXGI_ADAPTER_DESC desc {};
      if (!adapter || FAILED(adapter->GetDesc(&desc))) {
        return std::nullopt;
      }
      return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(desc.AdapterLuid.HighPart)) << 32) | desc.AdapterLuid.LowPart;
    }

    /// 上一次擷取桌面用的卡（§LAUNCH-WARM）；0＝還沒擷取過
    std::atomic<std::uint64_t> s_last_capture_luid {0};

    /// 擷取用的裝置，測試與正式擷取共用同一組旗標與 feature level
    HRESULT create_capture_device(IDXGIAdapter *adapter, device_t &out) {
      const D3D_FEATURE_LEVEL featureLevels[] {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1
      };

      device_t created;
      const auto status = D3D11CreateDevice(
        adapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_FLAGS,
        featureLevels,
        sizeof(featureLevels) / sizeof(D3D_FEATURE_LEVEL),
        D3D11_SDK_VERSION,
        &created,
        nullptr,
        nullptr
      );
      if (SUCCEEDED(status)) {
        out = std::move(created);
        if (t_shared_devices) {
          t_shared_devices->count_created();
        }
      }
      return status;
    }
  }  // namespace

  /**
   * @brief Tests to determine if the Desktop Duplication API can capture the given output.
   * @details When testing for enumeration only, we avoid resyncing the thread desktop.
   * @param adapter The DXGI adapter to use for capture.
   * @param output The DXGI output to capture.
   * @param enumeration_only Specifies whether this test is occurring for display enumeration.
   */
  bool test_dxgi_duplication(adapter_t &adapter, output_t &output, bool enumeration_only) {
    // §REVIEW-1224 P11-1：同一個範圍裡這張卡已經有裝置就沿用；測成功的裝置留給接下來的測試與 init_device()
    const auto luid = t_shared_devices ? adapter_luid_of(adapter.get()) : std::nullopt;
    device_t device;
    if (luid) {
      device = t_shared_devices->take(*luid);
    }
    bool from_pool = static_cast<bool>(device);

    HRESULT status = S_OK;
    if (!from_pool) {
      status = create_capture_device(adapter.get(), device);
    }
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create D3D11 device for DD test [0x"sv << util::hex(status).to_string_view() << ']';
      return false;
    }

    output1_t output1;
    status = output->QueryInterface(IID_IDXGIOutput1, (void **) &output1);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to query IDXGIOutput1 from the output"sv;
      return false;
    }

    // Check if we can use the Desktop Duplication API on this output
    for (int x = 0; x < dup_retry::k_attempts; ++x) {
      dup_t dup;

      // Only resynchronize the thread desktop when not enumerating displays.
      // During enumeration, the caller will do this only once to ensure
      // a consistent view of available outputs.
      if (!enumeration_only) {
        syncThreadDesktop();
      }

      status = output1->DuplicateOutput((IUnknown *) device.get(), &dup);
      if (SUCCEEDED(status)) {
        if (luid && !from_pool) {
          t_shared_devices->put(*luid, device);
        }
        return true;
      }

      // If we're not resyncing the thread desktop and we don't have permission to
      // capture the current desktop, just bail immediately. Retrying won't help.
      if (enumeration_only && status == E_ACCESSDENIED) {
        break;
      } else {
        // 失敗的原因也可能是沿用的那個裝置（驅動剛重置、輸出是它建好之後才出現的）：剩下的幾次改用新建的，
        // 能不能擷取的判斷才會跟每次都建新的一樣。新的建好才放掉舊的，不必再載入一次驅動。
        if (from_pool) {
          device_t fresh;
          if (SUCCEEDED(create_capture_device(adapter.get(), fresh))) {
            device = std::move(fresh);
            from_pool = false;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(dup_retry::delay_ms(x)));
      }
    }

    BOOST_LOG(error) << "DuplicateOutput() test failed [0x"sv << util::hex(status).to_string_view() << ']';
    return false;
  }

  /**
   * @brief Hook for NtGdiDdDDIGetCachedHybridQueryValue() from win32u.dll.
   * @param gpuPreference A pointer to the location where the preference will be written.
   * @return Always STATUS_SUCCESS if valid arguments are provided.
   */
  NTSTATUS __stdcall NtGdiDdDDIGetCachedHybridQueryValueHook(D3DKMT_GPU_PREFERENCE_QUERY_STATE *gpuPreference) {
    // By faking a cached GPU preference state of D3DKMT_GPU_PREFERENCE_STATE_UNSPECIFIED, this will
    // prevent DXGI from performing the normal GPU preference resolution that looks at the registry,
    // power settings, and the hybrid adapter DDI interface to pick a GPU. Instead, we will not be
    // bound to any specific GPU. This will prevent DXGI from performing output reparenting (moving
    // outputs from their true location to the render GPU), which breaks DDA.
    if (gpuPreference) {
      *gpuPreference = D3DKMT_GPU_PREFERENCE_STATE_UNSPECIFIED;
      return 0;  // STATUS_SUCCESS
    } else {
      return STATUS_INVALID_PARAMETER;
    }
  }

  int display_base_t::init_device(IDXGIAdapter1 *selected_adapter) {
    // M1b S1-05（K10）：以下從 init() 逐行搬出（舊版 display_base.cpp:555-598），log 文字不變。
    // 只多一個防呆：沒有 adapter 就直接失敗（DDA／WGC 走到這裡時 adapter 一定已設好）。
    if (!selected_adapter) {
      BOOST_LOG(error) << "[VIPLE-VR-CAP] init_device: no adapter selected"sv;
      return -1;
    }

    // §REVIEW-1224 P11-1：剛才測試（或這個範圍裡上一個 display）用過的裝置直接接手，不再建一次
    const auto luid = t_shared_devices ? adapter_luid_of(selected_adapter) : std::nullopt;
    device.reset();
    if (luid) {
      device = t_shared_devices->take(*luid);
    }
    const bool from_pool = static_cast<bool>(device);
    if (!from_pool) {
      const HRESULT status = create_capture_device(selected_adapter, device);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create D3D11 device [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }
      if (luid) {
        t_shared_devices->put(*luid, device);
      }
    }
    feature_level = device->GetFeatureLevel();
    device_ctx.reset();
    device->GetImmediateContext(&device_ctx);
    if (from_pool) {
      // 上一個 display 可能還綁著它的貼圖與著色器：回到剛建好的狀態，也讓 D3D11 真的把已經放掉的資源還回去
      device_ctx->ClearState();
      device_ctx->Flush();
    }

    // Try to get D3D11.4 device context for fence-based synchronization
    {
      auto ctx4_status = device_ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **) &device_ctx4);
      if (FAILED(ctx4_status)) {
        BOOST_LOG(warning) << "ID3D11DeviceContext4 not available, fence-based sync will be disabled [0x"sv << util::hex(ctx4_status).to_string_view() << ']';
      }
    }

    return 0;
  }

  int display_base_t::configure_frame_latency() {
    // M1b S1-05：從 init() 的 "Try to reduce latency" 區段逐行搬出（舊版 display_base.cpp:713-726）。
    // 以 IID_IDXGIDevice 查詢、存進 IDXGIDevice1 的寫法是上游原樣（D3D11 device 的 DXGI 介面在同一個
    // 物件上實作 IDXGIDevice1），行為中性重構不順手改。
    HRESULT status;
    dxgi::dxgi1_t dxgi {};
    status = device->QueryInterface(IID_IDXGIDevice, (void **) &dxgi);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to query DXGI interface from device [0x"sv << util::hex(status).to_string_view() << ']';
      return -1;
    }

    status = dxgi->SetMaximumFrameLatency(1);
    if (FAILED(status)) {
      BOOST_LOG(warning) << "Failed to set maximum frame latency [0x"sv << util::hex(status).to_string_view() << ']';
    }

    return 0;
  }

  adapter_t display_base_t::find_adapter_by_luid(const LUID &luid) {
    // M1b S1-05（K10）：VR 擷取依 server 選定的 LUID 開 adapter（C.2 第 1 步）。自建 factory，
    // 不碰任何 display 物件的成員；DDA／WGC 不呼叫這裡，所以桌面路徑沒有多出任何查找。
    factory1_t factory1;
    auto status = CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory1);
    if (FAILED(status)) {
      BOOST_LOG(warning) << "[VIPLE-VR-CAP] find_adapter_by_luid: CreateDXGIFactory1 failed [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    util::safe_ptr<IDXGIFactory4, Release<IDXGIFactory4>> factory4;
    status = factory1->QueryInterface(__uuidof(IDXGIFactory4), (void **) &factory4);
    if (FAILED(status)) {
      BOOST_LOG(warning) << "[VIPLE-VR-CAP] find_adapter_by_luid: IDXGIFactory4 not available [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    adapter_t::pointer adapter_p {};
    status = factory4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), (void **) &adapter_p);
    if (FAILED(status) || !adapter_p) {
      BOOST_LOG(warning) << "[VIPLE-VR-CAP] find_adapter_by_luid: no adapter for luid="sv
                         << util::hex(luid.HighPart).to_string_view() << ':' << util::hex(luid.LowPart).to_string_view()
                         << " [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    return adapter_t {adapter_p};
  }

  /**
   * @brief 整個行程只做一次的 DPI 與 GPU 偏好設定。列舉輸出之前要先做，不然混合顯卡的輸出會被歸到另一張卡。
   */
  static void prepare_process_for_dxgi() {
    static std::once_flag windows_cpp_once_flag;

    std::call_once(windows_cpp_once_flag, []() {
      DECLARE_HANDLE(DPI_AWARENESS_CONTEXT);

      typedef BOOL (*User32_SetProcessDpiAwarenessContext)(DPI_AWARENESS_CONTEXT value);

      {
        auto user32 = LoadLibraryA("user32.dll");
        auto f = (User32_SetProcessDpiAwarenessContext) GetProcAddress(user32, "SetProcessDpiAwarenessContext");
        if (f) {
          f(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }

        FreeLibrary(user32);
      }

      {
        // We aren't calling MH_Uninitialize(), but that's okay because this hook lasts for the life of the process
        MH_Initialize();
        MH_CreateHookApi(L"win32u.dll", "NtGdiDdDDIGetCachedHybridQueryValue", (void *) NtGdiDdDDIGetCachedHybridQueryValueHook, nullptr);
        MH_EnableHook(MH_ALL_HOOKS);
      }
    });
  }

  int display_base_t::init(const ::video::config_t &config, const std::string &display_name) {
    prepare_process_for_dxgi();

    // §REVIEW-1224 P11-1：下面測試輸出用的裝置，init_device() 直接接手。外層已經有範圍時沿用外層的
    capture_device_scope_t shared_devices;

    // Get rectangle of full desktop for absolute mouse coordinates
    env_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    env_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    HRESULT status;

    status = CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create DXGIFactory1 [0x"sv << util::hex(status).to_string_view() << ']';
      return -1;
    }

    auto adapter_name = utf_utils::from_utf8(config::video.adapter_name);
    auto output_name = utf_utils::from_utf8(display_name);

    adapter_t::pointer adapter_p = nullptr;
    for (int tries = 0; tries < 2; ++tries) {
      for (int x = 0; SUCCEEDED(factory->EnumAdapters1(x, &adapter_p)) && adapter_p != nullptr; ++x) {
        dxgi::adapter_t adapter_tmp {adapter_p};

        DXGI_ADAPTER_DESC1 adapter_desc;
        adapter_tmp->GetDesc1(&adapter_desc);

        if (!adapter_name.empty() && adapter_desc.Description != adapter_name) {
          continue;
        }

        dxgi::output_t::pointer output_p = nullptr;
        for (int y = 0; SUCCEEDED(adapter_tmp->EnumOutputs(y, &output_p)) && output_p != nullptr; ++y) {
          dxgi::output_t output_tmp {output_p};

          DXGI_OUTPUT_DESC desc;
          output_tmp->GetDesc(&desc);

          if (!output_name.empty() && desc.DeviceName != output_name) {
            continue;
          }

          if (desc.AttachedToDesktop && test_dxgi_duplication(adapter_tmp, output_tmp, false)) {
            output = std::move(output_tmp);

            offset_x = desc.DesktopCoordinates.left;
            offset_y = desc.DesktopCoordinates.top;
            width = desc.DesktopCoordinates.right - offset_x;
            height = desc.DesktopCoordinates.bottom - offset_y;

            display_rotation = desc.Rotation;
            if (display_rotation == DXGI_MODE_ROTATION_ROTATE90 ||
                display_rotation == DXGI_MODE_ROTATION_ROTATE270) {
              width_before_rotation = height;
              height_before_rotation = width;
            } else {
              width_before_rotation = width;
              height_before_rotation = height;
            }

            // left and bottom may be negative, yet absolute mouse coordinates start at 0x0
            // Ensure offset starts at 0x0
            offset_x -= GetSystemMetrics(SM_XVIRTUALSCREEN);
            offset_y -= GetSystemMetrics(SM_YVIRTUALSCREEN);

            break;
          }
        }

        if (output) {
          adapter = std::move(adapter_tmp);
          break;
        }
      }

      if (output) {
        break;
      }

      // If we made it here without finding an output, try to power on the display and retry.
      if (tries == 0) {
        SetThreadExecutionState(ES_DISPLAY_REQUIRED);
        Sleep(500);
      }
    }

    if (!output) {
      BOOST_LOG(error) << "Failed to locate an output device"sv;
      return -1;
    }

    // M1b S1-05（K10）：建 device 的區段抽成 init_device()，直接傳上面列舉到的 adapter（不重新查找）。
    // 之後的 log、優先權區塊都留在原位，順序與舊版逐行相同（R-init-1～6）。
    if (init_device(adapter.get())) {
      return -1;
    }
    if (const auto luid = adapter_luid_of(adapter.get())) {
      s_last_capture_luid.store(*luid, std::memory_order_relaxed);
    }

    DXGI_ADAPTER_DESC adapter_desc;
    adapter->GetDesc(&adapter_desc);

    auto description = utf_utils::to_utf8(adapter_desc.Description);
    BOOST_LOG(info)
      << std::endl
      << "Device Description : " << description << std::endl
      << "Device Vendor ID   : 0x"sv << util::hex(adapter_desc.VendorId).to_string_view() << std::endl
      << "Device Device ID   : 0x"sv << util::hex(adapter_desc.DeviceId).to_string_view() << std::endl
      << "Device Video Mem   : "sv << adapter_desc.DedicatedVideoMemory / 1048576 << " MiB"sv << std::endl
      << "Device Sys Mem     : "sv << adapter_desc.DedicatedSystemMemory / 1048576 << " MiB"sv << std::endl
      << "Share Sys Mem      : "sv << adapter_desc.SharedSystemMemory / 1048576 << " MiB"sv << std::endl
      << "Feature Level      : 0x"sv << util::hex(feature_level).to_string_view() << std::endl
      << "Capture size       : "sv << width << 'x' << height << std::endl
      << "Offset             : "sv << offset_x << 'x' << offset_y << std::endl
      << "Virtual Desktop    : "sv << env_width << 'x' << env_height;

    // Bump up thread priority
    {
      gpu_prio::enable_privilege();

      auto priority = gpu_prio::level_e::realtime;
      gpu_prio::log_hags_once();
      const auto hags = gpu_prio::query_hags({adapter_desc.AdapterLuid.LowPart, adapter_desc.AdapterLuid.HighPart, adapter_desc.VendorId});
      if (adapter_desc.VendorId == 0x10DE) {
        // As of 2023.07, NVIDIA driver has unfixed bug(s) where "realtime" can cause unrecoverable encoding freeze or outright driver crash
        // This issue happens more frequently with HAGS, in DX12 games or when VRAM is filled close to max capacity
        // Track OBS to see if they find better workaround or NVIDIA fixes it on their end, they seem to be in communication
        if (hags == gpu_prio::hags_e::enabled && !config::video.nv_realtime_hags) {
          priority = gpu_prio::level_e::high;
        }
      }
      // §VR-GPU-PRIO-AUTO：VR 擷取期間不蓋掉那一場選好的等級，只登記，擷取結束時才套用（gpu_priority.h）
      const auto applied = gpu_prio::set_base(priority);
      BOOST_LOG(info) << "Active GPU has HAGS " << gpu_prio::hags_name(hags);
      BOOST_LOG(info) << "Using " << ::vr::gpu_prio::level_name(priority) << " GPU priority"
                      << (applied == gpu_prio::base_e::deferred ? " after the running VR capture ends" : "");
      if (applied == gpu_prio::base_e::failed) {
        BOOST_LOG(warning) << "Failed to adjust GPU priority. Please run application as administrator for optimal performance.";
      } else if (applied == gpu_prio::base_e::unavailable) {
        BOOST_LOG(error) << "Couldn't load D3DKMTSetProcessSchedulingPriorityClass function from gdi32.dll to adjust GPU priority";
      }

      dxgi::dxgi_t dxgi;
      status = device->QueryInterface(IID_IDXGIDevice, (void **) &dxgi);
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Failed to query DXGI interface from device [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      status = dxgi->SetGPUThreadPriority(7);
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Failed to increase capture GPU thread priority. Please run application as administrator for optimal performance.";
      }
    }

    // Try to reduce latency
    // M1b S1-05：區段抽成 configure_frame_latency()，仍在優先權區塊之後、frame rate 之前呼叫。
    if (configure_frame_latency()) {
      return -1;
    }

    client_frame_rate = config.framerate;
    client_frame_rate_strict = {0, 0};
    if (config.framerateX100 > 0) {
      AVRational fps = ::video::framerateX100_to_rational(config.framerateX100);
      client_frame_rate_strict = DXGI_RATIONAL {static_cast<UINT>(fps.num), static_cast<UINT>(fps.den)};
    }

    dxgi::output6_t output6 {};
    status = output->QueryInterface(IID_IDXGIOutput6, (void **) &output6);
    if (SUCCEEDED(status)) {
      DXGI_OUTPUT_DESC1 desc1;
      output6->GetDesc1(&desc1);

      BOOST_LOG(info)
        << std::endl
        << "Colorspace         : "sv << colorspace_to_string(desc1.ColorSpace) << std::endl
        << "Bits Per Color     : "sv << desc1.BitsPerColor << std::endl
        << "Red Primary        : ["sv << desc1.RedPrimary[0] << ',' << desc1.RedPrimary[1] << ']' << std::endl
        << "Green Primary      : ["sv << desc1.GreenPrimary[0] << ',' << desc1.GreenPrimary[1] << ']' << std::endl
        << "Blue Primary       : ["sv << desc1.BluePrimary[0] << ',' << desc1.BluePrimary[1] << ']' << std::endl
        << "White Point        : ["sv << desc1.WhitePoint[0] << ',' << desc1.WhitePoint[1] << ']' << std::endl
        << "Min Luminance      : "sv << desc1.MinLuminance << " nits"sv << std::endl
        << "Max Luminance      : "sv << desc1.MaxLuminance << " nits"sv << std::endl
        << "Max Full Luminance : "sv << desc1.MaxFullFrameLuminance << " nits"sv;
    }

    if (!timer || !*timer) {
      BOOST_LOG(error) << "Uninitialized high precision timer";
      return -1;
    }

    return 0;
  }

  std::string display_base_t::probe_adapter_identity() {
    if (!adapter) {
      return {};
    }
    DXGI_ADAPTER_DESC1 d {};
    if (FAILED(adapter->GetDesc1(&d))) {
      return {};
    }
    LARGE_INTEGER umd {};
    if (FAILED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
      return {};  // 問不到驅動版本就不快取：驅動更新後必須重探
    }
    // LUID 開機後才固定（重開機就不同，這份快取只在行程內用）；兩張同型號卡也分得出來
    return std::format("{:08x}{:08x}:{:04x}:{:04x}:{:08x}:{:x}:{}.{}.{}.{}", (uint32_t) d.AdapterLuid.HighPart, d.AdapterLuid.LowPart, d.VendorId, d.DeviceId, d.SubSysId, d.Revision, HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart));
  }

  bool display_base_t::is_integrated_gpu() {
    if (!adapter) {
      return false;
    }

    DXGI_ADAPTER_DESC1 desc {};
    if (FAILED(adapter->GetDesc1(&desc))) {
      BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] cannot read DXGI adapter description; assuming a discrete GPU"sv;
      return false;
    }

    const bool software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    // UMA 旗標比 DedicatedVideoMemory 準：AMD APU 在 BIOS 分到較多專用記憶體時，只看大小會誤判成獨顯。
    int uma = -1;
    if (device) {
      D3D11_FEATURE_DATA_D3D11_OPTIONS2 opt2 {};
      if (SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &opt2, sizeof(opt2)))) {
        uma = opt2.UnifiedMemoryArchitecture ? 1 : 0;
      }
    }
    const auto kind = flat_fruc_gpu::classify(desc.VendorId, desc.DedicatedVideoMemory, software, uma);
    const char *kind_name = kind == flat_fruc_gpu::kind_e::integrated ? "integrated" :
                            kind == flat_fruc_gpu::kind_e::discrete   ? "discrete" :
                                                                        "unknown";
    BOOST_LOG(info) << "[VIPLE-FRUC-SRV] capture adapter vendor=0x"sv << std::hex << desc.VendorId << std::dec
                    << " dedicated="sv << (desc.DedicatedVideoMemory / (1024 * 1024)) << " MB uma="sv << uma << " gpu="sv << kind_name;

    return flat_fruc_gpu::is_integrated(kind);
  }

  bool display_base_t::is_hdr() {    dxgi::output6_t output6 {};

    auto status = output->QueryInterface(IID_IDXGIOutput6, (void **) &output6);
    if (FAILED(status)) {
      BOOST_LOG(warning) << "Failed to query IDXGIOutput6 from the output"sv;
      return false;
    }

    DXGI_OUTPUT_DESC1 desc1;
    output6->GetDesc1(&desc1);

    return desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
  }

  bool display_base_t::get_hdr_metadata(SS_HDR_METADATA &metadata) {
    dxgi::output6_t output6 {};

    std::memset(&metadata, 0, sizeof(metadata));

    auto status = output->QueryInterface(IID_IDXGIOutput6, (void **) &output6);
    if (FAILED(status)) {
      BOOST_LOG(warning) << "Failed to query IDXGIOutput6 from the output"sv;
      return false;
    }

    DXGI_OUTPUT_DESC1 desc1;
    output6->GetDesc1(&desc1);

    // The primaries reported here seem to correspond to scRGB (Rec. 709)
    // which we then convert to Rec 2020 in our scRGB FP16 -> PQ shader
    // prior to encoding. It's not clear to me if we're supposed to report
    // the primaries of the original colorspace or the one we've converted
    // it to, but let's just report Rec 2020 primaries and D65 white level
    // to avoid confusing clients by reporting Rec 709 primaries with a
    // Rec 2020 colorspace. It seems like most clients ignore the primaries
    // in the metadata anyway (luminance range is most important).
    desc1.RedPrimary[0] = 0.708f;
    desc1.RedPrimary[1] = 0.292f;
    desc1.GreenPrimary[0] = 0.170f;
    desc1.GreenPrimary[1] = 0.797f;
    desc1.BluePrimary[0] = 0.131f;
    desc1.BluePrimary[1] = 0.046f;
    desc1.WhitePoint[0] = 0.3127f;
    desc1.WhitePoint[1] = 0.3290f;

    metadata.displayPrimaries[0].x = desc1.RedPrimary[0] * 50000;
    metadata.displayPrimaries[0].y = desc1.RedPrimary[1] * 50000;
    metadata.displayPrimaries[1].x = desc1.GreenPrimary[0] * 50000;
    metadata.displayPrimaries[1].y = desc1.GreenPrimary[1] * 50000;
    metadata.displayPrimaries[2].x = desc1.BluePrimary[0] * 50000;
    metadata.displayPrimaries[2].y = desc1.BluePrimary[1] * 50000;

    metadata.whitePoint.x = desc1.WhitePoint[0] * 50000;
    metadata.whitePoint.y = desc1.WhitePoint[1] * 50000;

    metadata.maxDisplayLuminance = desc1.MaxLuminance;
    metadata.minDisplayLuminance = desc1.MinLuminance * 10000;

    // These are content-specific metadata parameters that this interface doesn't give us
    metadata.maxContentLightLevel = 0;
    metadata.maxFrameAverageLightLevel = 0;

    metadata.maxFullFrameLuminance = desc1.MaxFullFrameLuminance;

    return true;
  }

  const char *format_str[] = {
    "DXGI_FORMAT_UNKNOWN",
    "DXGI_FORMAT_R32G32B32A32_TYPELESS",
    "DXGI_FORMAT_R32G32B32A32_FLOAT",
    "DXGI_FORMAT_R32G32B32A32_UINT",
    "DXGI_FORMAT_R32G32B32A32_SINT",
    "DXGI_FORMAT_R32G32B32_TYPELESS",
    "DXGI_FORMAT_R32G32B32_FLOAT",
    "DXGI_FORMAT_R32G32B32_UINT",
    "DXGI_FORMAT_R32G32B32_SINT",
    "DXGI_FORMAT_R16G16B16A16_TYPELESS",
    "DXGI_FORMAT_R16G16B16A16_FLOAT",
    "DXGI_FORMAT_R16G16B16A16_UNORM",
    "DXGI_FORMAT_R16G16B16A16_UINT",
    "DXGI_FORMAT_R16G16B16A16_SNORM",
    "DXGI_FORMAT_R16G16B16A16_SINT",
    "DXGI_FORMAT_R32G32_TYPELESS",
    "DXGI_FORMAT_R32G32_FLOAT",
    "DXGI_FORMAT_R32G32_UINT",
    "DXGI_FORMAT_R32G32_SINT",
    "DXGI_FORMAT_R32G8X24_TYPELESS",
    "DXGI_FORMAT_D32_FLOAT_S8X24_UINT",
    "DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS",
    "DXGI_FORMAT_X32_TYPELESS_G8X24_UINT",
    "DXGI_FORMAT_R10G10B10A2_TYPELESS",
    "DXGI_FORMAT_R10G10B10A2_UNORM",
    "DXGI_FORMAT_R10G10B10A2_UINT",
    "DXGI_FORMAT_R11G11B10_FLOAT",
    "DXGI_FORMAT_R8G8B8A8_TYPELESS",
    "DXGI_FORMAT_R8G8B8A8_UNORM",
    "DXGI_FORMAT_R8G8B8A8_UNORM_SRGB",
    "DXGI_FORMAT_R8G8B8A8_UINT",
    "DXGI_FORMAT_R8G8B8A8_SNORM",
    "DXGI_FORMAT_R8G8B8A8_SINT",
    "DXGI_FORMAT_R16G16_TYPELESS",
    "DXGI_FORMAT_R16G16_FLOAT",
    "DXGI_FORMAT_R16G16_UNORM",
    "DXGI_FORMAT_R16G16_UINT",
    "DXGI_FORMAT_R16G16_SNORM",
    "DXGI_FORMAT_R16G16_SINT",
    "DXGI_FORMAT_R32_TYPELESS",
    "DXGI_FORMAT_D32_FLOAT",
    "DXGI_FORMAT_R32_FLOAT",
    "DXGI_FORMAT_R32_UINT",
    "DXGI_FORMAT_R32_SINT",
    "DXGI_FORMAT_R24G8_TYPELESS",
    "DXGI_FORMAT_D24_UNORM_S8_UINT",
    "DXGI_FORMAT_R24_UNORM_X8_TYPELESS",
    "DXGI_FORMAT_X24_TYPELESS_G8_UINT",
    "DXGI_FORMAT_R8G8_TYPELESS",
    "DXGI_FORMAT_R8G8_UNORM",
    "DXGI_FORMAT_R8G8_UINT",
    "DXGI_FORMAT_R8G8_SNORM",
    "DXGI_FORMAT_R8G8_SINT",
    "DXGI_FORMAT_R16_TYPELESS",
    "DXGI_FORMAT_R16_FLOAT",
    "DXGI_FORMAT_D16_UNORM",
    "DXGI_FORMAT_R16_UNORM",
    "DXGI_FORMAT_R16_UINT",
    "DXGI_FORMAT_R16_SNORM",
    "DXGI_FORMAT_R16_SINT",
    "DXGI_FORMAT_R8_TYPELESS",
    "DXGI_FORMAT_R8_UNORM",
    "DXGI_FORMAT_R8_UINT",
    "DXGI_FORMAT_R8_SNORM",
    "DXGI_FORMAT_R8_SINT",
    "DXGI_FORMAT_A8_UNORM",
    "DXGI_FORMAT_R1_UNORM",
    "DXGI_FORMAT_R9G9B9E5_SHAREDEXP",
    "DXGI_FORMAT_R8G8_B8G8_UNORM",
    "DXGI_FORMAT_G8R8_G8B8_UNORM",
    "DXGI_FORMAT_BC1_TYPELESS",
    "DXGI_FORMAT_BC1_UNORM",
    "DXGI_FORMAT_BC1_UNORM_SRGB",
    "DXGI_FORMAT_BC2_TYPELESS",
    "DXGI_FORMAT_BC2_UNORM",
    "DXGI_FORMAT_BC2_UNORM_SRGB",
    "DXGI_FORMAT_BC3_TYPELESS",
    "DXGI_FORMAT_BC3_UNORM",
    "DXGI_FORMAT_BC3_UNORM_SRGB",
    "DXGI_FORMAT_BC4_TYPELESS",
    "DXGI_FORMAT_BC4_UNORM",
    "DXGI_FORMAT_BC4_SNORM",
    "DXGI_FORMAT_BC5_TYPELESS",
    "DXGI_FORMAT_BC5_UNORM",
    "DXGI_FORMAT_BC5_SNORM",
    "DXGI_FORMAT_B5G6R5_UNORM",
    "DXGI_FORMAT_B5G5R5A1_UNORM",
    "DXGI_FORMAT_B8G8R8A8_UNORM",
    "DXGI_FORMAT_B8G8R8X8_UNORM",
    "DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM",
    "DXGI_FORMAT_B8G8R8A8_TYPELESS",
    "DXGI_FORMAT_B8G8R8A8_UNORM_SRGB",
    "DXGI_FORMAT_B8G8R8X8_TYPELESS",
    "DXGI_FORMAT_B8G8R8X8_UNORM_SRGB",
    "DXGI_FORMAT_BC6H_TYPELESS",
    "DXGI_FORMAT_BC6H_UF16",
    "DXGI_FORMAT_BC6H_SF16",
    "DXGI_FORMAT_BC7_TYPELESS",
    "DXGI_FORMAT_BC7_UNORM",
    "DXGI_FORMAT_BC7_UNORM_SRGB",
    "DXGI_FORMAT_AYUV",
    "DXGI_FORMAT_Y410",
    "DXGI_FORMAT_Y416",
    "DXGI_FORMAT_NV12",
    "DXGI_FORMAT_P010",
    "DXGI_FORMAT_P016",
    "DXGI_FORMAT_420_OPAQUE",
    "DXGI_FORMAT_YUY2",
    "DXGI_FORMAT_Y210",
    "DXGI_FORMAT_Y216",
    "DXGI_FORMAT_NV11",
    "DXGI_FORMAT_AI44",
    "DXGI_FORMAT_IA44",
    "DXGI_FORMAT_P8",
    "DXGI_FORMAT_A8P8",
    "DXGI_FORMAT_B4G4R4A4_UNORM",

    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,

    "DXGI_FORMAT_P208",
    "DXGI_FORMAT_V208",
    "DXGI_FORMAT_V408"
  };

  const char *display_base_t::dxgi_format_to_string(DXGI_FORMAT format) {
    auto idx = static_cast<std::size_t>(format);
    if (idx < std::size(format_str) && format_str[idx] != nullptr) {
      return format_str[idx];
    }
    return "DXGI_FORMAT_UNKNOWN";
  }

  const char *display_base_t::colorspace_to_string(DXGI_COLOR_SPACE_TYPE type) {
    const char *type_str[] = {
      "DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709",
      "DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709",
      "DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709",
      "DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P2020",
      "DXGI_COLOR_SPACE_RESERVED",
      "DXGI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601",
      "DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709",
      "DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020",
      "DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020",
      "DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020",
      "DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_TOPLEFT_P2020",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020",
      "DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020",
      "DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020",
      "DXGI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P709",
      "DXGI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P2020",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P709",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P2020",
      "DXGI_COLOR_SPACE_YCBCR_STUDIO_G24_TOPLEFT_P2020",
    };

    if (type < ARRAYSIZE(type_str)) {
      return type_str[type];
    } else {
      return "UNKNOWN";
    }
  }

}  // namespace platf::dxgi

namespace platf {
  capture_device_scope_t::capture_device_scope_t() {
    if (!dxgi::t_shared_devices) {
      dxgi::t_shared_devices = new dxgi::shared_devices_t;
      owner_ = true;
    }
  }

  capture_device_scope_t::~capture_device_scope_t() {
    if (owner_) {
      delete std::exchange(dxgi::t_shared_devices, nullptr);
    }
  }

  int capture_device_scope_t::created() const {
    return dxgi::t_shared_devices->created();
  }

  int capture_device_scope_t::reused() const {
    return dxgi::t_shared_devices->reused();
  }

  std::shared_ptr<void> capture_device_scope_t::keep_devices() const {
    auto devices = dxgi::t_shared_devices->share_all();
    if (devices.empty()) {
      return nullptr;
    }
    for (auto &d : devices) {
      // 探測用過的貼圖現在就還回去，不要佔著顯示記憶體等擷取開好
      dxgi::device_ctx_t ctx;
      d->GetImmediateContext(&ctx);
      ctx->ClearState();
      ctx->Flush();
    }
    return std::make_shared<std::vector<dxgi::device_t>>(std::move(devices));
  }

  std::shared_ptr<void> warm_capture_device() {
    const auto packed = dxgi::s_last_capture_luid.load(std::memory_order_relaxed);
    if (packed == 0) {
      return nullptr;
    }
    const LUID luid {static_cast<DWORD>(packed & 0xFFFFFFFFu), static_cast<LONG>(packed >> 32)};
    auto adapter = dxgi::display_base_t::find_adapter_by_luid(luid);
    dxgi::device_t device;
    if (!adapter || FAILED(dxgi::create_capture_device(adapter.get(), device))) {
      return nullptr;
    }
    return std::make_shared<dxgi::device_t>(std::move(device));
  }

  std::shared_ptr<void> release_display_keep_device(std::shared_ptr<display_t> &disp) {
    dxgi::device_t device;
    dxgi::device_ctx_t ctx;
    // 別的執行緒還握著 display（放棄等待的那條路）就不留：它可能正卡在這個裝置的鎖裡
    if (disp.use_count() == 1) {
      if (auto *base = dynamic_cast<dxgi::display_base_t *>(disp.get()); base && base->device && base->device_ctx) {
        base->device->AddRef();
        device.reset(base->device.get());
        base->device_ctx->AddRef();
        ctx.reset(base->device_ctx.get());
      }
    }
    disp.reset();
    if (!device || FAILED(device->GetDeviceRemovedReason())) {
      return nullptr;
    }
    // 舊的貼圖現在就還回去，不要跟新的 display 一起佔著顯示記憶體
    ctx->ClearState();
    ctx->Flush();
    return std::make_shared<dxgi::device_t>(std::move(device));
  }

  /**
   * Pick a display adapter and capture method.
   * @param hwdevice_type enables possible use of hardware encoder
   */
  std::shared_ptr<display_t> display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config) {
    // §REVIEW-1224 P11-1：開不起來時不知道是不是沿用的裝置造成的，這個範圍剩下的時間改回每次建新的（換擷取方式、
    // 呼叫端隔 200 ms 的重試，都跟沒有共用時一樣）
    const auto opened = [](int init_rc) {
      if (init_rc != 0 && dxgi::t_shared_devices) {
        dxgi::t_shared_devices->stop_sharing();
      }
      return init_rc == 0;
    };

    // §PALVR-DIRECT：captureSource=2 只建 display_palvr_t。放在 =1 之前，下面 =1 的本體不改。
    if (config.captureSource == 2) {
      if (hwdevice_type == mem_type_e::dxgi) {
        auto disp = std::make_shared<dxgi::display_palvr_t>();
        if (opened(disp->init(config))) {
          return disp;
        }
      } else {
        BOOST_LOG(error) << "[VIPLE-PALVR] captureSource=2 needs a hardware (dxgi) encoder"sv;
      }
      return nullptr;
    }

    // §VR-WIN-RUNTIME（異色瞳 Windows M1）：這一場協商成 runtime 路徑（rtsp.cpp 帶進 vrWinRuntime）→ runtime 經 named pipe 交的
    // OPAQUE_WIN32 擷取環＋CUDA NVENC（跟 Linux 同一份 display_linux_vr.cpp）。編碼器探測（vrWinRuntime 永遠是 false）照舊走 display_vr_t
    if (config.captureSource == 1 && !config.vrClip && config.vrWinRuntime) {
      return linux_vr::make_display(hwdevice_type, display_name, config);
    }

    // M1b S1-08：VR 擷取（captureSource=1）只有硬體編碼路徑（display_vr_t）；不看 capture 設定、不碰桌面 output
    if (config.captureSource == 1) {
      if (hwdevice_type == mem_type_e::dxgi && config.vrClip) {
        // §VR-NETBENCH：VR 網路測試播放預錄片段
        auto disp = std::make_shared<dxgi::display_vr_clip_t>();
        if (!disp->init(config)) {
          return disp;
        }
        return nullptr;
      }
      if (hwdevice_type == mem_type_e::dxgi) {
        auto disp = std::make_shared<dxgi::display_vr_t>();
        if (opened(disp->init(config))) {
          return disp;
        }
      } else {
        BOOST_LOG(error) << "[VIPLE-VR-CAP] captureSource=1 needs a hardware (dxgi) encoder"sv;
      }
      return nullptr;
    }

    if (config::video.capture == "ddx" || config::video.capture.empty()) {
      if (hwdevice_type == mem_type_e::dxgi) {
        auto disp = std::make_shared<dxgi::display_ddup_vram_t>();

        if (opened(disp->init(config, display_name))) {
          return disp;
        }
      } else if (hwdevice_type == mem_type_e::system) {
        auto disp = std::make_shared<dxgi::display_ddup_ram_t>();

        if (opened(disp->init(config, display_name))) {
          return disp;
        }
      }
    }

    if (config::video.capture == "wgc" || config::video.capture.empty()) {
      if (hwdevice_type == mem_type_e::dxgi) {
        auto disp = std::make_shared<dxgi::display_wgc_vram_t>();

        if (opened(disp->init(config, display_name))) {
          return disp;
        }
      } else if (hwdevice_type == mem_type_e::system) {
        auto disp = std::make_shared<dxgi::display_wgc_ram_t>();

        if (opened(disp->init(config, display_name))) {
          return disp;
        }
      }
    }

    // ddx and wgc failed
    return nullptr;
  }

  std::vector<std::string> display_names(mem_type_e) {
    std::vector<std::string> display_names;

    HRESULT status;

    BOOST_LOG(debug) << "Detecting monitors..."sv;

    // §REVIEW-1224 P11-1：這裡測過的裝置可能接著給 init() 用，所以列舉也要在同樣的行程設定之後做；同一張卡的輸出共用一個裝置
    dxgi::prepare_process_for_dxgi();
    capture_device_scope_t shared_devices;

    // We sync the thread desktop once before we start the enumeration process
    // to ensure test_dxgi_duplication() returns consistent results for all GPUs
    // even if the current desktop changes during our enumeration process.
    // It is critical that we either fully succeed in enumeration or fully fail,
    // otherwise it can lead to the capture code switching monitors unexpectedly.
    syncThreadDesktop();

    dxgi::factory1_t factory;
    status = CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create DXGIFactory1 [0x"sv << util::hex(status).to_string_view() << ']';
      return {};
    }

    dxgi::adapter_t::pointer adapter_p = nullptr;
    for (int x = 0; SUCCEEDED(factory->EnumAdapters1(x, &adapter_p)) && adapter_p != nullptr; ++x) {
      dxgi::adapter_t adapter {adapter_p};
      DXGI_ADAPTER_DESC1 adapter_desc;
      adapter->GetDesc1(&adapter_desc);

      BOOST_LOG(debug)
        << std::endl
        << "====== ADAPTER ====="sv << std::endl
        << "Device Name      : "sv << utf_utils::to_utf8(adapter_desc.Description) << std::endl
        << "Device Vendor ID : 0x"sv << util::hex(adapter_desc.VendorId).to_string_view() << std::endl
        << "Device Device ID : 0x"sv << util::hex(adapter_desc.DeviceId).to_string_view() << std::endl
        << "Device Video Mem : "sv << adapter_desc.DedicatedVideoMemory / 1048576 << " MiB"sv << std::endl
        << "Device Sys Mem   : "sv << adapter_desc.DedicatedSystemMemory / 1048576 << " MiB"sv << std::endl
        << "Share Sys Mem    : "sv << adapter_desc.SharedSystemMemory / 1048576 << " MiB"sv << std::endl
        << std::endl
        << "    ====== OUTPUT ======"sv << std::endl;

      dxgi::output_t::pointer output_p = nullptr;
      for (int y = 0; SUCCEEDED(adapter->EnumOutputs(y, &output_p)) && output_p != nullptr; ++y) {
        dxgi::output_t output {output_p};

        DXGI_OUTPUT_DESC desc;
        output->GetDesc(&desc);

        auto device_name = utf_utils::to_utf8(desc.DeviceName);

        auto width = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
        auto height = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;

        BOOST_LOG(debug)
          << "    Output Name       : "sv << device_name << std::endl
          << "    AttachedToDesktop : "sv << (desc.AttachedToDesktop ? "yes"sv : "no"sv) << std::endl
          << "    Resolution        : "sv << width << 'x' << height << std::endl
          << std::endl;

        // Don't include the display in the list if we can't actually capture it
        if (desc.AttachedToDesktop && dxgi::test_dxgi_duplication(adapter, output, true)) {
          display_names.emplace_back(std::move(device_name));
        }
      }
    }

    return display_names;
  }

  /**
   * @brief Returns if GPUs/drivers have changed since the last call to this function.
   * @return `true` if a change has occurred or if it is unknown whether a change occurred.
   */
  bool needs_encoder_reenumeration() {
    // Serialize access to the static DXGI factory
    static std::mutex reenumeration_state_lock;
    auto lg = std::lock_guard(reenumeration_state_lock);

    // Keep a reference to the DXGI factory, which will keep track of changes internally.
    static dxgi::factory1_t factory;
    if (!factory || !factory->IsCurrent()) {
      factory.reset();

      auto status = CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create DXGIFactory1 [0x"sv << util::hex(status).to_string_view() << ']';
        factory.release();
      }

      // Always request reenumeration on the first streaming session just to ensure we
      // can deal with any initialization races that may occur when the system is booting.
      BOOST_LOG(info) << "Encoder reenumeration is required"sv;
      return true;
    } else {
      // The DXGI factory from last time is still current, so no encoder changes have occurred.
      return false;
    }
  }

  /**
   * @brief §VR-PROBE-CACHE：VR 編碼器探測的快取要不要作廢（說明見 common.h）。
   *        和 needs_encoder_reenumeration() 各留各的 factory：那一個被問過就換新，桌面探測靠它的變動訊號。
   */
  bool vr_probe_gpu_changed() {
    static std::mutex vr_probe_state_lock;
    auto lg = std::lock_guard(vr_probe_state_lock);

    static dxgi::factory1_t factory;
    if (factory && factory->IsCurrent()) {
      return false;
    }

    // 先換新的 factory 再回報：呼叫端接著做的探測期間若又有變動，下一次問會看到
    factory.reset();
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory))) {
      factory.release();
    }
    return true;
  }
}  // namespace platf
