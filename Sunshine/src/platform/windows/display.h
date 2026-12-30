/**
 * @file src/platform/windows/display.h
 * @brief Declarations for the Windows display backend.
 */
#pragma once

// platform includes
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3dcommon.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <dxgi1_6.h>
#include <Unknwn.h>
#include <winrt/windows.graphics.capture.h>

// standard includes
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

// local includes
#include "src/platform/common.h"
#include "src/utility.h"
#include "src/video.h"
#include "src/vr/vr_capture_health.h"

namespace platf::dxgi {
  extern const char *format_str[];

  // Add D3D11_CREATE_DEVICE_DEBUG here to enable the D3D11 debug runtime.
  // You should have a debugger like WinDbg attached to receive debug messages.
  auto constexpr D3D11_CREATE_DEVICE_FLAGS = 0;

  template<class T>
  void Release(T *dxgi) {
    dxgi->Release();
  }

  using factory1_t = util::safe_ptr<IDXGIFactory1, Release<IDXGIFactory1>>;
  using dxgi_t = util::safe_ptr<IDXGIDevice, Release<IDXGIDevice>>;
  using dxgi1_t = util::safe_ptr<IDXGIDevice1, Release<IDXGIDevice1>>;
  using device_t = util::safe_ptr<ID3D11Device, Release<ID3D11Device>>;
  using device1_t = util::safe_ptr<ID3D11Device1, Release<ID3D11Device1>>;
  using device_ctx_t = util::safe_ptr<ID3D11DeviceContext, Release<ID3D11DeviceContext>>;
  using adapter_t = util::safe_ptr<IDXGIAdapter1, Release<IDXGIAdapter1>>;
  using output_t = util::safe_ptr<IDXGIOutput, Release<IDXGIOutput>>;
  using output1_t = util::safe_ptr<IDXGIOutput1, Release<IDXGIOutput1>>;
  using output5_t = util::safe_ptr<IDXGIOutput5, Release<IDXGIOutput5>>;
  using output6_t = util::safe_ptr<IDXGIOutput6, Release<IDXGIOutput6>>;
  using dup_t = util::safe_ptr<IDXGIOutputDuplication, Release<IDXGIOutputDuplication>>;
  using texture2d_t = util::safe_ptr<ID3D11Texture2D, Release<ID3D11Texture2D>>;
  using texture1d_t = util::safe_ptr<ID3D11Texture1D, Release<ID3D11Texture1D>>;
  using resource_t = util::safe_ptr<IDXGIResource, Release<IDXGIResource>>;
  using resource1_t = util::safe_ptr<IDXGIResource1, Release<IDXGIResource1>>;
  using multithread_t = util::safe_ptr<ID3D11Multithread, Release<ID3D11Multithread>>;
  using vs_t = util::safe_ptr<ID3D11VertexShader, Release<ID3D11VertexShader>>;
  using ps_t = util::safe_ptr<ID3D11PixelShader, Release<ID3D11PixelShader>>;
  using blend_t = util::safe_ptr<ID3D11BlendState, Release<ID3D11BlendState>>;
  using input_layout_t = util::safe_ptr<ID3D11InputLayout, Release<ID3D11InputLayout>>;
  using render_target_t = util::safe_ptr<ID3D11RenderTargetView, Release<ID3D11RenderTargetView>>;
  using shader_res_t = util::safe_ptr<ID3D11ShaderResourceView, Release<ID3D11ShaderResourceView>>;
  using buf_t = util::safe_ptr<ID3D11Buffer, Release<ID3D11Buffer>>;
  using raster_state_t = util::safe_ptr<ID3D11RasterizerState, Release<ID3D11RasterizerState>>;
  using sampler_state_t = util::safe_ptr<ID3D11SamplerState, Release<ID3D11SamplerState>>;
  using blob_t = util::safe_ptr<ID3DBlob, Release<ID3DBlob>>;
  using depth_stencil_state_t = util::safe_ptr<ID3D11DepthStencilState, Release<ID3D11DepthStencilState>>;
  using depth_stencil_view_t = util::safe_ptr<ID3D11DepthStencilView, Release<ID3D11DepthStencilView>>;
  using keyed_mutex_t = util::safe_ptr<IDXGIKeyedMutex, Release<IDXGIKeyedMutex>>;

