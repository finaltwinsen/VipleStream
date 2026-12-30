/**
 * @file src/platform/windows/display_wgc.cpp
 * @brief Definitions for WinRT Windows.Graphics.Capture API
 */
// platform includes
#include <dxgi1_2.h>

// standard includes
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

// local includes
#include "display.h"
#include "display_ram_rotate.h"
#include "misc.h"
#include "src/logging.h"

// Gross hack to work around MINGW-packages#22160
#define ____FIReference_1_boolean_INTERFACE_DEFINED__

#include <Windows.Graphics.Capture.Interop.h>
#include <winrt/windows.foundation.h>
#include <winrt/windows.foundation.metadata.h>
#include <winrt/windows.graphics.directx.direct3d11.h>

namespace platf {
  using namespace std::literals;
}

namespace winrt {
  using namespace Windows::Foundation;
  using namespace Windows::Foundation::Metadata;
  using namespace Windows::Graphics::Capture;
  using namespace Windows::Graphics::DirectX::Direct3D11;

  extern "C" {
    HRESULT __stdcall CreateDirect3D11DeviceFromDXGIDevice(::IDXGIDevice *dxgiDevice, ::IInspectable **graphicsDevice);
  }

  /**
   * Windows structures sometimes have compile-time GUIDs. GCC supports this, but in a roundabout way.
   * If WINRT_IMPL_HAS_DECLSPEC_UUID is true, then the compiler supports adding this attribute to a struct. For example, Visual Studio.
   * If not, then MinGW GCC has a workaround to assign a GUID to a structure.
   */
  struct
#if WINRT_IMPL_HAS_DECLSPEC_UUID
    __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
#endif
    IDirect3DDxgiInterfaceAccess: ::IUnknown {
    virtual HRESULT __stdcall GetInterface(REFIID id, void **object) = 0;
  };
}  // namespace winrt
#if !WINRT_IMPL_HAS_DECLSPEC_UUID
static constexpr GUID GUID__IDirect3DDxgiInterfaceAccess = {
  0xA9B3D012,
  0x3DF2,
  0x4EE3,
  {0xB8, 0xD1, 0x86, 0x95, 0xF4, 0x57, 0xD3, 0xC1}
  // compare with __declspec(uuid(...)) for the struct above.
};

template<>
constexpr auto __mingw_uuidof<winrt::IDirect3DDxgiInterfaceAccess>() -> GUID const & {
  return GUID__IDirect3DDxgiInterfaceAccess;
}
#endif

namespace platf::dxgi {
  namespace {
    // §REVIEW-1215 R012：wgc_capture_t 的宣告在 display.h（本次不可改），把 FrameArrived 的 event token
    // 與回呼同步狀態放在這張表裡；解構時先撤銷事件並等進行中的回呼結束，避免解構後回呼寫入已釋放的成員。
    struct wgc_callback_state_t {
      std::atomic<bool> stopping {false};
      std::atomic<int> in_flight {0};
      winrt::event_token token {};
      bool registered = false;
    };

    std::mutex g_wgc_callback_mtx;
    std::map<const wgc_capture_t *, std::shared_ptr<wgc_callback_state_t>> g_wgc_callbacks;
  }  // namespace

  wgc_capture_t::wgc_capture_t() {
    InitializeConditionVariable(&frame_present_cv);
  }

  wgc_capture_t::~wgc_capture_t() {
    std::shared_ptr<wgc_callback_state_t> cb;
    {
      std::lock_guard lk {g_wgc_callback_mtx};
      auto it = g_wgc_callbacks.find(this);
      if (it != g_wgc_callbacks.end()) {
        cb = std::move(it->second);
        g_wgc_callbacks.erase(it);
      }
    }
    if (cb) {
      cb->stopping.store(true, std::memory_order_seq_cst);
      if (frame_pool && cb->registered) {
        try {
          frame_pool.FrameArrived(cb->token);
        } catch (...) {
        }
      }
      while (cb->in_flight.load(std::memory_order_seq_cst) > 0) {
        std::this_thread::yield();
      }
    }
    if (capture_session) {
      capture_session.Close();
    }
    if (frame_pool) {
      frame_pool.Close();
    }
    item = nullptr;
    capture_session = nullptr;
    frame_pool = nullptr;
  }

