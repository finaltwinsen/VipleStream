/**
 * @file src/platform/windows/display_palvr.cpp
 * @brief §PALVR-DIRECT：display_palvr_t，captureSource = 2。
 *
 * 從 palvr bridge 取元件寫好的並排貼圖。不讀 display_vr_t 的狀態，也不 GPU Wait 元件的 fence。
 * 元件沒連上、或 writer 心跳超過 1 秒時推黑幀；沒有畫面可交時最多每 100 ms 叫一次回呼，
 * 讓擷取執行緒停得下來，不會被 hang detector 當成卡死。
 */
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>

#include "display.h"
#include "display_vram.h"
#include "misc.h"
#include "utf_utils.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/windows/palvr_bridge_win.h"
#include "src/vr/palvr_abi.h"

namespace platf::dxgi {
  using namespace std::literals;

  namespace {
    constexpr auto k_black_interval = 100ms;
  }

  int display_palvr_t::init(const ::video::config_t &config) {
    if (!vr::palvr::start()) {
      BOOST_LOG(error) << "[VIPLE-PALVR] init: bridge did not start"sv;
      return -1;
    }
    // init 失敗要把這一場的武裝清掉。條碼模式的 bridge 是 services 開的，這裡不關。
    struct fail_t {
      bool ok = false;
      ~fail_t() {
        if (ok) {
          return;
        }
        vr::palvr::clear_session();
        if (vr::palvr::barcode_period() <= 0) {
          vr::palvr::stop();
        }
      }
    } fail;

    if (config.width <= 0 || config.height <= 0 || config.framerate <= 0) {
      BOOST_LOG(error) << "[VIPLE-PALVR] init: invalid shape "sv << config.width << 'x' << config.height << '@' << config.framerate;
      return -1;
    }

    const auto picked = vr::palvr::encoder_adapter();
    if (!picked.ok) {
      BOOST_LOG(error) << "[VIPLE-PALVR] init: no adapter"sv;
      return -1;
    }
    const LUID luid {picked.low, static_cast<LONG>(picked.high)};
    adapter = find_adapter_by_luid(luid);
    if (!adapter) {
      BOOST_LOG(error) << "[VIPLE-PALVR] init: adapter LUID not found luid="sv << picked.low << ':' << picked.high;
      return -1;
    }
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **) &factory))) {
      BOOST_LOG(error) << "[VIPLE-PALVR] init: CreateDXGIFactory1 failed"sv;
      return -1;
    }

    width = config.width;
    height = config.height;
    env_width = width;
    env_height = height;
    offset_x = 0;
    offset_y = 0;
    width_before_rotation = width;
    height_before_rotation = height;
    display_rotation = DXGI_MODE_ROTATION_IDENTITY;
    capture_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    display_refresh_rate = DXGI_RATIONAL {(UINT) config.framerate, 1};
    display_refresh_rate_rounded = config.framerate;
    client_frame_rate = config.framerate;
    client_frame_rate_strict = {0, 0};

    if (init_device(adapter.get()) || configure_frame_latency()) {
      return -1;
    }
    if (!device_ctx4) {
      BOOST_LOG(error) << "[VIPLE-PALVR] init: ID3D11DeviceContext4 is required for fence synchronization"sv;
      return -1;
    }
    {
      dxgi_t dxgi_dev;
      if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), (void **) &dxgi_dev)) || FAILED(dxgi_dev->SetGPUThreadPriority(7))) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] init: failed to raise capture GPU thread priority"sv;
      }
    }
    if (!timer || !*timer) {
      BOOST_LOG(error) << "[VIPLE-PALVR] init: uninitialized high precision timer"sv;
      return -1;
    }

    DXGI_ADAPTER_DESC desc {};
    adapter->GetDesc(&desc);
    BOOST_LOG(info) << "[VIPLE-PALVR] init adapter="sv << utf_utils::to_utf8(desc.Description)
                    << " luid="sv << desc.AdapterLuid.LowPart << ':' << desc.AdapterLuid.HighPart
                    << " size="sv << width << 'x' << height << '@' << config.framerate;
    // RTSP 已經武裝時這裡不再印第二次。沒有經過 RTSP 的 captureSource=2 也要武裝，合成姿態才會停。
    vr::palvr::arm_session();
    fail.ok = true;
    return 0;
  }

  capture_e display_palvr_t::snapshot(const pull_free_image_cb_t &, std::shared_ptr<platf::img_t> &, std::chrono::milliseconds, bool) {
    return capture_e::timeout;
  }

  capture_e display_palvr_t::release_snapshot() {
    return capture_e::ok;
  }

  bool display_palvr_t::is_hdr() {
    return false;
  }

  bool display_palvr_t::get_hdr_metadata(SS_HDR_METADATA &metadata) {
    std::memset(&metadata, 0, sizeof(metadata));
    return false;
  }

  bool display_palvr_t::is_event_driven() {
    return true;
  }

  std::vector<DXGI_FORMAT> display_palvr_t::get_supported_capture_formats() {
    return {DXGI_FORMAT_B8G8R8A8_UNORM};
  }

  capture_e display_palvr_t::push_black(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb) {
    std::shared_ptr<platf::img_t> img;
    if (!pull_free_image_cb(img)) {
      return capture_e::ok;
    }
    if (complete_img(img.get(), true)) {
      return capture_e::error;
    }
    static_cast<img_d3d_t *>(img.get())->blank = true;
    ::video::vr_frame_meta_t meta {};
    meta.valid = false;
    meta.flags = PALVR_FRM_POSE_FALLBACK;
    img->vr = meta;
    const auto now = std::chrono::steady_clock::now();
    img->frame_timestamp = now;
    last_black_ = now;
    last_push_qpc_ = platf::qpc_counter();
    if (!push_captured_image_cb(std::move(img), true)) {
      return capture_e::ok;
    }
    return capture_e::timeout;
  }

  capture_e display_palvr_t::capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *) {
    struct leave_t {
      ~leave_t() {
        vr::palvr::end_capture_consumer();
        vr::palvr::clear_session();
        if (vr::palvr::barcode_period() <= 0) {
          vr::palvr::stop();
        }
      }
    } leave;

    HANDLE fence_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_evt) {
      BOOST_LOG(error) << "[VIPLE-PALVR] capture failed to create fence event err="sv << GetLastError();
      return capture_e::error;
    }
    struct evt_t {
      HANDLE h = nullptr;
      ~evt_t() {
        if (h) {
          CloseHandle(h);
        }
      }
    } evt {fence_evt};

    vr::palvr::begin_capture_consumer();
    BOOST_LOG(info) << "[VIPLE-PALVR] capture thread running"sv;

    device1_t dev1;
    device5_t dev5;
    if (FAILED(device->QueryInterface(__uuidof(ID3D11Device1), (void **) &dev1)) ||
        FAILED(device->QueryInterface(__uuidof(ID3D11Device5), (void **) &dev5))) {
      BOOST_LOG(error) << "[VIPLE-PALVR] ID3D11Device1/5 not available"sv;
      return capture_e::error;
    }

    struct ring_t {
      uint64_t generation = 0;
      texture2d_t tex[PALVR_TEX_COUNT];
      fence_t shared;
      fence_t consumed;
      HANDLE frame_evt = nullptr;
      uint64_t last_signaled = 0;
      bool open = false;
    } ring;

    const int budget_ms = std::clamp(config::vr.capture_late_max_ms, 20, 250);
    const int64_t qpf = platf::qpc_frequency();
    const int64_t keepalive_ticks = qpf > 0 ? qpf / 10 : 0;
    uint32_t last_open_hr = 0;
    bool open_hr_logged = false;

    auto keepalive = [&]() -> capture_e {
      const int64_t now = platf::qpc_counter();
      if (last_push_qpc_ != 0 && keepalive_ticks > 0 && now - last_push_qpc_ < keepalive_ticks) {
        return capture_e::timeout;
      }
      last_push_qpc_ = now;
      if (!push_captured_image_cb(nullptr, false)) {
        return capture_e::ok;
      }
      return capture_e::timeout;
    };

    auto signal_consumed = [&](uint64_t value) {
      if (!ring.consumed || !device_ctx4 || value == 0 || value <= ring.last_signaled) {
        return;
      }
      device_ctx4->Signal(ring.consumed.get(), value);
      device_ctx->Flush();
      ring.last_signaled = value;
    };

    // 回傳 1＝到值，0＝逾時，-1＝裝置遺失。只在 CPU 等，不呼叫 ID3D11DeviceContext4::Wait。
    auto wait_fence = [&](ID3D11Fence *fence, uint64_t value, uint32_t ms, uint64_t &observed) -> int {
      observed = 0;
      if (!fence) {
        return -1;
      }
      observed = fence->GetCompletedValue();
      if (observed == UINT64_MAX) {
        return -1;
      }
      if (observed >= value) {
        return 1;
      }
      ResetEvent(fence_evt);
      if (FAILED(fence->SetEventOnCompletion(value, fence_evt))) {
        observed = fence->GetCompletedValue();
        if (observed == UINT64_MAX) {
          return -1;
        }
        return observed >= value ? 1 : 0;
      }
      const DWORD w = WaitForSingleObject(fence_evt, ms);
      observed = fence->GetCompletedValue();
      if (observed == UINT64_MAX) {
        return -1;
      }
      if (w == WAIT_OBJECT_0 || observed >= value) {
        return 1;
      }
      return 0;
    };

    auto consider_black = [&]() -> capture_e {
      const auto now = std::chrono::steady_clock::now();
      if (now - last_black_ >= k_black_interval) {
        return push_black(push_captured_image_cb, pull_free_image_cb);
      }
      return keepalive();
    };

    while (true) {
      if (device && device->GetDeviceRemovedReason() != S_OK) {
        BOOST_LOG(error) << "[VIPLE-PALVR] capture device removed; reinit"sv;
        return capture_e::reinit;
      }

      const auto src = vr::palvr::source();
      const auto ph = vr::palvr::phase();
      const bool live = src.ready && ph == vr::palvr::phase_e::live;
      if (!live) {
        if (ring.open) {
          ring = ring_t {};
        }
        if (const auto r = consider_black(); r != capture_e::timeout) {
          return r;
        }
        Sleep(10);
        continue;
      }

      if (!ring.open || ring.generation != src.generation) {
        ring = ring_t {};
        DXGI_ADAPTER_DESC adesc {};
        adapter->GetDesc(&adesc);
        if (src.luid_low != adesc.AdapterLuid.LowPart || src.luid_high != adesc.AdapterLuid.HighPart) {
          BOOST_LOG(warning) << "[VIPLE-PALVR] frame source gen="sv << src.generation << " is on a different adapter; reinit"sv;
          return capture_e::reinit;
        }
        if (src.width != static_cast<uint32_t>(width) || src.height != static_cast<uint32_t>(height)) {
          BOOST_LOG(warning) << "[VIPLE-PALVR] ring "sv << src.width << 'x' << src.height << " != display "sv << width << 'x' << height << "; reinit"sv;
          return capture_e::reinit;
        }
        std::string err;
        uint32_t err_hr = 0;
        for (uint32_t i = 0; i < PALVR_TEX_COUNT && err.empty(); ++i) {
          const HRESULT hr = dev1->OpenSharedResource1(static_cast<HANDLE>(src.tex_nt[i]), __uuidof(ID3D11Texture2D), (void **) &ring.tex[i]);
          if (FAILED(hr)) {
            err = std::format("open-texture[{}]", i);
            err_hr = static_cast<uint32_t>(hr);
          }
        }
        if (err.empty()) {
          const HRESULT hr = dev5->OpenSharedFence(static_cast<HANDLE>(src.shared_fence_nt), __uuidof(ID3D11Fence), (void **) &ring.shared);
          if (FAILED(hr)) {
            err = "open-shared-fence";
            err_hr = static_cast<uint32_t>(hr);
          }
        }
        if (err.empty()) {
          const HRESULT hr = dev5->OpenSharedFence(static_cast<HANDLE>(src.consumed_fence_nt), __uuidof(ID3D11Fence), (void **) &ring.consumed);
          if (FAILED(hr)) {
            err = "open-consumed-fence";
            err_hr = static_cast<uint32_t>(hr);
          }
        }
        if (err.empty() && ring.tex[0]) {
          D3D11_TEXTURE2D_DESC d {};
          ring.tex[0]->GetDesc(&d);
          if (d.Width != static_cast<UINT>(width) || d.Height != static_cast<UINT>(height) || d.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            BOOST_LOG(warning) << "[VIPLE-PALVR] ring "sv << d.Width << 'x' << d.Height << " fmt="sv << static_cast<uint32_t>(d.Format)
                               << " != display "sv << width << 'x' << height << "; reinit"sv;
            return capture_e::reinit;
          }
        }
        if (!err.empty()) {
          ring = ring_t {};
          if (!open_hr_logged || err_hr != last_open_hr) {
            open_hr_logged = true;
            last_open_hr = err_hr;
            BOOST_LOG(error) << "[VIPLE-PALVR] open gen="sv << src.generation << " failed: "sv << err << " hr="sv << std::format("{:#x}", err_hr);
          }
          if (device->GetDeviceRemovedReason() != S_OK) {
            return capture_e::reinit;
          }
          if (const auto r = keepalive(); r != capture_e::timeout) {
            return r;
          }
          Sleep(100);
          continue;
        }
        ring.generation = src.generation;
        ring.frame_evt = static_cast<HANDLE>(src.evt_frame);
        ring.last_signaled = 0;
        ring.open = true;
        open_hr_logged = false;
        const uint64_t done = ring.consumed->GetCompletedValue();
        if (done != UINT64_MAX) {
          ring.last_signaled = done;
        }
        BOOST_LOG(info) << "[VIPLE-PALVR] opened gen="sv << src.generation << " ring="sv << width << 'x' << height;
      }

      const DWORD w = ring.frame_evt ? WaitForSingleObject(ring.frame_evt, 100) : WAIT_TIMEOUT;
      if (w != WAIT_OBJECT_0 && w != WAIT_TIMEOUT) {
        if (const auto r = keepalive(); r != capture_e::timeout) {
          return r;
        }
        continue;
      }

      palvr_frame_desc_t desc {};
      uint64_t skipped = 0;
      const auto rd = vr::palvr::read_latest(desc, skipped);
      if (rd == vr::palvr::read_e::none || rd == vr::palvr::read_e::torn) {
        if (w == WAIT_TIMEOUT) {
          if (const auto r = consider_black(); r != capture_e::timeout) {
            return r;
          }
        } else if (const auto r = keepalive(); r != capture_e::timeout) {
          return r;
        }
        continue;
      }
      if (rd == vr::palvr::read_e::invalid) {
        if (desc.gpu_done_ticks != 0) {
          signal_consumed(desc.fence_value);
        }
        vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 0, 1);
        if (const auto r = keepalive(); r != capture_e::timeout) {
          return r;
        }
        continue;
      }

      const int fps = client_frame_rate > 0 ? client_frame_rate : 90;
      const uint32_t first_ms = static_cast<uint32_t>(std::max(1, 1000 / fps));
      const int64_t evt_qpc = platf::qpc_counter();
      uint64_t observed = 0;
      int wr = wait_fence(ring.shared.get(), desc.fence_value, first_ms, observed);
      bool gen_gone = false;
      while (wr == 0 && !gen_gone) {
        const int64_t waited = qpf > 0 ? (platf::qpc_counter() - evt_qpc) * 1000 / qpf : budget_ms;
        if (waited >= budget_ms) {
          break;
        }
        const auto slice = static_cast<uint32_t>(std::min<int64_t>(budget_ms - waited, 5));
        wr = wait_fence(ring.shared.get(), desc.fence_value, std::max<uint32_t>(1, slice), observed);
        const auto now_src = vr::palvr::source();
        if (!now_src.ready || now_src.generation != ring.generation) {
          gen_gone = true;
        }
      }
      if (gen_gone) {
        continue;
      }
      if (wr < 0 || (device && device->GetDeviceRemovedReason() != S_OK)) {
        vr::palvr::request_bye(PALVR_BYE_DEVICE_LOST);
        if (device && device->GetDeviceRemovedReason() != S_OK) {
          BOOST_LOG(error) << "[VIPLE-PALVR] capture device removed; reinit"sv;
          return capture_e::reinit;
        }
        BOOST_LOG(warning) << "[VIPLE-PALVR] fence device lost seq="sv << desc.frame_seq;
        if (const auto r = consider_black(); r != capture_e::timeout) {
          return r;
        }
        continue;
      }
      if (wr != 1) {
        if (!timeout_logged_) {
          timeout_logged_ = true;
          BOOST_LOG(info) << "[VIPLE-PALVR] fence timeout seq="sv << desc.frame_seq << " fence="sv << desc.fence_value << " budgetMs="sv << budget_ms;
        }
        signal_consumed(desc.fence_value);
        vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 1, 0);
        if (const auto r = keepalive(); r != capture_e::timeout) {
          return r;
        }
        continue;
      }

      const auto frame_ts = frame_timestamp_from_qpc(desc.present_ticks);
      if (const int rate_div = ::video::vr_rate_pub_div.load(std::memory_order_relaxed); rate_div > 1 && client_frame_rate > 0) {
        const int64_t last_sent_ns = ::video::vr_rate_pub_last_sent_ns.load(std::memory_order_relaxed);
        const int64_t img_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(frame_ts.time_since_epoch()).count();
        const int64_t cap_period_ns = 1000000000ll / client_frame_rate;
        if (last_sent_ns != 0 && img_ns > 0 && img_ns - last_sent_ns < cap_period_ns * (2 * static_cast<int64_t>(rate_div) - 1) / 2) {
          if (vr::palvr::barcode_period() > 0 && desc.tex_idx < PALVR_TEX_COUNT && ring.tex[desc.tex_idx]) {
            vr::palvr::barcode_from_texture(device.get(), device_ctx.get(), ring.tex[desc.tex_idx].get(), desc);
          }
          signal_consumed(desc.fence_value);
          vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 0, 0);
          if (const auto r = keepalive(); r != capture_e::timeout) {
            return r;
          }
          continue;
        }
      }

      std::shared_ptr<platf::img_t> img_base;
      if (!pull_free_image_cb(img_base)) {
        signal_consumed(desc.fence_value);
        return capture_e::ok;
      }
      if (complete_img(img_base.get(), false)) {
        signal_consumed(desc.fence_value);
        return capture_e::error;
      }
      auto *img = static_cast<img_d3d_t *>(img_base.get());
      if (desc.tex_idx >= PALVR_TEX_COUNT || !ring.tex[desc.tex_idx]) {
        signal_consumed(desc.fence_value);
        vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 0, 1);
        continue;
      }
      {
        texture_fence_helper fence_helper(device_ctx4.get(), img);
        if (!fence_helper.arm()) {
          signal_consumed(desc.fence_value);
          return capture_e::error;
        }
        device_ctx->CopyResource(img->capture_texture.get(), ring.tex[desc.tex_idx].get());
        if (vr::palvr::barcode_period() > 0) {
          vr::palvr::barcode_from_texture(device.get(), device_ctx.get(), ring.tex[desc.tex_idx].get(), desc);
        }
      }
      signal_consumed(desc.fence_value);
      vr::palvr::note_consume(desc.fence_value, desc.frame_seq, 1, skipped, 0, 0);
      img->blank = false;

      ::video::vr_frame_meta_t meta {};
      // POSE_NONE 不複製對方的位移與旋轉。0x81 的四元數解不回「沒有姿態」，封包端看到 pose_none 會改走 short header。
      const bool pose_none = (desc.flags & PALVR_FRM_POSE_NONE) != 0;
      meta.pose_none = pose_none;
      if (!pose_none) {
        meta.valid = (desc.flags & PALVR_FRM_POSE_VALID) != 0;
        meta.echoSampleId = (desc.flags & PALVR_FRM_ECHO_MATCHED) != 0 ? desc.sample_id : 0;
        std::memcpy(meta.pos, desc.render_pos, sizeof meta.pos);
        std::memcpy(meta.rot, desc.render_rot, sizeof meta.rot);
        meta.flags = static_cast<uint8_t>(desc.flags & 0xFFu);
      }
      meta.layout_epoch = vr::palvr::published_layout_epoch();
      meta.space_epoch = static_cast<uint16_t>(desc.space_epoch);
      meta.frame_id = desc.frame_seq;
      meta.present_qpc = desc.present_ticks;
      img_base->vr = meta;
      img_base->frame_timestamp = frame_ts;
      last_push_qpc_ = platf::qpc_counter();
      if (!push_captured_image_cb(std::move(img_base), true)) {
        return capture_e::ok;
      }
    }
  }

}  // namespace platf::dxgi