  // D3D11.4 types for fence-based synchronization (Windows 10 1703+)
  using device5_t = util::safe_ptr<ID3D11Device5, Release<ID3D11Device5>>;
  using device_ctx4_t = util::safe_ptr<ID3D11DeviceContext4, Release<ID3D11DeviceContext4>>;
  using fence_t = util::safe_ptr<ID3D11Fence, Release<ID3D11Fence>>;

  namespace video {
    using device_t = util::safe_ptr<ID3D11VideoDevice, Release<ID3D11VideoDevice>>;
    using ctx_t = util::safe_ptr<ID3D11VideoContext, Release<ID3D11VideoContext>>;
    using processor_t = util::safe_ptr<ID3D11VideoProcessor, Release<ID3D11VideoProcessor>>;
    using processor_out_t = util::safe_ptr<ID3D11VideoProcessorOutputView, Release<ID3D11VideoProcessorOutputView>>;
    using processor_in_t = util::safe_ptr<ID3D11VideoProcessorInputView, Release<ID3D11VideoProcessorInputView>>;
    using processor_enum_t = util::safe_ptr<ID3D11VideoProcessorEnumerator, Release<ID3D11VideoProcessorEnumerator>>;
  }  // namespace video

  class hwdevice_t;

  struct cursor_t {
    std::vector<std::uint8_t> img_data;

    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info;
    int x;
    int y;
    bool visible;
  };

  class gpu_cursor_t {
  public:
    gpu_cursor_t():
        cursor_view {0, 0, 0, 0, 0.0f, 1.0f} {};

    void set_pos(LONG topleft_x, LONG topleft_y, LONG display_width, LONG display_height, DXGI_MODE_ROTATION display_rotation, bool visible) {
      this->topleft_x = topleft_x;
      this->topleft_y = topleft_y;
      this->display_width = display_width;
      this->display_height = display_height;
      this->display_rotation = display_rotation;
      this->visible = visible;
      update_viewport();
    }

    void set_texture(LONG texture_width, LONG texture_height, texture2d_t &&texture) {
      this->texture = std::move(texture);
      this->texture_width = texture_width;
      this->texture_height = texture_height;
      update_viewport();
    }

    void update_viewport() {
      switch (display_rotation) {
        case DXGI_MODE_ROTATION_UNSPECIFIED:
        case DXGI_MODE_ROTATION_IDENTITY:
          cursor_view.TopLeftX = topleft_x;
          cursor_view.TopLeftY = topleft_y;
          cursor_view.Width = texture_width;
          cursor_view.Height = texture_height;
          break;

        case DXGI_MODE_ROTATION_ROTATE90:
          cursor_view.TopLeftX = topleft_y;
          cursor_view.TopLeftY = display_width - texture_width - topleft_x;
          cursor_view.Width = texture_height;
          cursor_view.Height = texture_width;
          break;

        case DXGI_MODE_ROTATION_ROTATE180:
          cursor_view.TopLeftX = display_width - texture_width - topleft_x;
          cursor_view.TopLeftY = display_height - texture_height - topleft_y;
          cursor_view.Width = texture_width;
          cursor_view.Height = texture_height;
          break;

        case DXGI_MODE_ROTATION_ROTATE270:
          cursor_view.TopLeftX = display_height - texture_height - topleft_y;
          cursor_view.TopLeftY = topleft_x;
          cursor_view.Width = texture_height;
          cursor_view.Height = texture_width;
          break;
      }
    }

    // §REVIEW-1111：都給初值。第一張複製到的畫面還沒帶游標形狀時，擷取執行緒會先讀到這些欄位。
    texture2d_t texture;
    LONG texture_width = 0;
    LONG texture_height = 0;

    LONG topleft_x = 0;
    LONG topleft_y = 0;

    LONG display_width = 0;
    LONG display_height = 0;
    DXGI_MODE_ROTATION display_rotation = DXGI_MODE_ROTATION_UNSPECIFIED;

    shader_res_t input_res;

    D3D11_VIEWPORT cursor_view;

    bool visible = false;
  };

  class display_base_t: public display_t {
  public:
    int init(const ::video::config_t &config, const std::string &display_name);

    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override;

    // §REVIEW-1118B：編碼執行緒通知新的整數目標幀率。只寫 atomic，不碰節拍群組（那是擷取執行緒的）。
    void set_client_frame_rate(int fps) override;

    // §VIEW-PHASE 第二輪：DXGI ModeDesc 已知的顯示器更新率（duplication init 時存的）
    std::uint32_t host_refresh_x100() override;