  /**
   * @brief Initialize the Windows.Graphics.Capture backend.
   * @return 0 on success, -1 on failure.
   */
  int wgc_capture_t::init(display_base_t *display, const ::video::config_t &config) {
    HRESULT status;
    dxgi::dxgi_t dxgi;
    winrt::com_ptr<::IInspectable> d3d_comhandle;
    cursor_capture_applied = -1;  // §REVIEW-1127 video #13：新的 capture session，快取作廢
    client_cursor_transition_pending = false;  // §CLIENT-CURSOR：新的 session，切換紀錄一併作廢
    client_cursor_clean_shown = false;
    try {
      if (!winrt::GraphicsCaptureSession::IsSupported()) {
        BOOST_LOG(error) << "Screen capture is not supported on this device for this release of Windows!"sv;
        return -1;
      }
      if (FAILED(status = display->device->QueryInterface(IID_IDXGIDevice, (void **) &dxgi))) {
        BOOST_LOG(error) << "Failed to query DXGI interface from device [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }
      if (FAILED(status = winrt::CreateDirect3D11DeviceFromDXGIDevice(*&dxgi, d3d_comhandle.put()))) {
        BOOST_LOG(error) << "Failed to query WinRT DirectX interface from device [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(error) << "Screen capture is not supported on this device for this release of Windows: failed to acquire device: [0x"sv << util::hex(e.code()).to_string_view() << ']';
      return -1;
    }

    DXGI_OUTPUT_DESC output_desc;
    uwp_device = d3d_comhandle.as<winrt::IDirect3DDevice>();
    display->output->GetDesc(&output_desc);

    auto monitor_factory = winrt::get_activation_factory<winrt::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    if (monitor_factory == nullptr ||
        FAILED(status = monitor_factory->CreateForMonitor(output_desc.Monitor, winrt::guid_of<winrt::IGraphicsCaptureItem>(), winrt::put_abi(item)))) {
      BOOST_LOG(error) << "Screen capture is not supported on this device for this release of Windows: failed to acquire display: [0x"sv << util::hex(status).to_string_view() << ']';
      return -1;
    }

    // §REVIEW-1215 R012：統一 WGC RAM／VRAM 兩條路徑的畫面方向。WGC 經 DWM 取得桌面方向的畫面：
    // 90／270 度時用 item.Size() 對桌面尺寸判定，確認是桌面方向就把 display 正規化成無旋轉；
    // §REVIEW-1215 R012：不修——180 度時尺寸相同、從程式分辨不出 WGC 交付的方向，沒有旋轉螢幕可以實機確認，RAM／VRAM 兩條路徑都維持原本的行為。
    const bool swaps_axes = display->display_rotation == DXGI_MODE_ROTATION_ROTATE90 ||
                            display->display_rotation == DXGI_MODE_ROTATION_ROTATE270;
    if (swaps_axes) {
      auto sz = item.Size();
      if (sz.Width == display->width && sz.Height == display->height) {
        display->display_rotation = DXGI_MODE_ROTATION_IDENTITY;
        display->width_before_rotation = display->width;
        display->height_before_rotation = display->height;
      }
    }

    if (config.dynamicRange) {
      display->capture_format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    } else {
      display->capture_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    }

    // 先清掉同一個物件上一次 init 留下的回呼狀態（正常只 init 一次，防禦性處理）。
    {
      std::shared_ptr<wgc_callback_state_t> old;
      {
        std::lock_guard lk {g_wgc_callback_mtx};
        auto it = g_wgc_callbacks.find(this);
        if (it != g_wgc_callbacks.end()) {
          old = std::move(it->second);
          g_wgc_callbacks.erase(it);
        }
      }
      if (old) {
        old->stopping.store(true, std::memory_order_seq_cst);
        if (frame_pool && old->registered) {
          try {
            frame_pool.FrameArrived(old->token);
          } catch (...) {
          }
        }
        while (old->in_flight.load(std::memory_order_seq_cst) > 0) {
          std::this_thread::yield();
        }
      }
    }

    try {
      frame_pool = winrt::Direct3D11CaptureFramePool::CreateFreeThreaded(uwp_device, static_cast<winrt::Windows::Graphics::DirectX::DirectXPixelFormat>(display->capture_format), 2, item.Size());
      capture_session = frame_pool.CreateCaptureSession(item);
      auto cb = std::make_shared<wgc_callback_state_t>();
      cb->token = frame_pool.FrameArrived([this, cb](winrt::Direct3D11CaptureFramePool const &sender, winrt::IInspectable const &args) {
        if (cb->stopping.load(std::memory_order_seq_cst)) {
          return;
        }
        cb->in_flight.fetch_add(1, std::memory_order_seq_cst);
        if (cb->stopping.load(std::memory_order_seq_cst)) {
          cb->in_flight.fetch_sub(1, std::memory_order_seq_cst);
          return;
        }
        on_frame_arrived(sender, args);
        cb->in_flight.fetch_sub(1, std::memory_order_seq_cst);
      });
      cb->registered = true;
      {
        std::lock_guard lk {g_wgc_callback_mtx};
        g_wgc_callbacks[this] = cb;
      }
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(error) << "Screen capture is not supported on this device for this release of Windows: failed to create capture session: [0x"sv << util::hex(e.code()).to_string_view() << ']';
      return -1;
    }
    try {
      if (winrt::ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
        capture_session.IsBorderRequired(false);
      } else {
        BOOST_LOG(warning) << "Can't disable colored border around capture area on this version of Windows";
      }
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Screen capture may not be fully supported on this device for this release of Windows: failed to disable border around capture area: [0x"sv << util::hex(e.code()).to_string_view() << ']';
    }
    try {
      if (winrt::ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
        capture_session.MinUpdateInterval(4ms);  // 250Hz
      } else {
        BOOST_LOG(warning) << "Can't set MinUpdateInterval on this version of Windows";
      }
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Screen capture may be capped to 60fps on this device for this release of Windows: failed to set MinUpdateInterval: [0x"sv << util::hex(e.code()).to_string_view() << ']';
    }
    try {
      capture_session.StartCapture();
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(error) << "Screen capture is not supported on this device for this release of Windows: failed to start capture: [0x"sv << util::hex(e.code()).to_string_view() << ']';
      return -1;
    }
    return 0;
  }

  /**
   * This function runs in a separate thread spawned by the frame pool and is a producer of frames.
   * To maintain parity with the original display interface, this frame will be consumed by the capture thread.
   * Acquire a read-write lock, make the produced frame available to the capture thread, then wake the capture thread.
   */
  void wgc_capture_t::on_frame_arrived(winrt::Direct3D11CaptureFramePool const &sender, winrt::IInspectable const &) {
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame {nullptr};
    try {
      frame = sender.TryGetNextFrame();
    } catch (winrt::hresult_error &e) {
      BOOST_LOG(warning) << "Failed to capture frame: "sv << e.code();
      return;
    }
    if (frame != nullptr) {
      AcquireSRWLockExclusive(&frame_lock);
      if (produced_frame) {
        produced_frame.Close();
      }

      produced_frame = frame;
      ReleaseSRWLockExclusive(&frame_lock);
      WakeConditionVariable(&frame_present_cv);
    }
  }

  /**
   * @brief Get the next frame from the producer thread.
   * If not available, the capture thread blocks until one is, or the wait times out.
   * @param timeout how long to wait for the next frame
   * @param out a texture containing the frame just captured
   * @param out_time the timestamp of the frame just captured
   */
  capture_e wgc_capture_t::next_frame(std::chrono::milliseconds timeout, ID3D11Texture2D **out, uint64_t &out_time) {
    // this CONSUMER runs in the capture thread
    release_frame();

    AcquireSRWLockExclusive(&frame_lock);
    if (produced_frame == nullptr && SleepConditionVariableSRW(&frame_present_cv, &frame_lock, timeout.count(), 0) == 0) {
      ReleaseSRWLockExclusive(&frame_lock);
      if (GetLastError() == ERROR_TIMEOUT) {
        return capture_e::timeout;
      } else {
        return capture_e::error;
      }
    }
    if (produced_frame) {
      consumed_frame = produced_frame;
      produced_frame = nullptr;
    }
    ReleaseSRWLockExclusive(&frame_lock);
    if (consumed_frame == nullptr) {  // spurious wakeup
      return capture_e::timeout;
    }

    auto capture_access = consumed_frame.Surface().as<winrt::IDirect3DDxgiInterfaceAccess>();
    if (capture_access == nullptr) {
      return capture_e::error;
    }
    if (!out) {
      return capture_e::error;
    }
    *out = nullptr;
    auto status = capture_access->GetInterface(IID_ID3D11Texture2D, (void **) out);
    if (FAILED(status) || !*out) {
      BOOST_LOG(error) << "Failed to acquire ID3D11Texture2D from captured surface [0x"sv << util::hex(status).to_string_view() << ']';
      return capture_e::error;
    }
    // M1b S1-01（ops-m3）：SystemRelativeTime() 是 TimeSpan（100 ns 單位、QPC 時基），不是 raw QPC tick；
    // 明確換成 QPC tick（QPF = 10 MHz 時數值不變，但不再依賴這個巧合）
    out_time = qpc_from_100ns(consumed_frame.SystemRelativeTime().count());
    return capture_e::ok;
  }

  capture_e wgc_capture_t::release_frame() {
    if (consumed_frame != nullptr) {
      consumed_frame.Close();
      consumed_frame = nullptr;
    }
    return capture_e::ok;
  }

  int wgc_capture_t::set_cursor_visible(bool x) {
    // §REVIEW-1127 video #13：值沒變就不做 WinRT 呼叫（session 重建時 init 會清掉快取）
    if (cursor_capture_applied == (int) x) {
      return 0;
    }
    try {
      if (capture_session.IsCursorCaptureEnabled() != x) {
        capture_session.IsCursorCaptureEnabled(x);
      }
      // §CLIENT-CURSOR：值真的改了（不是第一次套用）記成切換未兌現，等 note_cursor_frame 回報真的拍到
      // 新設定的畫面才清掉；期間 next_frame 逾時也不會先假裝已經送過乾淨畫面。
      if (cursor_capture_applied >= 0) {
        client_cursor_transition_pending = true;
      }
      cursor_capture_applied = (int) x;
      return 0;
    } catch (winrt::hresult_error &) {
      return -1;
    }
  }

  void wgc_capture_t::note_cursor_frame(bool visible) {
    client_cursor_transition_pending = false;
    client_cursor_clean_shown = !visible;
  }

  int display_wgc_ram_t::init(const ::video::config_t &config, const std::string &display_name) {
    if (display_base_t::init(config, display_name) || dup.init(this, config)) {
      return -1;
    }
    // §REVIEW-1215 R012：若 WGC 交付未旋轉貼圖（保留 display_rotation），RAM 路徑也要旋成桌面方向。
    // 只處理 90／270 度（原本尺寸對不上、根本擷取不了）；180 度照原本不轉，理由見 wgc_capture_t::init。
    ram_rotate_ = display_rotation == DXGI_MODE_ROTATION_ROTATE90 || display_rotation == DXGI_MODE_ROTATION_ROTATE270;

    texture.reset();
    return 0;
  }

  /**
   * @brief Get the next frame from the Windows.Graphics.Capture API and copy it into a new snapshot texture.
   * @param pull_free_image_cb call this to get a new free image from the video subsystem.
   * @param img_out the captured frame is returned here
   * @param timeout how long to wait for the next frame
   * @param cursor_visible whether to capture the cursor
   */
  capture_e display_wgc_ram_t::snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) {
    HRESULT status;
    texture2d_t src;
    uint64_t frame_qpc;
    // §CLIENT-CURSOR：游標擷取切換失敗這一格就不拍（下一格再試），不要先拿還畫著游標的舊設定送一張、
    // 又以為已經送過乾淨畫面。切換本身是畫面變化，拍到的下一張就會兌現（見 wgc_capture_t 的成員說明）。
    if (dup.set_cursor_visible(cursor_visible) != 0) {
      return capture_e::timeout;
    }
    auto capture_status = dup.next_frame(timeout, &src, frame_qpc);
    if (capture_status != capture_e::ok) {
      return capture_status;
    }

    // M1b S1-01：frame_qpc 已由 next_frame() 換成 QPC tick；改走共用換算（修正後的公式＋防呆＋K9 錨點取樣）
    auto frame_timestamp = frame_timestamp_from_qpc((int64_t) frame_qpc);
    if (!src) {
      return capture_e::error;
    }

    D3D11_TEXTURE2D_DESC desc;
    src->GetDesc(&desc);

    // Create the staging texture if it doesn't exist. It should match the source in size and format.
    if (texture == nullptr) {
      capture_format = desc.Format;
      BOOST_LOG(info) << "Capture format ["sv << dxgi_format_to_string(capture_format) << ']';

      D3D11_TEXTURE2D_DESC t {};
      // §REVIEW-1215 R012：staging 貼圖依 WGC 來源（正規化後的 width_before_rotation）尺寸建立。
      t.Width = width_before_rotation;
      t.Height = height_before_rotation;
      t.MipLevels = 1;
      t.ArraySize = 1;
      t.SampleDesc.Count = 1;
      t.Usage = D3D11_USAGE_STAGING;
      t.Format = capture_format;
      t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

      auto status = device->CreateTexture2D(&t, nullptr, &texture);

      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create staging texture [0x"sv << util::hex(status).to_string_view() << ']';
        return capture_e::error;
      }
    }

    // It's possible for our display enumeration to race with mode changes and result in
    // mismatched image pool and desktop texture sizes. If this happens, just reinit again.
    if (desc.Width != (UINT) width_before_rotation || desc.Height != (UINT) height_before_rotation) {
      BOOST_LOG(info) << "Capture size changed ["sv << width_before_rotation << 'x' << height_before_rotation << " -> "sv << desc.Width << 'x' << desc.Height << ']';
      return capture_e::reinit;
    }
    // It's also possible for the capture format to change on the fly. If that happens,
    // reinitialize capture to try format detection again and create new images.
    if (capture_format != desc.Format) {
      BOOST_LOG(info) << "Capture format changed ["sv << dxgi_format_to_string(capture_format) << " -> "sv << dxgi_format_to_string(desc.Format) << ']';
      return capture_e::reinit;
    }

    // Copy from GPU to CPU
    device_ctx->CopyResource(texture.get(), src.get());

    if (!pull_free_image_cb(img_out)) {
      return capture_e::interrupted;
    }
    auto img = (img_t *) img_out.get();

    // Map the staging texture for CPU access (making it inaccessible for the GPU)
    if (FAILED(status = device_ctx->Map(texture.get(), 0, D3D11_MAP_READ, 0, &img_info))) {
      BOOST_LOG(error) << "Failed to map texture [0x"sv << util::hex(status).to_string_view() << ']';

      return capture_e::error;
    }

    // Now that we know the capture format, we can finish creating the image
    if (complete_img(img, false)) {
      device_ctx->Unmap(texture.get(), 0);
      img_info.pData = nullptr;
      return capture_e::error;
    }

    if (ram_rotate_) {
      // §REVIEW-1215 R012：WGC 交付未旋轉貼圖時轉成桌面方向（同 DDA RAM 路徑）。
      ram_rotate::copy_rotated_32bpp((const std::uint8_t *) img_info.pData, img_info.RowPitch, width_before_rotation, height_before_rotation, (std::uint8_t *) img->data, (std::size_t) img->row_pitch, display_rotation);
    } else {
      std::copy_n((const std::uint8_t *) img_info.pData, (std::size_t) height_before_rotation * img_info.RowPitch, (std::uint8_t *) img->data);
    }

    // Unmap the staging texture to allow GPU access again
    device_ctx->Unmap(texture.get(), 0);
    img_info.pData = nullptr;

    if (img) {
      img->frame_timestamp = frame_timestamp;
    }

    dup.note_cursor_frame(cursor_visible);  // §CLIENT-CURSOR：切換已兌現（這一格拍到的就是新設定的畫面）
    return capture_e::ok;
  }

  capture_e display_wgc_ram_t::release_snapshot() {
    return dup.release_frame();
  }
}  // namespace platf::dxgi