    factory1_t factory;
    adapter_t adapter;
    output_t output;
    device_t device;
    device_ctx_t device_ctx;
    device_ctx4_t device_ctx4;  // D3D11.4 context for fence-based synchronization
    DXGI_RATIONAL display_refresh_rate {};
    int display_refresh_rate_rounded {};

    DXGI_MODE_ROTATION display_rotation = DXGI_MODE_ROTATION_UNSPECIFIED;
    int width_before_rotation {};
    int height_before_rotation {};

    int client_frame_rate {};
    // §FPS-CHANGE：init 之後只有擷取執行緒會寫（0x5504 要求跟 X100 對不上的整數幀率時清成 {0,0}），別的執行緒不要讀
    DXGI_RATIONAL client_frame_rate_strict {};

    // §REVIEW-1118B：編碼執行緒經 set_client_frame_rate 寫入的目標整數幀率。
    // 0 表示這場沒有中途改幀率，擷取節拍繼續用上面的 client_frame_rate。
    // 擷取執行緒每拍讀一次；沒變只比較這個整數，不拿鎖。
    std::atomic<int> client_frame_rate_live {0};

    DXGI_FORMAT capture_format {DXGI_FORMAT_UNKNOWN};
    D3D_FEATURE_LEVEL feature_level {};

    std::unique_ptr<high_precision_timer> timer = create_high_precision_timer();

    typedef enum _D3DKMT_SCHEDULINGPRIORITYCLASS {
      D3DKMT_SCHEDULINGPRIORITYCLASS_IDLE,  ///< Idle priority class
      D3DKMT_SCHEDULINGPRIORITYCLASS_BELOW_NORMAL,  ///< Below normal priority class
      D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL,  ///< Normal priority class
      D3DKMT_SCHEDULINGPRIORITYCLASS_ABOVE_NORMAL,  ///< Above normal priority class
      D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH,  ///< High priority class
      D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME  ///< Realtime priority class
    } D3DKMT_SCHEDULINGPRIORITYCLASS;

    typedef UINT D3DKMT_HANDLE;

    typedef struct _D3DKMT_OPENADAPTERFROMLUID {
      LUID AdapterLuid;
      D3DKMT_HANDLE hAdapter;
    } D3DKMT_OPENADAPTERFROMLUID;

    typedef struct _D3DKMT_WDDM_2_7_CAPS {
      union {
        struct
        {
          UINT HwSchSupported : 1;
          UINT HwSchEnabled : 1;
          UINT HwSchEnabledByDefault : 1;
          UINT IndependentVidPnVSyncControl : 1;
          UINT Reserved : 28;
        };

        UINT Value;
      };
    } D3DKMT_WDDM_2_7_CAPS;

    typedef struct _D3DKMT_QUERYADAPTERINFO {
      D3DKMT_HANDLE hAdapter;
      UINT Type;
      VOID *pPrivateDriverData;
      UINT PrivateDriverDataSize;
    } D3DKMT_QUERYADAPTERINFO;

    const UINT KMTQAITYPE_WDDM_2_7_CAPS = 70;

    typedef struct _D3DKMT_CLOSEADAPTER {
      D3DKMT_HANDLE hAdapter;
    } D3DKMT_CLOSEADAPTER;

    typedef NTSTATUS(WINAPI *PD3DKMTSetProcessSchedulingPriorityClass)(HANDLE, D3DKMT_SCHEDULINGPRIORITYCLASS);
    typedef NTSTATUS(WINAPI *PD3DKMTOpenAdapterFromLuid)(D3DKMT_OPENADAPTERFROMLUID *);
    typedef NTSTATUS(WINAPI *PD3DKMTQueryAdapterInfo)(D3DKMT_QUERYADAPTERINFO *);
    typedef NTSTATUS(WINAPI *PD3DKMTCloseAdapter)(D3DKMT_CLOSEADAPTER *);

    virtual bool is_hdr() override;
    virtual bool get_hdr_metadata(SS_HDR_METADATA &metadata) override;
    // §FLAT-FRUC-SRV-IGPU：用這個擷取 adapter 的 DXGI VendorId／DedicatedVideoMemory 判斷內顯
    virtual bool is_integrated_gpu() override;
    // §PROBE-CACHE-2D：擷取 adapter 的身分（說明見 common.h）
    virtual std::string probe_adapter_identity() override;

    const char *dxgi_format_to_string(DXGI_FORMAT format);
    const char *colorspace_to_string(DXGI_COLOR_SPACE_TYPE type);
    virtual std::vector<DXGI_FORMAT> get_supported_capture_formats() = 0;

    /**
     * @brief 依 LUID 找 adapter（M1b S1-05，K10）：給 VR 擷取用，DDA／WGC 不經過這裡。
     * @details IDXGIFactory4::EnumAdapterByLuid；每次呼叫自建 factory，不動任何成員。
     * @param luid 要找的 adapter LUID。
     * @return 找到的 adapter；失敗回 nullptr（原因記在 log）。
     */
    static adapter_t find_adapter_by_luid(const LUID &luid);

  protected:
    int get_pixel_pitch() {
      return (capture_format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 : 4;
    }

    /**
     * @brief 在「已選好的」adapter 上建立擷取用的 D3D11 device（M1b S1-05，K10）。
     * @details 從 init() 逐行搬出：D3D11CreateDevice → device、feature_level、device_ctx，再取
     *          device_ctx4（失敗只警告）。不設 `adapter` 成員、不印 "Device Description" log、不碰
     *          GPU 優先權：呼叫端先把 `adapter` 設好再傳進來（DDA／WGC 直接傳列舉到的 adapter，不重新查找；
     *          VR 傳 find_adapter_by_luid() 的結果）。
     * @param selected_adapter 已選定的 adapter（不取得所有權）。
     * @return 0 成功；-1 失敗（錯誤已記 log）。
     */
    int init_device(IDXGIAdapter1 *selected_adapter);

    /**
     * @brief SetMaximumFrameLatency(1)（M1b S1-05；從 init() 的 "Try to reduce latency" 區段逐行搬出）。
     * @return 0 成功（SetMaximumFrameLatency 本身失敗只警告）；-1 QueryInterface 失敗。
     */
    int configure_frame_latency();

    /**
     * @brief 把擷取 API 給的 QPC 時間換成 steady_clock 的 frame_timestamp（M1b S1-01）。
     * @details 用修正後的 qpc_time_difference()。防呆：QPC 在未來、非正值、或早於 now − 1 s 時改用 now
     *          並計數（`[VIPLE-VR-CAP] qpc-guard`：未來＝warning、過舊＝debug，兩類各自每 10 s 最多一行）。
     *          同時把這次取樣的 steady_clock
     *          當下記進 snapshot_steady_now，給 capture() 當節拍群組錨點（K9）。只在擷取執行緒呼叫。
     * @param frame_qpc QPC tick（DXGI 的 LastPresentTime／LastMouseUpdateTime、WGC 換算後的值、VR 的 present_qpc）。
     * @return 對應的 steady_clock 時間點。
     */
    std::chrono::steady_clock::time_point frame_timestamp_from_qpc(int64_t frame_qpc);

    /// K9：最近一次 frame_timestamp_from_qpc() 取樣的 steady_clock 當下；capture() 在 200 ms 的 snapshot 前清掉。
    std::optional<std::chrono::steady_clock::time_point> snapshot_steady_now;

    /// S1-01 防呆計數（display 物件生命週期內累計；reinit 重建物件後歸零）與兩類 log 各自的節流時間點。
    uint64_t qpc_guard_future = 0;
    uint64_t qpc_guard_stale = 0;
    std::chrono::steady_clock::time_point qpc_guard_last_log_future {};
    std::chrono::steady_clock::time_point qpc_guard_last_log_stale {};

    virtual capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) = 0;
    virtual capture_e release_snapshot() = 0;
    virtual int complete_img(img_t *img, bool dummy) = 0;
  };

  /**
   * Display component for devices that use software encoders.
   */
  class display_ram_t: public display_base_t {
  public:
    std::shared_ptr<img_t> alloc_img() override;
    int dummy_img(img_t *img) override;
    int complete_img(img_t *img, bool dummy) override;
    std::vector<DXGI_FORMAT> get_supported_capture_formats() override;

    std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override;

    D3D11_MAPPED_SUBRESOURCE img_info;
    texture2d_t texture;
    bool ram_rotate_ = false;  ///< §REVIEW-1213 H28：DDA 的 RAM 路徑要把擷取貼圖轉成桌面方向（WGC 不設）
  };

  /**
   * Display component for devices that use hardware encoders.
   */
  class display_vram_t: public display_base_t, public std::enable_shared_from_this<display_vram_t> {
  public:
    std::shared_ptr<img_t> alloc_img() override;
    int dummy_img(img_t *img_base) override;
    int complete_img(img_t *img_base, bool dummy) override;
    std::vector<DXGI_FORMAT> get_supported_capture_formats() override;

    bool is_codec_supported(std::string_view name, const ::video::config_t &config) override;

    std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override;

    std::unique_ptr<nvenc_encode_device_t> make_nvenc_encode_device(pix_fmt_e pix_fmt) override;

    std::atomic<uint32_t> next_image_id;
  };

  /**
   * Display duplicator that uses the DirectX Desktop Duplication API.
   */
  class duplication_t {
  public:
    dup_t dup;
    bool has_frame {};
    std::chrono::steady_clock::time_point last_protected_content_warning_time {};

    int init(display_base_t *display, const ::video::config_t &config);
    capture_e next_frame(DXGI_OUTDUPL_FRAME_INFO &frame_info, std::chrono::milliseconds timeout, resource_t::pointer *res_p);
    capture_e reset(dup_t::pointer dup_p = dup_t::pointer());
    capture_e release_frame();

    ~duplication_t();
  };

  /**
   * Display backend that uses DDAPI with a software encoder.
   */
  class display_ddup_ram_t: public display_ram_t {
  public:
    int init(const ::video::config_t &config, const std::string &display_name);
    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) override;
    capture_e release_snapshot() override;

    duplication_t dup;
    cursor_t cursor;

    // §CLIENT-CURSOR：上一次 snapshot 套用的 cursor_visible、與「不畫游標的乾淨畫面已送過」。
    // 不畫時只有滑鼠動的更新不產生新畫面（游標內部狀態照常更新），切換的那一刻要各送一張正確的畫面。
    bool client_cursor_prev_visible = true;
    bool client_cursor_have_prev = false;
    bool client_cursor_clean_shown = false;
  };

  /**
   * Display backend that uses DDAPI with a hardware encoder.
   */
  class display_ddup_vram_t: public display_vram_t {
  public:
    int init(const ::video::config_t &config, const std::string &display_name);
    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) override;
    capture_e release_snapshot() override;

    duplication_t dup;
    sampler_state_t sampler_linear;

    blend_t blend_alpha;
    blend_t blend_invert;
    blend_t blend_disable;

    ps_t cursor_ps;
    vs_t cursor_vs;

    gpu_cursor_t cursor_alpha;
    gpu_cursor_t cursor_xor;

    texture2d_t old_surface_delayed_destruction;
    std::chrono::steady_clock::time_point old_surface_timestamp;
    std::variant<std::monostate, texture2d_t, std::shared_ptr<platf::img_t>> last_frame_variant;

    // §PERF-R3-B23：游標畫上去之前的底圖小塊。last_frame_variant 若是影像且
    // cursor_bg_valid，那張影像已經含游標，這塊是 [cursor_bg_x, y, w, h] 的乾淨像素
    // （擷取貼圖座標，已夾進畫面）。無效代表那張影像沒有游標，或上一張是整張中介面。
    // 貼圖可以比這塊大（游標變小不重配），還原時只用 w×h。
    texture2d_t cursor_bg;
    DXGI_FORMAT cursor_bg_format = DXGI_FORMAT_UNKNOWN;
    int cursor_bg_alloc_w = 0;
    int cursor_bg_alloc_h = 0;
    int cursor_bg_x = 0;
    int cursor_bg_y = 0;
    int cursor_bg_w = 0;
    int cursor_bg_h = 0;
    bool cursor_bg_valid = false;

    // §CLIENT-CURSOR：上一次 snapshot 套用的 cursor_visible、與「不畫游標的乾淨畫面已送過」（同 RAM 路徑的說明）。
    bool client_cursor_prev_visible = true;
    bool client_cursor_have_prev = false;
    bool client_cursor_clean_shown = false;

    // §PERF-R3-B23：成功擷取的張數，以及其中走小塊／整張中介面的張數。第一次與每 600 張印一行。
    std::uint32_t cursor_copy_frames = 0;
    std::uint32_t cursor_copy_small = 0;
    std::uint32_t cursor_copy_full = 0;
    bool cursor_copy_logged = false;
  };

  /**
   * Display duplicator that uses the Windows.Graphics.Capture API.
   */
  class wgc_capture_t {
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice uwp_device {nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item {nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool frame_pool {nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession capture_session {nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame produced_frame {nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame consumed_frame {nullptr};
    SRWLOCK frame_lock = SRWLOCK_INIT;
    CONDITION_VARIABLE frame_present_cv;
    // §REVIEW-1127 video #13：最後一次成功套用的游標擷取狀態（-1＝未知），避免每幀跨 ABI 讀 IsCursorCaptureEnabled
    int cursor_capture_applied = -1;
    // §CLIENT-CURSOR：切換中（已套用新值、還沒真的拍到新設定的畫面）與「乾淨畫面已送過」。
    // WGC 沒有滑鼠更新的通道：游標擷取開關本身是畫面變化（游標出現／消失），DWM 會因此送一張新畫面；
    // 這裡只記切換還沒兌現這件事，不要在切換兌現前就以為已經送過乾淨畫面（比照 DDUP 的處理）。
    bool client_cursor_transition_pending = false;
    bool client_cursor_clean_shown = false;

    void on_frame_arrived(winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool const &sender, winrt::Windows::Foundation::IInspectable const &);

  public:
    wgc_capture_t();
    ~wgc_capture_t();

    int init(display_base_t *display, const ::video::config_t &config);
    capture_e next_frame(std::chrono::milliseconds timeout, ID3D11Texture2D **out, uint64_t &out_time);
    capture_e release_frame();
    int set_cursor_visible(bool);
    /// §CLIENT-CURSOR：這一格真的拍到 cursor_visible 參數的那個畫面狀態了（切換兌現、乾淨畫面已送過）。
    void note_cursor_frame(bool visible);
  };

  /**
   * Display backend that uses Windows.Graphics.Capture with a software encoder.
   */
  class display_wgc_ram_t: public display_ram_t {
    wgc_capture_t dup;

  public:
    int init(const ::video::config_t &config, const std::string &display_name);
    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) override;
    capture_e release_snapshot() override;
  };

  /**
   * Display backend that uses Windows.Graphics.Capture with a hardware encoder.
   */
  class display_wgc_vram_t: public display_vram_t {
    wgc_capture_t dup;

  public:
    int init(const ::video::config_t &config, const std::string &display_name);
    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) override;
    capture_e release_snapshot() override;
  };

  /**
   * @brief VR 擷取（M1b S1-08、§C）：從 VR bridge 的 frame ring 取 driver 合成好的 SBS 影像。
   * @details 探測與 live 共用 init()（不需要 IPC）；capture() 是事件驅動的消費迴圈：
   *          等 evtFrm → 讀最新 descriptor（§B.8 驗證）→ CPU 端確認 sharedFence（§B.7，絕不 GPU Wait 對方）→
   *          CopyResource 到影像池 → Signal(consumedFence)。driver 還沒 HMD_PRESENTING 時以 10 fps 推黑幀。
   *          實作在 display_vr.cpp。
   */
  class display_vr_t: public display_vram_t {
  public:
    /// 10 秒統計（也給 selftest T2.live 讀；只在擷取執行緒寫，stats() 回傳複本）
    struct stats_t {
      uint64_t generation = 0;
      uint64_t copied = 0;
      uint64_t skipped = 0;
      uint64_t fence_timeout = 0;
      uint64_t invalid = 0;
      uint64_t torn = 0;
      uint64_t stale = 0;
      uint64_t black = 0;
      uint64_t fence_lost = 0;
      uint64_t teardown_requests = 0;
      uint64_t released = 0;  ///< §VR-RING-RELEASE：沒複製、直接交還 driver 的幀（換消費者時過期、或曾被判不合格）
      uint64_t first_frame_id = 0;  ///< 本 display 看到的第一筆 descriptor（算消費率的分母）
      uint64_t last_frame_id = 0;
      std::vector<double> evt_to_push_ms;  ///< evtFrm 醒來 → push 回呼（只保留最近一個統計窗）
      std::vector<double> echo_age_ms;  ///< echo 樣本發布到 tracking ring → app Present（預算第 3＋4＋5 項；S3-09）
      std::vector<double> present_to_push_ms;  ///< descriptor.present_qpc → push 回呼
      // §VR-FENCE-LATE（2026-10-09）
      uint64_t late = 0;  ///< 第一段等待逾時、在等待預算內到值而照樣複製的幀（已含在 copied 裡；開關關著時恆為 0）
      uint64_t over_period = 0;  ///< 複製成功的幀裡，fence_wait 達到一個顯示週期的（已含在 copied 裡；評估過載的定義用）
      std::vector<double> fence_wait_ms;  ///< 複製成功的每一張：evtFrm 醒來 → CPU 端確認 fence 到值（含準時的）
      std::vector<double> present_to_fence_ms;  ///< 複製成功的每一張：descriptor.present_qpc → fence 到值（發布後實際晚多久）
    };

    int init(const ::video::config_t &config);
    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override;
    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) override;
    capture_e release_snapshot() override;

    bool is_hdr() override {
      return false;
    }

    bool get_hdr_metadata(SS_HDR_METADATA &metadata) override {
      std::memset(&metadata, 0, sizeof(metadata));
      return false;
    }

    bool is_event_driven() override {
      return true;
    }

    std::vector<DXGI_FORMAT> get_supported_capture_formats() override {
      return {DXGI_FORMAT_B8G8R8A8_UNORM};
    }

    /// 累計統計的複本（evt_to_push_ms／present_to_push_ms 是整個 display 生命週期的樣本，selftest 用）
    stats_t stats();

    /// display 的 adapter LUID（init 之後有效；selftest 比對 frame_source 的 LUID）
    LUID adapter_luid {};

  private:
    capture_e push_black(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb);

    struct consumer_state_t;
    std::shared_ptr<consumer_state_t> st_;  ///< ring／fence 與讀取器（每個 generation 重開）
    std::mutex stats_mtx_;
    stats_t stats_;  ///< 累計（selftest）
    stats_t window_;  ///< 10 秒窗（log）
    int video_format_ = 0;  ///< §VR-GPU-PRIO-AUTO：編碼時間跟格式有關，換了格式就不能跟上一場比
    std::chrono::steady_clock::time_point last_black_ {};
    std::chrono::steady_clock::time_point last_log_ {};
    bool live_logged_ = false;
    /// §VR-FENCE-LATE：等待預算、卡死／餓死、退避、過載旗標（只在擷取執行緒用）。放在這裡而不是 consumer_state_t：
    /// 退避要活過 generation 更換（拆線就是換 generation）。captureThread 在 capture_e::reinit 時會重建整個 display，
    /// 那一段由 display_vr.cpp 的行程層級備份接上。
    ::vr::capture::health_t health_;
    /// §VR-RAWDUMP（dev，config vr_dev_rawdump）：原始畫面傾印。沒開是 nullptr（擷取路徑只多一次判斷）
    struct rawdump_t;
    std::shared_ptr<rawdump_t> rawdump_;
    void rawdump_copy(ID3D11Texture2D *src, uint64_t frame_id);  ///< 在 signal_consumed 之前呼叫（同一個 context，讀到的一定是這一張）
    void rawdump_after_frame(ID3D11Texture2D *src);  ///< signal_consumed 之後：第一次配 staging；抓滿了就讀回寫檔（會停住擷取執行緒幾秒）

    /// §VR-COMPAT：每約 1 秒非同步取樣 8 列亮度（0–255），用 DO_NOT_WAIT 讀回，不拖慢擷取／編碼路徑
    bool luma_full_range_ = false;
    bool luma_pending_ = false;
    uint32_t luma_seq_ = 0;  ///< 第幾次取樣：每次看不同的幾列（vr::compat::luma_row）
    bool luma_disabled_ = false;
    std::chrono::steady_clock::time_point next_luma_time_ {};
    texture2d_t luma_staging_;
    void luma_maybe_copy(ID3D11Texture2D *src);
    void luma_poll_readback();

    /// §VR-GAME-MV（M-MV1）：遊戲運動向量配對狀態、10 秒統計與背景傾印（只在擷取執行緒存取）
    struct mv_window_stats_t;
    struct mvdump_t;
    struct mv_encoder_t;
    uint64_t last_matched_mv_frame_id_ = 0;  ///< 上一張實際送進編碼器的影像配對到的 mv_frame_id
    std::shared_ptr<mv_encoder_t> mv_encoder_;
    int64_t mv_last_encoded_present_ = 0;  ///< §VR-GAME-MV-GAIN：上一張送進編碼器的 driver present_qpc
    double mv_stream_period_ = 0.0;  ///< 串流幀週期（QPC tick，移動平均）
    double mv_game_period_ = 0.0;  ///< 遊戲幀週期（QPC tick，移動平均）
    uint64_t mv_last_gain_frame_id_ = 0;
    int64_t mv_last_gain_present_ = 0;  ///< 量化＋壓縮的背景執行緒（第一次配對命中才建）
    std::shared_ptr<mv_window_stats_t> mv_window_;  ///< 10 秒統計視窗
    std::shared_ptr<mvdump_t> mvdump_;  ///< vr_dev_mvdump 背景寫檔佇列（未啟用時為 nullptr）
  };

  class vr_clip_source_t;

  /**
   * @brief §VR-NETBENCH（2026-11-08）：VR 網路測試的擷取來源。不接 SteamVR driver，改播預錄片段（vr_clip_source_t 解碼＋縮放到
   *        協商的打包尺寸），自己以協商的 Hz 出幀、照頭盔的節拍回授（bridge::pacing_ppm_now）微調週期；每張帶當下最新的頭部姿態
   *        （和遊戲畫面一樣的 metadata，頭盔端的延遲統計照常）。下游的編碼、傳送全部和 display_vr_t 相同。
   */
  class display_vr_clip_t: public display_vram_t {
  public:
    display_vr_clip_t();  // 定義在 display_vr.cpp（vr_clip_source_t 在那裡才是完整型別）
    ~display_vr_clip_t() override;
    int init(const ::video::config_t &config);
    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override;
    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) override {
      return capture_e::timeout;  // 不使用：capture() 自己驅動
    }
    capture_e release_snapshot() override {
      return capture_e::ok;
    }
    bool is_hdr() override {
      return false;
    }
    bool get_hdr_metadata(SS_HDR_METADATA &metadata) override {
      std::memset(&metadata, 0, sizeof(metadata));
      return false;
    }
    bool is_event_driven() override {
      return true;
    }
    std::vector<DXGI_FORMAT> get_supported_capture_formats() override {
      return {DXGI_FORMAT_B8G8R8A8_UNORM};
    }

  private:
    std::unique_ptr<vr_clip_source_t> clip_;
    std::vector<texture2d_t> shared_;  ///< 片段來源的共享貼圖（輪替；在擷取端的裝置上打開）
    std::vector<IDXGIKeyedMutex *> kmutex_;
    uint64_t frame_id_ = 0;
    int framerate_ = 0;
  };

  /**
   * @brief §PALVR-DIRECT：直接提交的擷取來源（captureSource = 2）。
   * @details 從 palvr bridge 的畫面環取元件寫好的並排貼圖。不碰 display_vr_t 的狀態。
   *          元件還沒連上、或 writer 心跳超過 1 秒時推黑幀。實作在 display_palvr.cpp。
   */
  class display_palvr_t: public display_vram_t {
  public:
    int init(const ::video::config_t &config);
    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override;
    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) override;
    capture_e release_snapshot() override;
    bool is_hdr() override;
    bool get_hdr_metadata(SS_HDR_METADATA &metadata) override;
    bool is_event_driven() override;
    std::vector<DXGI_FORMAT> get_supported_capture_formats() override;

  private:
    capture_e push_black(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb);
    /// §PALVR-DIRECT 第 2 期：用 engine_frame_seq 配動態向量。captureSource 1 不走這裡。
    /// 序號對上但 MV 還沒發布（seq_pending）時，送出色幀前最多再等 2 ms。
    /// 等不到就先送色幀，並把這一幀記成晚到補送（同一幀號的 T_MV 稍後再送）。
    void attach_game_mv(::video::vr_frame_meta_t &meta, uint64_t engine_frame_seq, int64_t present_ticks, int64_t gpu_done_ticks);

    std::chrono::steady_clock::time_point last_black_ {};
    int64_t last_push_qpc_ = 0;
    bool timeout_logged_ = false;

    /// 只在擷取執行緒碰。型別定義在 display_palvr.cpp。
    struct palvr_mv_stats_t;
    struct palvr_mv_encoder_t;
    uint64_t last_matched_mv_frame_id_ = 0;
    std::shared_ptr<palvr_mv_encoder_t> mv_encoder_;
    int64_t mv_last_encoded_present_ = 0;
    double mv_stream_period_ = 0.0;
    double mv_game_period_ = 0.0;
    uint64_t mv_last_gain_frame_id_ = 0;
    int64_t mv_last_gain_present_ = 0;
    std::shared_ptr<palvr_mv_stats_t> mv_stats_;
    int64_t mv_last_log_qpc_ = 0;
  };
}  // namespace platf::dxgi
